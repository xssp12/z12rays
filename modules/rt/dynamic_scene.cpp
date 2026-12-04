// The dynamic scene: what a job set tells about the frame, and the per-frame selection of moving objects (cars, props).
#include "rt_internal.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using namespace z12rays::rt;

namespace z12rays::rtmod {

constexpr uint32_t kDynBudget{800000};     // dynamic triangles actually rebuilt per frame (nearest objects first): the player's car
                                           // (~150 K with its interior) and ~4 more; 450 K held one traffic car and part of a second
constexpr float kDynCarSpan{6.0f};         // at the budget's edge, candidates this close to the first one left out go too (no half car)
constexpr float kDynRadius{250.0f};        // metres around the camera
constexpr uint32_t kDynKeepFrames{8};      // a selected object not drawn this frame keeps its last triangles this long (then zeros)

// a bindless draw's material block (as the kernel finds it): CBV table entry, or an arena offset in the job's page set
static uint64_t materialAddr(const Job& j, const std::vector<uint64_t>& pages) {   // CBV materials with a validated range only
    (void)pages;
    if (!(j.matRef & 1u)) return 0;
    const uint32_t e{(j.matRef >> 1) & 8191u};
    return e < r.cbvCpu.size() ? r.cbvCpu[e] : 0;
}

// what a job set tells about the frame: the bindless set, arena pages, instance ring, camera constants (and heightmaps)
void absorbJobSet(Host* h, const JobSet& js, bool full) {
    Core& c{*h->core};
    if (js.bindlessSet && js.bindlessSet != r.bindlessSet) {   // the game's bindless set as this frame's draws bind it (it can move: the
        std::lock_guard lk{c.mu};                                // kernels must sample the set the game writes its textures into now)
        auto si{c.sets.find(js.bindlessSet)};
        if (si != c.sets.end()) {
            if (!r.bindlessLayout || si->second.layout == r.bindlessLayout) {
                if (r.bindlessSet) r.bindlessMoves++;
                r.bindlessSet = js.bindlessSet; r.bindlessLayout = si->second.layout;
                c.watchLayout.store(r.bindlessLayout, std::memory_order_relaxed);   // the core binds the game's current one at our dispatches
            } else r.bindlessOtherLayout++;
        }
    }
    if (js.instAddr) {
        r.instAddr = js.instAddr;
        for (const Job& j : js.jobs) if (j.instAddr == js.instAddr && j.instCap != UINT32_MAX) { r.instCap = j.instCap; break; }
    }
    if (!js.pages.empty()) r.pages.assign(js.pages.begin(), js.pages.begin() + std::min<size_t>(16, js.pages.size()));
    if (!js.cams.empty()) {
        uint64_t best{0}; uint32_t bn{0};
        for (auto& [a, n] : js.cams) if (n > bn) { bn = n; best = a; }
        r.passAddr = best;
        {   // every view of the frame, most draws first: the screen passes take the one that is theirs (z12raysPassForView)
            std::vector<std::pair<uint32_t, uint64_t>> v;
            for (auto& [a, n] : js.cams) v.push_back({ n, a });
            std::sort(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
            r.passCands = {}; r.passCandN = uint32_t(std::min<size_t>(4, v.size()));
            for (uint32_t i = 0; i < r.passCandN; i++) r.passCands[i] = v[i].second;
        }
        if (js.w2sOff != UINT32_MAX) r.w2sOff = js.w2sOff;
        if (auto cs{js.camSrc.find(best)}; cs != js.camSrc.end()) { r.camBuf = cs->second.first; r.camOff = cs->second.second; }
        if (js.eyeOff != UINT32_MAX) r.eyeOff = js.eyeOff;
        if (js.remOff != UINT32_MAX) r.remOff = js.remOff;
        if (auto cl{js.camLights.find(best)}; cl != js.camLights.end() && cl->second[0]) { r.lightAddr = cl->second[0]; r.lightBytes = cl->second[1]; }
        if (auto cl{js.camLights.find(best)}; cl != js.camLights.end() && cl->second[2]) { r.sunDataAddr = cl->second[2]; r.sunDataBytes = cl->second[3]; }
        if (auto ck{js.camCookies.find(best)}; ck != js.camCookies.end()) {
            std::array<VkImageView, 8> lc{}; std::copy_n(ck->second.begin(), 8, lc.begin());
            if (lc != r.cookieViews && r.cookieFromShade == 0) { r.cookieViews = lc; r.texVersion++; }   // (cluster_shade's, when seen, is current)
            if (ck->second[8] != r.cloudView) { r.cloudView = ck->second[8]; r.texVersion++; }
        }
    }
    if (js.shOff != UINT32_MAX) r.shOff = js.shOff;
    if (js.pssmOff != UINT32_MAX) r.pssmOff = js.pssmOff;
    if (js.sunDirOff != UINT32_MAX) r.sunDirOff = js.sunDirOff;
    if (js.sunRadOff != UINT32_MAX) r.sunRadOff = js.sunRadOff;
    if (js.sunIdOff != UINT32_MAX) r.sunIdOff = js.sunIdOff;
    if (js.cloudExtOff != UINT32_MAX) { r.cloudExtOff = js.cloudExtOff; r.cloudBiasOff = js.cloudBiasOff; }
    if (js.emisOff[0] != UINT32_MAX) r.emisOff = js.emisOff;
    if (full && !js.heightViews.empty()) r.heightViews = terrainViews(js);
}

// at the queue submit of the command buffer with this frame's GTAO pass (z12rays_rt_submit): the frame's cameras again, from every
// draw recorded by then. recordFrameBuild chose them at the GTAO pass's recording, and the game records its passes on several
// threads: in a free camera away from the car the screen's G-buffer (no vehicle, no road decal: only camera hints) came after,
// and the cameras were those of a view BeamNG draws at the last vehicle camera's place (the AO fully open, the scene debug
// view underground). Into the slot's frame constants, host memory the GPU reads when it runs the batch, after this
void refreshCams(Host* h, Slot& s) {
    if (!s.frame.p || r.lastCamRefresh == r.frameNo) return;
    r.lastCamRefresh = r.frameNo;
    if (h->flushDraws) r.flushed += h->flushDraws();
    Core& c{*h->core};
    CamVotes cv;
    { std::lock_guard lk{c.mu}; cv = frameCamVotes(c, c.frameDraws); }
    if (cv.cams.empty()) return;
    std::vector<std::pair<uint32_t, uint64_t>> v;
    for (auto& [a, n] : cv.cams) v.push_back({ n, a });
    std::sort(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
    const uint32_t n{uint32_t(std::min<size_t>(4, v.size()))};
    bool same{r.passFrame == r.frameNo && n == r.passCandN};
    for (uint32_t i = 0; same && i < n; i++) same = r.passCands[i] == v[i].second;
    if (same) return;
    r.camRefreshes++;
    r.passFrame = r.frameNo;
    r.passAddr = v[0].second;
    r.passCands = {}; r.passCandN = n;
    for (uint32_t i = 0; i < n; i++) r.passCands[i] = v[i].second;
    if (auto cs{cv.src.find(r.passAddr)}; cs != cv.src.end()) { r.camBuf = cs->second.first; r.camOff = cs->second.second; }
    if (auto sd{cv.sunData.find(r.passAddr)}; sd != cv.sunData.end()) { r.sunDataAddr = sd->second.first; r.sunDataBytes = sd->second.second; }
    uint8_t* fc{static_cast<uint8_t*>(s.frame.p)};
    auto put64 = [&](uint32_t off, uint64_t x) { std::memcpy(fc + off, &x, 8); };
    for (uint32_t i = 0; i < 4; i++) put64(544 + i * 8, i < n ? r.passCands[i] : 0);
    const uint32_t nn{n}; std::memcpy(fc + 576, &nn, 4);
    put64(144, r.passAddr);
    put64(336, r.sunDataAddr);
    const uint32_t sb{uint32_t(std::min<uint64_t>(r.sunDataBytes, 0xFFFFFFFFu))}; std::memcpy(fc + 348, &sb, 4);
}

// inside the frame, right before the decode is recorded: this frame's dynamic draws (moving cars at this frame's
// positions, from this frame's instance ring) -> candidates -> the dynamic selection of the slot
void selectDynamic(Host* h, Slot& s) {
    Core& c{*h->core};
    if (g.rtSkip & 1u) {   // (rt_skip 1: no dynamic scene, experiment)
        s.dynJobs = 0; s.dynTriCount = 0; s.probeN = 0; s.jobHashes.clear(); s.probeHashes.clear();
        writeSlotConstants(h, s); s.selected = true; return;
    }
    const auto t0{std::chrono::steady_clock::now()};
    JobSet js;
    if (h->flushDraws) r.flushed += h->flushDraws();   // draws of command buffers not submitted yet (the G-buffer's)
    bool cbvOk{true};
    {
        std::lock_guard lk{c.mu};
        r.inFrameDraws += c.frameDraws.size();
        r.selCalls++;
        js = buildJobs(c, c.frameDraws, true);
        cbvOk = cbvTableAlive(c);
    }
    if (!cbvOk) { updateCbvTable(h); r.cbvRebuilds++; }   // a material buffer went away: never hand the decode a stale address
    const auto t1{std::chrono::steady_clock::now()};
    absorbJobSet(h, js, false);
    if (!js.cams.empty()) r.passFrame = r.frameNo;
    if (r.passAddr != r.lastPass) { r.passChanges++; r.lastPass = r.passAddr; }
    if (auto cs{js.camSet.find(r.passAddr)}; cs != js.camSet.end()) {   // (probe: is the main view's descriptor set stable?)
        if (cs->second.first != r.lastPassSet) { r.passSetChanges++; r.lastPassSet = cs->second.first; }
        r.passSetCams = uint32_t(js.cams.size());
    }
    {
        std::vector<uint8_t> fromMain;
        const std::vector<uint64_t> ids{jobIds(js, r.passAddr, &r.copies, &fromMain)};
        if (g.debugJobs) {   // (the views of this frame's category 1 draws: address -> draws, ids)
            std::map<uint64_t, std::pair<uint32_t, uint32_t>> vc;
            for (size_t i = 0; i < js.jobs.size(); i++) if (js.jobs[i].category == 1 && js.jobs[i].kind == 0) { auto& e{vc[i < js.jobCam.size() ? js.jobCam[i] : 0]}; e.first++; if (ids[i]) e.second++; }
            std::string v;
            for (auto& [a, n] : vc) { char b[64]; std::snprintf(b, sizeof b, " %s%llx:%u/%u", a == r.passAddr ? "M" : "", (unsigned long long)(a & 0xFFFFFF), n.first, n.second); v += b; }
            r.viewDbg += " {" + v + " }";
        }
        r.dynJobList.clear(); r.dynIds.clear(); r.dynMain.clear();
        bool missing{false};
        for (size_t i = 0; i < js.jobs.size(); i++)
            if (ids[i] && js.jobs[i].pageSet == 0) {
                Job j{js.jobs[i]};
                j.matAddr = materialAddr(j, js.pages);   // (the decode reads the vehicle part table through it)
                missing |= !j.matAddr && (j.matRef & 1u);
                r.dynJobList.push_back(j);
                r.dynIds.push_back(ids[i]);
                r.dynMain.push_back(fromMain[i]);
            }
        if (missing && r.frameNo - r.cbvRefreshed > 60) { updateCbvTable(h); r.cbvRefreshed = r.frameNo; }   // new materials (a car spawned)
    }
    const auto t2{std::chrono::steady_clock::now()};
    // dynamic jobs: nearest first within the budget and radius (unknown positions count as near, to learn them)
    struct Cand { float d; uint64_t hash; const Job* j; uint32_t tris; };
    std::vector<Cand> cand;
    std::vector<Job> probe;
    s.probeHashes.clear();
    r.pendingProps = 0;
    for (size_t ji = 0; ji < r.dynJobList.size(); ji++) {
        const Job& j{r.dynJobList[ji]};
        if (j.kind != 0) continue;
        const uint32_t t{j.indexCount / 3 * std::min(j.instanceCount, 4096u)};
        if (!t) continue;
        const uint64_t hsh{r.dynIds[ji]};
        Job key{j};
        key.pad3 = UINT32_MAX;
        if (probe.size() < 4096) { probe.push_back(key); s.probeHashes.push_back(hsh); }
        if (r.propsInScene.count(hsh)) continue;   // in the static scene (still for kStillFrames)
        auto tr{r.track.find(hsh)};
        if (g.staticProps && tr != r.track.end() && tr->second.still(r.frameNo) && !r.missedProps.count(hsh)) {
            const float ex{tr->second.pos[0] - r.eye[0]}, ey{tr->second.pos[1] - r.eye[1]}, ez{tr->second.pos[2] - r.eye[2]};
            if (!r.haveEye || ex * ex + ey * ey + ez * ez >= kPropNear * kPropNear) r.pendingProps++;   // (the plan's own rules: not near the camera)
        }
        float dist{0};
        if (tr != r.track.end() && r.haveEye) {
            const float dx{tr->second.pos[0] - r.eye[0]}, dy{tr->second.pos[1] - r.eye[1]}, dz{tr->second.pos[2] - r.eye[2]};
            dist = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (dist > kDynRadius) continue;
        }
        cand.push_back({ dist, hsh, &j, t });
    }
    std::sort(cand.begin(), cand.end(), [](const Cand& a, const Cand& b) { return a.d < b.d; });
    // sticky selection: the same list (same triangle layout) lets every slot refit its BLAS instead of rebuilding it.
    // A selected object that isn't drawn this frame keeps its slots as degenerate triangles (layout unchanged); pick
    // again when a quarter of the triangles are such, every 2 s, or (at most twice a second) when something
    // unselected comes much nearer.
    std::vector<Cand> sel;
    std::vector<Job> absentJobs;
    absentJobs.reserve(r.selIds.size());   // (stable addresses: sel points into it)
    bool reselect{r.selAge >= 120 || r.selIds.empty() || r.selJobs.size() != r.selIds.size()};
    uint32_t substituted{0};
    if (!reselect) {
        std::unordered_map<uint64_t, const Cand*> byId;
        byId.reserve(cand.size());
        for (const Cand& cd : cand) byId.emplace(cd.hash, &cd);
        // a selected object's id can change from frame to frame while it is still drawn: ids number the draws of a mesh range
        // in the view that drew it most often, and that view (the main view, a shadow cascade, the player car's own shadow
        // map) and the count change as cascades are redrawn on some frames only. Driving in traffic, ~100 of ~400 selected
        // parts were "absent" on 2 frames of 3 (70 % of them drawn under another id), their triangles zeroed: a traffic car's
        // body left the scene every other frame and its shadow on itself and behind it flickered. Draws of one mesh range are
        // interchangeable in the soup (same triangle count, each with its own transform), so an absent id takes an unclaimed
        // draw of its mesh range this frame instead
        auto rangeKey = [](const Job& j) { Job k{j}; k.pad2 &= ~256u; return jobIdentity(k); };
        std::unordered_set<const Cand*> used;
        used.reserve(r.selIds.size());
        for (size_t k = 0; k < r.selIds.size(); k++) if (auto it{byId.find(r.selIds[k])}; it != byId.end()) used.insert(it->second);
        std::unordered_map<uint64_t, std::vector<const Cand*>> byRange;
        for (const Cand& cd : cand) if (!used.count(&cd)) byRange[rangeKey(*cd.j)].push_back(&cd);
        std::unordered_map<uint64_t, size_t> rangeNext;
        float far{0};
        uint64_t absentTris{0}, allTris{0};
        for (size_t k = 0; k < r.selIds.size(); k++) {
            auto it{byId.find(r.selIds[k])};
            if (it == byId.end()) {
                const uint64_t rk{rangeKey(r.selJobs[k])};
                const uint32_t want{r.selJobs[k].indexCount / 3 * std::min(r.selJobs[k].instanceCount, 4096u)};
                const Cand* sub{nullptr};
                if (auto br{byRange.find(rk)}; br != byRange.end())
                    for (size_t& n{rangeNext[rk]}; n < br->second.size() && !sub; n++)
                        if (br->second[n]->tris == want) sub = br->second[n];
                if (sub) {   // (the slot keeps its id: the list and the triangle layout stay the same, every slot still refits)
                    used.insert(sub);
                    sel.push_back({ sub->d, r.selIds[k], sub->j, sub->tris });
                    far = std::max(far, sub->d);
                    allTris += sub->tris;
                    substituted++;
                    continue;
                }
                Job aj{r.selJobs[k]};
                // not drawn this frame: some views are drawn every few frames only (the game's far shadow cascade every ~5,
                // others every 2-3), and parts only they draw (cars off screen, parts the main view culls) were zeroed in
                // between (their shadows flickered). For a while it keeps the triangles it had (copied from the last
                // frame's slot when the layout is the same), then zeros
                const bool recent{k < r.selSeen.size() && r.frameNo - r.selSeen[k] <= kDynKeepFrames};
                aj.pad2 |= recent ? 512u : 256u;   // decode: 512 leaves its slots alone (copied), 256 writes zeros
                absentJobs.push_back(aj);
                const uint32_t t{aj.indexCount / 3 * std::min(aj.instanceCount, 4096u)};
                sel.push_back({ 1e9f, r.selIds[k], &absentJobs.back(), t });
                absentTris += t; allTris += t;
                continue;
            }
            sel.push_back(*it->second);
            far = std::max(far, it->second->d);
            allTris += it->second->tris;
        }
        if (absentTris * 4 > allTris) { reselect = true; r.selMissing++; }
        if (!reselect && r.selAge >= 30)
            for (const Cand& cd : cand) {
                if (cd.d > std::min(far * 0.5f, 50.0f)) break;
                if (!r.selSet.count(cd.hash) && !used.count(&cd)) { reselect = true; r.selNear++; break; }
            }
    }
    if (reselect) {
        sel.clear();
        uint32_t tris{0};
        // nearest first until the budget is spent; then the object that did not fit goes entirely: candidates are parts (body,
        // wheels, glass, interior), and taking the rest of the budget from the next ones gave a traffic car its nearest parts
        // only (its shadow lost its back, and parts came and went as the distances changed: flicker)
        float cutD{1e30f};
        for (const Cand& cd : cand) {
            if (sel.size() >= 4096) break;
            if (tris + cd.tris > kDynBudget) { cutD = cd.d; break; }
            sel.push_back(cd);
            tris += cd.tris;
        }
        if (cutD < 1e29f && cutD > 0)
            sel.erase(std::remove_if(sel.begin(), sel.end(), [&](const Cand& cd) { return cd.d > cutD - kDynCarSpan; }), sel.end());
        std::sort(sel.begin(), sel.end(), [](const Cand& a, const Cand& b) { return a.hash < b.hash; });   // stable layout
        r.selIds.clear(); r.selSet.clear();
        for (const Cand& cd : sel) { r.selIds.push_back(cd.hash); r.selSet.insert(cd.hash); }
        r.selAge = 0;
        r.selN++;
    } else r.selAge++;
    if (reselect) r.selSeen.assign(sel.size(), r.frameNo);
    else for (size_t k = 0; k < sel.size() && k < r.selSeen.size(); k++) if (!(sel[k].j->pad2 & (256u | 512u))) r.selSeen[k] = r.frameNo;
    r.selJobs.clear();   // the selection's last known jobs (for frames where one isn't drawn)
    for (const Cand& cd : sel) { Job j{*cd.j}; j.pad2 &= ~(256u | 512u); r.selJobs.push_back(j); }
    r.selSubst += substituted;
    for (const Cand& cd : sel) if (cd.j->pad2 & (256u | 512u)) r.selAbsent++;
    if (g.debugJobs) {   // absent: the same mesh range drawn under another id (occurrence/view), with another vertex buffer, or not at all
        uint32_t nAbs{0}, nOcc{0}, nVtx{0}, nGone{0}, nSel{uint32_t(sel.size())};
        std::string goneInfo;
        float goneMin{1e9f}, goneMax{0}; uint64_t goneTris{0};
        for (size_t si = 0; si < sel.size(); si++) {
            const Cand& cd{sel[si]};
            if (!(cd.j->pad2 & 256u)) continue;
            nAbs++;
            bool occ{false}, vtx{false};
            for (const Cand& c2 : cand) {
                if (c2.j->indexAddr != cd.j->indexAddr || c2.j->firstIndex != cd.j->firstIndex || c2.j->indexCount != cd.j->indexCount) continue;
                if (c2.j->vtxAddr == cd.j->vtxAddr) occ = true; else vtx = true;
            }
            if (occ) nOcc++; else if (vtx) nVtx++;
            else {
                nGone++; goneTris += cd.tris;
                if (auto tr{r.track.find(cd.hash)}; tr != r.track.end() && r.haveEye) {
                    const float dx{tr->second.pos[0] - r.eye[0]}, dy{tr->second.pos[1] - r.eye[1]}, dz{tr->second.pos[2] - r.eye[2]};
                    const float dd{std::sqrt(dx * dx + dy * dy + dz * dz)};
                    goneMin = std::min(goneMin, dd); goneMax = std::max(goneMax, dd);
                }
            }
        }
        if (r.absDbgN == 15) {
            uint32_t byView[4]{};
            for (size_t ji = 0; ji < r.dynMain.size(); ji++) byView[std::min<uint32_t>(r.dynMain[ji], 3u)]++;
            char vb[96]; std::snprintf(vb, sizeof vb, " | this frame's ids by view: main %u, no camera %u, other %u", byView[1], byView[2], byView[3]);
            r.absDbg += vb;
        }
        if (nGone) { char gb[64]; std::snprintf(gb, sizeof gb, "[%.0f-%.0fm %lluk]", goneMin, goneMax, (unsigned long long)(goneTris / 1000)); goneInfo = gb; }
        char b[128]; std::snprintf(b, sizeof b, " %u:%u/%u/%u/%u%s+%u%s", r.frameNo & 1023u, nAbs, nOcc, nVtx, nGone, goneInfo.c_str(), substituted, r.selAge == 0 ? "*" : "");
        r.absDbg += b;
        if (r.absDbgN + 1 == 16 && !r.viewDbg.empty()) { h->log("reflections: views per frame (address: category 1 draws/ids, M = main):%s", r.viewDbg.c_str()); }
        if (r.absDbgN >= 16) r.viewDbg.clear();
        if (++r.absDbgN == 16) { h->log("reflections: selection absent per frame (frame:absent/same range other id/other vertex buffer/gone+substituted, * reselected; %u selected, %u candidates, %u copies):%s", nSel, uint32_t(cand.size()), r.copies, r.absDbg.c_str()); r.absDbg.clear(); }
        if (r.absDbgN >= 300) r.absDbgN = 0;
    }
    std::vector<Job> jobs;
    s.jobHashes.clear();
    s.probeN = uint32_t(probe.size());
    if (!probe.empty()) std::memcpy(s.probeJobs.p, probe.data(), probe.size() * sizeof(Job));
    uint64_t listHash{1469598103934665603ULL};
    uint32_t base{0};
    for (const Cand& cd : sel) {
        Job j{*cd.j};
        j.pad3 = base;
        jobs.push_back(j);
        s.jobHashes.push_back(cd.hash);
        listHash = (listHash ^ cd.hash) * 1099511628211ULL;
        base += cd.tris;
    }
    // kept objects: their ranges come from the last frame's slot if it was built last frame with this layout, else zeros
    s.keep.clear();
    {
        const Slot* prev{r.prevBuiltFrame != UINT32_MAX && r.prevBuiltFrame + 1 == r.frameNo && r.prevBuiltSlot != uint32_t(&s - r.slots.data()) ? &r.slots[r.prevBuiltSlot] : nullptr};
        const bool canKeep{prev && prev->built && prev->listHash == listHash && prev->dynTriCount == base};
        for (Job& j : jobs) {
            if (!(j.pad2 & 512u)) continue;
            const uint32_t t{j.indexCount / 3 * std::min(j.instanceCount, 4096u)};
            if (canKeep && t) {
                if (!s.keep.empty() && s.keep.back().srcOffset + s.keep.back().size == VkDeviceSize(j.pad3) * 48) s.keep.back().size += VkDeviceSize(t) * 48;
                else s.keep.push_back({ VkDeviceSize(j.pad3) * 48, VkDeviceSize(j.pad3) * 48, VkDeviceSize(t) * 48 });
                r.selKept++;
            } else j.pad2 = (j.pad2 & ~512u) | 256u;
        }
        s.keepFrom = canKeep ? r.prevBuiltSlot : UINT32_MAX;
    }
    s.update = s.built && listHash == s.listHash && s.updates < 120;
    s.updates = s.update ? s.updates + 1 : 0;
    s.listHash = listHash;
    s.dynJobs = uint32_t(jobs.size());
    s.dynTriCount = base;
    if (!jobs.empty()) std::memcpy(s.jobs.p, jobs.data(), jobs.size() * sizeof(Job));
    writeSlotConstants(h, s);
    s.selected = true;
    const auto t3{std::chrono::steady_clock::now()};
    r.buildMs += std::chrono::duration<double, std::milli>(t1 - t0).count();
    r.idsMs += std::chrono::duration<double, std::milli>(t2 - t1).count();
    r.selMs += std::chrono::duration<double, std::milli>(t3 - t2).count();
}

}   // namespace z12rays::rtmod
