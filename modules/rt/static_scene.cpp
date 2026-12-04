// The static scene: the snapshot plan, the decode in shares on Z12RAYS's queue, the sort by place, the BLAS pieces, and the
// recycling of retired scenes.
#include "rt_internal.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>

using namespace z12rays::rt;

namespace z12rays::rtmod {

constexpr uint32_t kDecodeSlices{64};      // static decode: workgroups sharing one draw's instances (forest draws: thousands)
constexpr double kDecodeMs{6.0};          // static decode: GPU time per present the shares aim at       // static decode jobs per present (a few ms of GPU each)
constexpr uint32_t kDedupeCap{1u << 23};                // static decode: (sub-mesh, instance) dedupe table entries (64 MB)

void freeScene(Host* h, StaticScene& s) { for (As& a : s.blas) freeAs(h, a); freeBuf(h, s.tris); freeBuf(h, s.recs); freeBuf(h, s.snap); s = {}; }
// a retired scene: its big buffers become the spare set the next rebuild reuses (allocating ~1.5 GB per rebuild stalls the
// driver for tens of ms); its BLAS object and snapshot go
void recycleScene(Host* h, StaticScene& s, StaticScene& spare) {
    if (!s.tris.b || spare.tris.b) { freeScene(h, s); return; }
    for (As& a : s.blas) if (a.as) { g.asDestroy(h->d->device, a.as, nullptr); a.as = VK_NULL_HANDLE; }
    freeBuf(h, s.snap);
    spare.tris = s.tris; spare.recs = s.recs;
    for (uint32_t i = 0; i < kChunks; i++) spare.blas[i].buf = s.blas[i].buf;
    s = {};
}

constexpr uint32_t kSnapTerrainInsts{16384}, kSnapTerrainCells{65536};   // (terrain records copied per draw: 2.3 MB and 2 MB at most)

// plan the snapshot: whole indirect/meta/compact buffers, the 64-byte transforms of classic draws; the GPU-driven draws from
// Z12RAYS's own culling when it is ready
bool planSnapshot(Host* h, const JobSet& js, const std::vector<uint64_t>& ids) {
    Core& c{*h->core};
    R::GpuCull& gc{r.gc};
    {   // another level (none of the carried pieces' heightmaps left; dropped below): its radius fit goes before the culling's radius
        std::lock_guard lk{c.mu};
        bool sameLevel{r.carryHeights.empty()};
        for (VkImageView v : r.carryHeights) if (v && c.views.count(v)) sameLevel = true;
        if (!sameLevel) r.radiusFit = 0;
    }
    const bool mirror{prepareStaticCull(h)};
    const uint64_t mCmds{mirror ? bufAddress(h, gc.outCmds) : 0}, mMeta{mirror ? bufAddress(h, gc.outMeta) : 0},
        mCount{mirror ? bufAddress(h, gc.outBatchCount) : 0}, mRecords{mirror ? bufAddress(h, gc.outRecords) : 0};
    std::unordered_set<uint64_t> mirroredJobs;
    uint32_t mirrored{0}, deduped{0}, unmirrored{0};
    std::vector<Job> jobs;
    std::vector<R::Region> regions;
    std::map<VkBuffer, VkDeviceSize> whole;                       // buffer -> dst offset
    std::map<std::pair<VkBuffer, VkDeviceSize>, VkDeviceSize> part; // (buffer, offset) -> dst offset (64 B)
    VkDeviceSize size{0};
    auto align = [](VkDeviceSize v) { return (v + 255) & ~VkDeviceSize(255); };
    std::unordered_set<uint64_t> props;
    std::unordered_map<VkImageView, uint32_t> slotOf;
    std::vector<VkImageView> tex{ VK_NULL_HANDLE };   // slot 0: "no texture"
    std::vector<TexSrc> texSrcs{ TexSrc{} };          // (each slot's source and format: read again when the game destroys the view)
    std::vector<VkFormat> texFmts{ VK_FORMAT_UNDEFINED };
    std::vector<VkImage> texImgs{ VK_NULL_HANDLE };
    std::vector<uint32_t> remap;
    // road surfaces (Carry): this frame's (to carry on), the live scene's the game did not draw this frame (carried in)
    std::vector<Carry> pendCarry;
    std::vector<VkBufferCopy> carryCopies;   // (live scene's snapshot -> this one)
    std::unordered_set<uint64_t> drawnRoads;
    uint32_t carried{0}, carryHeld{0}, carryGone{0}, carryFar{0};
    std::vector<std::pair<VkBuffer, std::vector<VkBufferCopy>>> roadCopies;   // (road layer pool buffers -> this snapshot)
    uint32_t fromRoad{0};
    // the order of the game's road decals: layers on one surface (asphalt, wear, paint, markings) blend over each other in it,
    // and the reflection kernels blend a stack the same way, the larger value on top (record [10], through the job's
    // drawIndexOffset, which classic draws leave unused). This frame's road pieces in the game's layering order (roadSequence),
    // numbered consistently with the orders the carried pieces got from earlier frames (a new piece between its known
    // neighbours), then all renumbered by rank (kOrderStep apart: the road layer's pieces go between). The piece recorded last
    // lies on top, except that the kernels put narrow pieces (markings) over the rest: recorded first, the asphalt hid them
    // (roadDecalLayers)
    std::unordered_map<uint64_t, uint32_t> roadOrder;
    std::vector<double> orderRanks;
    auto orderRank = [&](double v) { return uint32_t(std::lower_bound(orderRanks.begin(), orderRanks.end(), v) - orderRanks.begin() + 1) * kOrderStep; };   // (rank k: (k + 1) x kOrderStep, room below)
    {
        std::unordered_map<uint64_t, uint32_t> known;
        for (const Carry& cr : r.carry) known.emplace(cr.key, cr.order);
        for (const RoadPiece& rp : r.road) known.emplace(rp.c.key, rp.c.order);
        std::vector<uint64_t> seq;
        std::unordered_set<uint64_t> inSeq;
        RoadSeqDiag dg;   // (which pieces the main pass drew: the anchors' weights)
        for (const size_t i : roadSequence(js, &dg)) { const uint64_t k{roadKey(js.jobs[i])}; if (inSeq.insert(k).second) seq.push_back(k); }   // (the game's layering order)
        std::vector<double> v(seq.size(), 0.0);
        std::vector<char> has(seq.size(), 0);
        for (size_t i = 0; i < seq.size(); i++) if (auto it{known.find(seq[i])}; it != known.end()) { has[i] = 1; v[i] = it->second; }
        // known orders against this frame's: the rising run with the most weight stays (orderAnchors, anchorWeights: main pass
        // pieces first); the rest of the main pass's are placed afresh. A known piece only other passes drew keeps its order (its
        // place here is a guess from those passes': placed afresh, a piece the main view had ordered took the guess as soon as it
        // went out of view; while driving, 27 % of the stored piece pairs changed order from one plan to the next, 21 % since)
        std::vector<char> fixed(seq.size(), 0);
        {
            const std::vector<double> wt{anchorWeights(seq, dg)};
            const std::vector<char> keep{orderAnchors(v, has, wt)};
            const std::unordered_set<uint64_t> inMain(dg.mainKeys.begin(), dg.mainKeys.end());
            for (size_t i = 0; i < seq.size(); i++) {
                r.planKnownN += has[i];
                if (!has[i] || keep[i]) continue;
                has[i] = 0;
                if (!inMain.count(seq[i])) { fixed[i] = 1; r.planKeptSide++; continue; }
                v[i] = 0.0; r.planContra++;
            }
        }
        auto fill = [&](size_t a, size_t b) {   // the new pieces strictly between known a and b (SIZE_MAX: none on that side; kept orders stay)
            const size_t from{a == SIZE_MAX ? 0 : a + 1}, to{b == SIZE_MAX ? seq.size() : b};
            std::vector<size_t> free;
            for (size_t i = from; i < to; i++) if (!fixed[i]) free.push_back(i);
            const size_t m{free.size()};
            for (size_t k = 0; k < m; k++) {
                double& o{v[free[k]]};
                if (a != SIZE_MAX && b != SIZE_MAX) o = v[b] > v[a] ? v[a] + (v[b] - v[a]) * double(k + 1) / double(m + 1) : v[a] + 1e-3 * double(k + 1);
                else if (a != SIZE_MAX) o = v[a] + double(k + 1);
                else if (b != SIZE_MAX) o = v[b] - double(m - k);
                else o = double(k);
            }
        };
        size_t prev{SIZE_MAX};
        for (size_t i = 0; i < seq.size(); i++) if (has[i]) { fill(prev, i); prev = i; }
        fill(prev, SIZE_MAX);
        orderRanks = v;
        for (const Carry& cr : r.carry) if (!inSeq.count(cr.key)) orderRanks.push_back(cr.order);
        for (const RoadPiece& rp : r.road) if (!inSeq.count(rp.c.key)) orderRanks.push_back(rp.c.order);
        std::sort(orderRanks.begin(), orderRanks.end());
        orderRanks.erase(std::unique(orderRanks.begin(), orderRanks.end()), orderRanks.end());
        for (size_t i = 0; i < seq.size(); i++) roadOrder[seq[i]] = orderRank(v[i]);
        if (g.statusLog) {   // (the stored order against the last plan's: pieces in both, pairs the other way round, of them between materials)
            for (const Job& j : js.jobs) if (j.mode == 1 && j.posFormat == 2) r.roadMatOf[roadKey(j)] = j.matAddr;
            const auto& mat{r.roadMatOf};
            std::vector<std::pair<uint32_t, uint64_t>> byOrder;
            for (const auto& [k, o] : roadOrder) byOrder.push_back({ o, k });
            std::sort(byOrder.begin(), byOrder.end());
            std::vector<uint64_t> now;
            for (const auto& x : byOrder) now.push_back(x.second);
            std::unordered_map<uint64_t, uint32_t> pn;
            for (size_t i = 0; i < now.size(); i++) pn[now[i]] = uint32_t(i);
            std::vector<uint32_t> p; std::vector<uint64_t> m;
            for (const uint64_t k : r.planPrevOrder) if (const auto it{pn.find(k)}; it != pn.end()) { p.push_back(it->second); const auto mi{mat.find(k)}; m.push_back(mi == mat.end() ? 0 : mi->second); }
            for (size_t i = 0; i < p.size(); i++) for (size_t j = i + 1; j < p.size(); j++) if (p[i] > p[j]) { r.planFlip++; r.planFlipDiff += m[i] && m[j] && m[i] != m[j]; }
            r.planFlipPairs += uint64_t(p.size()) * (p.size() ? p.size() - 1 : 0) / 2;
            r.planPrevOrder = std::move(now);
        }
    }
    {
        std::lock_guard lk{c.mu};
        auto base = [&](VkBuffer b) -> std::pair<uint64_t, VkDeviceSize> {
            auto it{c.buffers.find(b)};
            return it == c.buffers.end() ? std::pair<uint64_t, VkDeviceSize>{ 0, 0 } : std::pair<uint64_t, VkDeviceSize>{ it->second.addr, it->second.size };
        };
        auto wholeBuf = [&](VkBuffer b, uint64_t& addr) -> bool {   // rewrite addr into the snapshot
            if (!b || !addr) return true;
            auto [ba, bs] {base(b)};
            if (!ba || addr < ba || addr >= ba + bs || bs > (64u << 20)) return false;
            auto it{whole.find(b)};
            if (it == whole.end()) { it = whole.emplace(b, size).first; regions.push_back({ b, 0, bs, size }); size = align(size + bs); }
            addr = (addr - ba) + it->second;   // offset in the snapshot (the base address is added below)
            return true;
        };
        auto partN = [&](VkBuffer b, uint64_t& addr, VkDeviceSize n) -> bool {
            if (!b || !addr) return true;
            auto [ba, bs] {base(b)};
            if (!ba || addr < ba) return false;
            const VkDeviceSize off{addr - ba};
            const VkDeviceSize len{std::min<VkDeviceSize>(n, bs - off)};
            if (off >= bs || len < 64) return false;
            auto it{part.find({ b, off })};
            if (it == part.end()) { it = part.emplace(std::make_pair(b, off), size).first; regions.push_back({ b, off, len, size }); size = align(size + len); }
            addr = it->second;
            return true;
        };
        auto part64 = [&](VkBuffer b, uint64_t& addr) -> bool { return partN(b, addr, 64); };
        auto slot = [&](VkImageView v, TexSrc src = {}) -> uint32_t {
            if (!v) return 0;
            auto it{slotOf.find(v)};
            if (it != slotOf.end()) return it->second;
            if (tex.size() >= kCookieSlot - 4) return 0;   // (kCookieSlot - 1: the cloud shadow cookie, - 2 and - 3: the final AO, - 4: velocity)
            slotOf[v] = uint32_t(tex.size());
            tex.push_back(v);
            const auto vi{c.views.find(v)};
            texSrcs.push_back(src); texFmts.push_back(vi != c.views.end() ? vi->second.format : VK_FORMAT_UNDEFINED);
            texImgs.push_back(vi != c.views.end() ? vi->second.image : VK_NULL_HANDLE);
            return uint32_t(tex.size() - 1);
        };
        // a carried piece's texture: the game may have destroyed its view since (texture streaming): the one its set holds now
        MatIndex matIdx;
        auto carriedTex = [&](Carry& cr, uint32_t e) {
            if (cr.tex[e] && !c.views.count(cr.tex[e])) cr.tex[e] = relinkView(c, cr.texSrc[e], cr.texFmt[e], &matIdx);
            return slot(cr.tex[e], cr.texSrc[e]);
        };
        for (size_t i = 0; i < js.jobs.size(); i++) {
            Job j{js.jobs[i]};
            if (j.category == 1) {   // dynamic, unless it has been still for a while: then it joins the static scene
                if (j.kind != 0 || !ids[i]) continue;
                const uint64_t hsh{ids[i]};
                auto tr{r.track.find(hsh)};
                if (!g.staticProps || tr == r.track.end() || !tr->second.still(r.frameNo)) continue;
                {   // not near the camera: the player's own car (paused, or parked by the driver) must stay a live vehicle; its
                    // static copy shaded in stripes in the ray-traced mirrors, and what is close by is seen the best
                    const float ex{tr->second.pos[0] - r.eye[0]}, ey{tr->second.pos[1] - r.eye[1]}, ez{tr->second.pos[2] - r.eye[2]};
                    if (ex * ex + ey * ey + ez * ez < kPropNear * kPropNear) continue;
                }
                // its instance records live in a per-frame ring: copy them with the snapshot
                uint64_t ia{j.instAddr + uint64_t(j.firstInstance) * 144};
                const VkDeviceSize n{VkDeviceSize(std::min(j.instanceCount, 4096u)) * 144};
                if (!partN(js.srcs[i].inst, ia, n)) continue;
                j.instAddr = ia;   // (snapshot offset; the decode reads instAddr + inst * 144 with inst = firstInstance + i)
                j.instCap = j.firstInstance + std::min(j.instanceCount, 4096u);
                j.pad2 |= 128u;
                props.insert(hsh);
            }
            const JobSrc& s{js.srcs[i]};
            if (j.category == 2 && mirror && j.kind == 2 && j.argStride == 40 && j.metaAddr && j.compactAddr && gc.cmdBufs.count(s.args)
                    && gc.countBufs.count(s.count) && gc.metaBufs.count(s.meta) && gc.recordBufs.count(s.compact)) {
                // GPU-driven: its draw arguments, counts, side table and instance records from Z12RAYS's culling (same layout, same
                // offsets); the views' copies of a batch draw then become one job
                j.argsAddr = j.argsAddr - base(s.args).first + mCmds; j.countAddr = j.countAddr - base(s.count).first + mCount;
                j.metaAddr = j.metaAddr - base(s.meta).first + mMeta; j.compactAddr = j.compactAddr - base(s.compact).first + mRecords;
                if (!mirroredJobs.insert(fnvHash(&j, sizeof j)).second) { deduped++; continue; }
                mirrored++;
                jobs.push_back(j);
                continue;
            }
            if (j.category == 2) unmirrored++;
            uint64_t a{j.argsAddr}, n{j.countAddr}, m{j.metaAddr}, cp{j.compactAddr}, o{j.objAddr}, p{j.primAddr};
            const bool snapArgs{j.kind != 0};
            if ((snapArgs && (!wholeBuf(s.args, a) || !wholeBuf(s.count, n))) || !wholeBuf(s.meta, m) || !wholeBuf(s.compact, cp)) continue;
            if (j.mode == 1 && (!partN(s.obj, o, 128) || !part64(s.prim, p))) continue;   // (cspInstance to instanceColors at +112)
            if (j.mode == 2 && !part64(s.prim, p)) continue;
            uint64_t ti{j.instAddr}, tc{j.cellAddr};
            if (j.mode == 2) {
                // terrain: its instance records (InstanceData, in the game's per-frame ring) and cell table (TerrainCellData, bound
                // per draw) change as the camera moves. Read live over the decode's ~30 presents they mixed frames: another frame's
                // cells (other levels of detail), or another cell's offset and scale, put terrain where there is none, and its
                // shadow covered large areas when driving fast. Both are copied with the snapshot, in the same copy
                const uint32_t first{j.kind == 0 ? j.firstInstance : 0}, n{std::min(j.kind == 0 ? j.instanceCount : j.instCap, kSnapTerrainInsts)};
                const uint32_t cells{std::min(j.metaCap, kSnapTerrainCells)};
                ti = j.instAddr + uint64_t(first) * 144;
                if (!n || !cells || !partN(s.inst, ti, VkDeviceSize(n) * 144) || !partN(s.cell, tc, std::max<VkDeviceSize>(64, VkDeviceSize(cells) * 32))) continue;
                j.instCap = first + n;
                j.metaCap = cells;
            }
            uint64_t mt{j.matAddr};
            if (j.mode == 1 && j.matRef == 0xFFFFFFFEu) {   // classic material: block + its layers, textures through a remap (version 0:
                                                            // MaterialUniforms_1_0, 160 B, and its layer, read up to +476)
                if (!partN(s.mat, mt, matBytes(j))) { j.matRef = 0xFFFFFFFFu; mt = 0; }
                else { j.texBase = uint32_t(remap.size()); for (uint32_t e = 0; e < 32; e++) remap.push_back(slot(s.tex[e], s.texSrc[e])); }
            }
            if (j.mode == 2 && j.matRef == 0xFFFFFFFDu) j.texBase = slot(s.baseTex);
            if (j.mode == 2 && (j.pad5 & 1u) && j.heightIdx < js.layerViews.size() && js.layerViews[j.heightIdx]) {   // its hole map for the
                const uint32_t hs{slot(js.layerViews[j.heightIdx])};                                                   // per-hit hole test (record [6])
                j.pad5 = 1u | ((hs + 1u) << 8);
            }
            // mark which addresses now point into the snapshot (offset form); fixed up once the snapshot buffer exists
            j.pad2 |= (snapArgs && j.argsAddr ? 1u : 0u) | (snapArgs && j.countAddr ? 2u : 0u) | (j.metaAddr ? 4u : 0u) | (j.compactAddr ? 8u : 0u)
                | (j.mode != 0 && j.objAddr && j.mode == 1 ? 16u : 0u) | (j.mode != 0 && j.primAddr ? 32u : 0u) | (j.mode == 1 && mt ? 64u : 0u)
                | (j.mode == 2 ? 128u | 512u : 0u);
            j.matAddr = mt;
            if (snapArgs) { j.argsAddr = a; j.countAddr = n; }
            j.metaAddr = m; j.compactAddr = cp;
            if (j.mode == 1) j.objAddr = o;
            if (j.mode != 0) j.primAddr = p;
            if (j.mode == 2) { j.instAddr = ti; j.cellAddr = tc; }
            if (j.mode == 1 && j.posFormat == 2) {   // a road surface: carried into the next plans while the game draws it no more
                const uint64_t key{roadKey(j)};
                const uint32_t ord{roadOrder[key]};
                j.drawIndexOffset = ord;
                if (drawnRoads.insert(key).second && j.kind == 0 && j.matRef == 0xFFFFFFFEu && (j.pad2 & (16u | 32u | 64u)) == (16u | 32u | 64u)
                        && !(j.pad2 & (1u | 2u | 4u | 8u | 128u | 512u)) && pendCarry.size() < kCarryCap) {
                    Carry cr;
                    cr.job = j; cr.objOff = j.objAddr; cr.primOff = j.primAddr; cr.matOff = j.matAddr; cr.key = key;
                    cr.tex = s.tex; cr.texSrc = s.texSrc; cr.seenEye = r.eye; cr.order = ord;
                    for (uint32_t e = 0; e < 32; e++) if (const auto vi{c.views.find(s.tex[e])}; s.tex[e] && vi != c.views.end()) cr.texFmt[e] = vi->second.format;
                    bool ok{true};
                    const VkBuffer bufs[5]{ s.index, s.vb[0], s.vb[1], s.vb[2], s.vb[3] };
                    for (int k = 0; k < 5 && ok; k++) {
                        if (!bufs[k]) continue;
                        const auto bi{c.buffers.find(bufs[k])};
                        ok = bi != c.buffers.end() && bi->second.addr;
                        if (ok) { cr.bufs[k] = bufs[k]; cr.addrs[k] = bi->second.addr; cr.sizes[k] = bi->second.size; }
                    }
                    if (ok) pendCarry.push_back(cr);
                }
            }
            jobs.push_back(j);
        }
        // the live scene's road surfaces the game did not draw this frame (behind the camera): their per-frame inputs copied from
        // the live scene's snapshot, while their geometry's buffers are alive and the camera is within the static radius of where
        // the game last drew them. Not after a level change (none of the level's heightmaps left)
        bool sameLevel{r.carryHeights.empty()};
        for (VkImageView v : r.carryHeights) if (v && c.views.count(v)) sameLevel = true;
        if (!sameLevel) {
            h->log("reflections: static plan: another level, %zu carried road surfaces and %zu of the road layer dropped", r.carry.size(), r.road.size());
            r.carry.clear(); r.carryHeights.clear(); r.carryKeys.clear(); roadClear(h); r.radiusFit = 0;
        }
        if (r.stat.snap.b && !r.carry.empty()) {
            const VkDeviceSize oldSize{r.stat.snap.size};
            std::unordered_map<uint64_t, VkDeviceSize> moved;   // live snapshot offset -> this snapshot's
            auto carryPart = [&](uint64_t from, VkDeviceSize n) -> uint64_t {
                if (from >= oldSize) return UINT64_MAX;
                n = std::min<VkDeviceSize>(n, oldSize - from);
                if (n < 64) return UINT64_MAX;
                auto it{moved.find(from)};
                if (it == moved.end()) { it = moved.emplace(from, size).first; carryCopies.push_back({ from, size, n }); size = align(size + n); }
                return it->second;
            };
            const float rr{sceneRadius() * sceneRadius()};
            for (const Carry& old : r.carry) {
                if (drawnRoads.count(old.key)) continue;   // (drawn this frame: its fresh copy)
                const float ex{r.eye[0] - old.seenEye[0]}, ey{r.eye[1] - old.seenEye[1]};
                if (ex * ex + ey * ey > rr) { carryFar++; continue; }
                bool alive{true};
                for (int k = 0; k < 5 && alive; k++) {
                    if (!old.bufs[k]) continue;
                    const auto bi{c.buffers.find(old.bufs[k])};
                    alive = bi != c.buffers.end() && bi->second.addr == old.addrs[k] && bi->second.size == old.sizes[k];
                }
                if (!alive) { carryGone++; continue; }
                if (pendCarry.size() >= kCarryCap) break;
                const uint64_t o{carryPart(old.objOff, 128)}, p{carryPart(old.primOff, 64)}, m{carryPart(old.matOff, matBytes(old.job))};
                if (o == UINT64_MAX || p == UINT64_MAX || m == UINT64_MAX) { carryGone++; continue; }
                Carry cr{old};
                Job j{old.job};
                j.objAddr = o; j.primAddr = p; j.matAddr = m;
                cr.order = orderRank(double(old.order));
                j.drawIndexOffset = cr.order;
                j.texBase = uint32_t(remap.size());
                for (uint32_t e = 0; e < 32; e++) remap.push_back(carriedTex(cr, e));
                cr.job = j; cr.objOff = o; cr.primOff = p; cr.matOff = m;
                drawnRoads.insert(old.key);
                pendCarry.push_back(cr);
                if (g.staticCarry) { jobs.push_back(j); carried++; }
                else carryHeld++;   // (rt_static_carry 0: not in this scene, carried on for the next)
            }
        }
        // the road layer's pieces: carried the same way, their inputs from their pool buffers (alive until this plan's scene swaps
        // in: roadSwap). The newest ones' own copies may still be pending: those are recorded before the plan's (beforeSssr)
        if (!r.road.empty()) {
            std::map<std::pair<VkBuffer, uint64_t>, VkDeviceSize> moved;
            std::map<VkBuffer, size_t> byBuf;
            auto poolPart = [&](const Buf& pb, uint64_t from, VkDeviceSize n) -> uint64_t {
                if (from >= pb.size) return UINT64_MAX;
                n = std::min<VkDeviceSize>(n, pb.size - from);
                if (n < 64) return UINT64_MAX;
                auto it{moved.find({ pb.b, from })};
                if (it == moved.end()) {
                    it = moved.emplace(std::make_pair(pb.b, from), size).first;
                    auto bi{byBuf.find(pb.b)};
                    if (bi == byBuf.end()) { bi = byBuf.emplace(pb.b, roadCopies.size()).first; roadCopies.push_back({ pb.b, {} }); }
                    roadCopies[bi->second].second.push_back({ from, size, n });
                    size = align(size + n);
                }
                return it->second;
            };
            const float rr{sceneRadius() * sceneRadius()};
            for (const RoadPiece& rp : r.road) {
                if (drawnRoads.count(rp.c.key)) continue;   // (drawn this frame: its fresh copy)
                const float ex{r.eye[0] - rp.c.seenEye[0]}, ey{r.eye[1] - rp.c.seenEye[1]};
                if (ex * ex + ey * ey > rr) { carryFar++; continue; }
                const Buf* pb{nullptr};
                for (const RoadPool& q : r.roadPools) if (q.gen == rp.gen) pb = &q.buf;
                bool alive{pb && pb->b};
                for (int k = 0; k < 5 && alive; k++) {
                    if (!rp.c.bufs[k]) continue;
                    const auto bi{c.buffers.find(rp.c.bufs[k])};
                    alive = bi != c.buffers.end() && bi->second.addr == rp.c.addrs[k] && bi->second.size == rp.c.sizes[k];
                }
                if (!alive) { carryGone++; continue; }
                if (pendCarry.size() >= kCarryCap) break;
                const uint64_t o{poolPart(*pb, rp.c.objOff, 128)}, p{poolPart(*pb, rp.c.primOff, 64)}, m{poolPart(*pb, rp.c.matOff, matBytes(rp.c.job))};
                if (o == UINT64_MAX || p == UINT64_MAX || m == UINT64_MAX) { carryGone++; continue; }
                Carry cr{rp.c};
                Job j{rp.c.job};
                j.objAddr = o; j.primAddr = p; j.matAddr = m;
                j.pad2 = (j.pad2 & kJobMatBits) | 16u | 32u | 64u;   // (offset form, as the plan's own)
                j.pad3 = UINT32_MAX;
                cr.order = orderRank(double(rp.c.order));
                j.drawIndexOffset = cr.order;
                j.texBase = uint32_t(remap.size());
                for (uint32_t e = 0; e < 32; e++) remap.push_back(carriedTex(cr, e));
                cr.job = j; cr.objOff = o; cr.primOff = p; cr.matOff = m;
                drawnRoads.insert(rp.c.key);
                pendCarry.push_back(cr);
                if (g.staticCarry) { jobs.push_back(j); fromRoad++; }
                else carryHeld++;
            }
        }
    }
    gc.planned = mirrored > 0; gc.mirrored = mirrored; gc.deduped = deduped; gc.unmirrored = unmirrored;
    if (jobs.empty()) return false;
    size = std::max<VkDeviceSize>(size, 256);   // (every region may be Z12RAYS's own: the snapshot still exists)
    if (r.snapBuf.b) freeBuf(h, r.snapBuf);   // a previous plan that never became a scene (the live scene owns its own snapshot)
    if (!makeBuf(h, r.snapBuf, size, VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true)) { h->log("reflections: no memory for the snapshot (%llu MB)", (unsigned long long)(size >> 20)); return false; }
    const uint64_t sb{bufAddress(h, r.snapBuf)};
    for (Job& j : jobs) {   // offsets -> addresses in the snapshot buffer
        if (j.pad2 & 1u) j.argsAddr += sb;
        if (j.pad2 & 2u) j.countAddr += sb;
        if (j.pad2 & 4u) j.metaAddr += sb;
        if (j.pad2 & 8u) j.compactAddr += sb;
        if (j.pad2 & 16u) j.objAddr += sb;
        if (j.pad2 & 32u) j.primAddr += sb;
        if (j.pad2 & 64u) j.matAddr += sb;
        if (j.pad2 & 128u) j.instAddr = j.instAddr + sb - uint64_t(j.firstInstance) * 144;
        if (j.pad2 & 512u) j.cellAddr += sb;
        j.pad2 &= kJobMatBits;   // (the decode reads the material's version and layers from these: kept, the rest were this plan's own flags)
    }
    r.snapJobs = std::move(jobs);
    r.snapRegions = std::move(regions);
    r.snapTex = std::move(tex);
    r.snapTexSrcs = std::move(texSrcs); r.snapTexFmts = std::move(texFmts); r.snapTexImgs = std::move(texImgs);
    r.snapRemap = std::move(remap);
    r.snapCarry = std::move(pendCarry);
    r.snapCarryCopies = std::move(carryCopies);
    r.snapCarrySrc = r.stat.snap.b;
    r.snapRoadCopies = std::move(roadCopies);
    r.snapOrderVals = orderRanks;
    r.roadPlanGen = r.roadGen; r.roadPlanned = true;   // (pieces up to this generation leave the pool when this scene swaps in)
    r.roadGen++;                                         // (pieces from here on: a pool buffer of their own)
    r.snapCarryHeights = js.heightViews.empty() ? r.carryHeights : js.heightViews;
    r.carried = carried; r.carryHeld = carryHeld; r.carryGone = carryGone; r.carryFar = carryFar;
    if (carried || carryHeld || carryGone || fromRoad) h->log("reflections: static plan: %u road surfaces carried over from the last scene (not drawn this frame), %u from the road layer, %u held (rt_static_carry 0), %u gone, %u out of range; %zu to carry on",
        carried, fromRoad, carryHeld, carryGone, carryFar, r.snapCarry.size());
    r.missedProps.clear();
    for (const auto& [id, t] : r.track) if (t.still(r.frameNo) && !props.count(id)) r.missedProps.insert(id);
    r.snapProps = std::move(props);
    r.snapFrame = r.frameNo;
    r.planEye = r.eye;
    r.planRadius = sceneRadius();
    r.planConfigRadius = g.staticRadius;
    r.planCull = g.staticCull;
    r.planCarry = g.staticCarry;
    r.snapPages = js.pages;
    r.snapHeights = terrainViews(js);
    r.snapMaxSub = js.maxSub;
    if (!r.snapFlag.b) makeBuf(h, r.snapFlag, 64, 0, false, true);
    r.snapState = 1;
    r.snapStateFrame = r.frameNo;
    return true;
}

StepClock g_sc;
static inline void scMark(const char* name) {
    const auto now{std::chrono::steady_clock::now()};
    if (g_sc.n < 16) { g_sc.name[g_sc.n] = name; g_sc.ms[g_sc.n] = std::chrono::duration<double, std::milli>(now - g_sc.t).count(); g_sc.n++; }
    g_sc.t = now;
}

// a static build step's GPU time (its command buffer on Z12RAYS's queue: one step per present, read when its fence has signalled)
static void staticTs(VkCommandBuffer cb, bool begin, int kind) {
    if (!r.sqp || !r.ts || !r.qreset || !r.timing) return;
    if (begin) { r.qreset(cb, r.sqp, 0, 2); r.ts(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, r.sqp, 0); }
    else { r.ts(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.sqp, 1); r.sqpKind = kind; }
}
static void staticTsRead(Host* h) {
    if (r.sqpKind < 0 || !r.sqp) return;
    uint64_t t[4]{};
    const VkResult qr{h->d->GetQueryPoolResults(h->d->device, r.sqp, 0, 2, sizeof t, t, 16, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT)};
    if (qr == VK_SUCCESS && t[1] && t[3] && t[2] >= t[0]) {
        const double ms{double(t[2] - t[0]) * r.tsPeriod / 1e6};
        const int k{r.sqpKind};
        r.sqpMax[k] = std::max(r.sqpMax[k], ms); r.sqpSum[k] += ms; r.sqpN[k]++;
        if (k == 0 && r.decLast != 0 && r.decUsed > 0 && ms > 0.25) {   // the decode's throughput (units per GPU ms): a cautious running estimate
            const double rate{r.decUsed / ms};
            r.decRate = std::clamp(rate < r.decRate ? rate : r.decRate * std::pow(rate / r.decRate, 0.3), 1e3, 1e9);   // (down at once, up gently)
        }
    }
    r.sqpKind = -1;
}

// one share of the static decode on Z12RAYS's queue (the first present: the dedupe clear and the culling)
static void decodeBatch(Host* h) {
    DeviceData& d{*h->d};
    const uint32_t n{uint32_t(r.staticJobList.size())}, base0{r.decodeBase};
    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    d.BeginCommandBuffer(r.scb, &bi);
    staticTs(r.scb, true, 0);
    const bool pre{base0 == 0 && !r.decodePre};   // the dedupe clear and Z12RAYS's culling: a present of their own (then the jobs)
    if (pre) r.decodePre = true;
    if (pre && r.decodeDd) {   // an object instance drawn in several views (main, shadow cascades, cube faces) is decoded once
        r.fill(r.scb, r.dedupe.b, 0, VK_WHOLE_SIZE, 0);
        barrier(h, r.scb, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
    }
    if (pre && r.gc.planned) {   // Z12RAYS's culling of the game's registry into the mirrors the GPU-driven jobs read: clear, place, compact
        const CullArgs* a{static_cast<const CullArgs*>(r.gc.args.p)};
        const uint32_t threads[3]{ std::max(a->groupCap, a->batchCap), a->instanceCap, a->cmdCap };
        struct { uint64_t args; uint32_t pass, pad; } pc{ bufAddress(h, r.gc.args), 0, 0 };
        d.CmdBindPipeline(r.scb, VK_PIPELINE_BIND_POINT_COMPUTE, g.cullPipe);
        for (uint32_t pass = 0; pass < 3; pass++) {
            pc.pass = pass;
            d.CmdPushConstants(r.scb, g.cullPl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
            const uint32_t groups{(threads[pass] + 63) / 64};
            d.CmdDispatch(r.scb, std::min(groups, 65535u), (groups + 65534) / 65535, 1);
            barrier(h, r.scb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
        }
    }
    if (pre) {   // + each job's cost (pass 6), read next present
        r.decLast = 0; r.decUsed = 0;
        if (r.jobCost.b && n > 0) {
            barrier(h, r.scb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
            d.CmdBindPipeline(r.scb, VK_PIPELINE_BIND_POINT_COMPUTE, g.pipe);
            d.CmdBindDescriptorSets(r.scb, VK_PIPELINE_BIND_POINT_COMPUTE, g.pl, 0, 1, &r.staticDecodeSet, 0, nullptr);
            for (uint32_t b0 = 0; b0 < n; b0 += 65535) {
                uint32_t cp[16]{ 6, r.decodeCap, 4096u, 1u };
                cp[11] = b0;
                d.CmdPushConstants(r.scb, g.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 64, cp);
                d.CmdDispatch(r.scb, std::min(65535u, n - b0), 1, 1);
            }
            r.costsPending = true;
        }
        if (r.terrainCov.b && n > 0) {   // + the terrain coverage (pass 7): every view's cells, the finest kept per texel, before any
                                         // terrain is decoded (later presents: in submission order after this barrier)
            r.fill(r.scb, r.terrainCov.b, 0, VK_WHOLE_SIZE, 0xFFFFFFFFu);
            barrier(h, r.scb, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
            d.CmdBindPipeline(r.scb, VK_PIPELINE_BIND_POINT_COMPUTE, g.pipe);
            d.CmdBindDescriptorSets(r.scb, VK_PIPELINE_BIND_POINT_COMPUTE, g.pl, 0, 1, &r.staticDecodeSet, 0, nullptr);
            for (uint32_t b0 = 0; b0 < n; b0 += 65535) {
                uint32_t cp[16]{ 7, r.decodeCap, 4096u, 1u };
                cp[11] = b0;
                d.CmdPushConstants(r.scb, g.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 64, cp);
                d.CmdDispatch(r.scb, std::min(65535u, n - b0), 1, 1);
            }
            barrier(h, r.scb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_READ_BIT);
        }
        staticTs(r.scb, false, 0);
        d.EndCommandBuffer(r.scb);
        VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &r.scb, 0, nullptr };
        { std::lock_guard l{d.submitMutex}; d.QueueSubmit(d.computeQueue, 1, &si, r.sfence); }
        r.decodeBatches++;
        return;
    }
    d.CmdBindPipeline(r.scb, VK_PIPELINE_BIND_POINT_COMPUTE, g.pipe);
    d.CmdBindDescriptorSets(r.scb, VK_PIPELINE_BIND_POINT_COMPUTE, g.pl, 0, 1, &r.staticDecodeSet, 0, nullptr);
    // this present's share of the decode, by the jobs' costs (pass 6: triangle-instances) against the measured throughput, ~kDecodeMs
    // of GPU time: whole jobs while they fit, else some draws of a big one, or some instance slices of one draw. A fixed 64 jobs a
    // present held forest draws (thousands of instances at full detail, 0.04-11 ms a draw) and took 100-240 ms of one present: a
    // frame hitch with every static rebuild (every 60 s parked, every ~500 m driving)
    uint32_t pc[16]{ 3, r.decodeCap, 4096u, 1u };
    pc[9] = r.decodeDd && g.staticDedupe ? kDedupeCap : 0;   // (width: dedupe table entries)
    pc[8] = kDecodeSlices;                                  // (remOff: the slices in all; eyeOff: the first; height: the first sub-draw)
    if (r.haveEye) { std::memcpy(&pc[12], r.planEye.data(), 12); std::memcpy(&pc[15], &r.planRadius, 4); }
    if (r.costsPending) {   // (the pre step's fence has signalled: its costs are in host memory)
        r.jobCostCpu.assign(static_cast<const uint32_t*>(r.jobCost.p), static_cast<const uint32_t*>(r.jobCost.p) + n);
        r.costsPending = false;
    }
    const double budget{kDecodeMs * r.decRate};
    double used{0};
    uint32_t ji{base0};
    r.decLast = 0;
    while (ji < n) {
        const Job& j{r.staticJobList[ji]};
        const double c{double(std::max(ji < r.jobCostCpu.size() ? r.jobCostCpu[ji] : 1u, 1u))};
        const uint32_t subs{j.kind != 0 ? std::clamp<uint32_t>(j.maxDraws, 1u, 65535u) : 1u};
        pc[11] = ji;
        if (r.decodeSub == 0 && r.decodeZ == 0 && used + c <= budget) {   // the whole job fits: take it, pack on
            pc[7] = 0; pc[10] = 0;
            d.CmdPushConstants(r.scb, g.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 64, pc);
            d.CmdDispatch(r.scb, 1, subs, kDecodeSlices);
            used += c; ji++; r.decLast = 1;
            continue;
        }
        if (used > 0) break;   // (it doesn't fit whole: it starts the next present)
        // a job larger than a present's budget on its own: some of its draws (taken as alike), or of one draw some instance slices
        const double perSub{c / subs};
        uint32_t s0{r.decodeSub}, s1, z0{r.decodeZ}, z1;
        if (perSub <= budget && z0 == 0) { s1 = std::min(subs, s0 + std::max(1u, uint32_t(budget / perSub))); z1 = kDecodeSlices; }
        else { s1 = s0 + 1; z1 = std::min(kDecodeSlices, z0 + std::clamp(uint32_t(kDecodeSlices * budget / perSub), 1u, kDecodeSlices)); }
        pc[7] = z0; pc[10] = s0;
        d.CmdPushConstants(r.scb, g.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 64, pc);
        d.CmdDispatch(r.scb, 1, s1 - s0, z1 - z0);
        used += perSub * (s1 - s0) * double(z1 - z0) / kDecodeSlices;
        if (z1 < kDecodeSlices) r.decodeZ = z1;
        else { r.decodeZ = 0; r.decodeSub = s1; if (s1 >= subs) { r.decodeSub = 0; ji++; } }
        r.decLast = 2;
        break;
    }
    r.decUsed = used;
    const uint32_t end{ji};
    staticTs(r.scb, false, 0);
    d.EndCommandBuffer(r.scb);
    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &r.scb, 0, nullptr };
    { std::lock_guard l{d.submitMutex}; d.QueueSubmit(d.computeQueue, 1, &si, r.sfence); }
    r.decodeBase = end; r.decodeBatches++;
}

// static scene: decode on Z12RAYS's queue (stage 1, in batches over presents), read the count, build the BLAS (stage 2), then swap in
// one piece of the static BLAS on Z12RAYS's compute queue (the fence is polled by staticStep, never waited on)
static void submitStaticChunk(Host* h, uint32_t i) {
    DeviceData& d{*h->d};
    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    d.BeginCommandBuffer(r.scb, &bi);
    staticTs(r.scb, true, 2);
    recordBuild(h, r.scb, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, triGeometry(h, r.next.tris, r.next.chunkCount[i], r.next.chunkFirst[i]),
        r.next.chunkCount[i], VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR, r.next.blas[i], r.staticScratch);
    staticTs(r.scb, false, 2);
    d.EndCommandBuffer(r.scb);
    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &r.scb, 0, nullptr };
    { std::lock_guard l{d.submitMutex}; d.QueueSubmit(d.computeQueue, 1, &si, r.sfence); }
}

// the static triangles sorted by place (z12rays_rt_sort.comp) on Z12RAYS's queue, into the sort buffers: count per cell, scan, scatter.
// false: not sorted (off, no pipeline, no memory): the pieces take the decode's order
static bool sortStatic(Host* h, uint32_t count) {
    DeviceData& d{*h->d};
    if (!g.staticSort || !g.sortPipe || !r.fill || count < 2) return false;
    if (!makeBuf(h, r.sortTris, r.next.tris.size, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true)
        || !makeBuf(h, r.sortRecs, r.next.recs.size, 0, true) || !makeBuf(h, r.sortCells, 262144 * 4, 0, true)) {
        static bool told{false};
        if (!told) { h->log("reflections: no memory for the static sort by place (%llu MB): pieces in decode order", (unsigned long long)((r.next.tris.size + r.next.recs.size) >> 20)); told = true; }
        freeBuf(h, r.sortTris); freeBuf(h, r.sortRecs);
        return false;
    }
    scMark("sortbufs");
    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    d.BeginCommandBuffer(r.scb, &bi);
    staticTs(r.scb, true, 1);
    r.fill(r.scb, r.sortCells.b, 0, VK_WHOLE_SIZE, 0);
    barrier(h, r.scb, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
    struct { uint64_t srcTris, srcRecs, dstTris, dstRecs, cells, opaqueOut; uint32_t count, pass; float eyeX, eyeY, invCell, pad0, pad1, pad2; } pc{
        bufAddress(h, r.next.tris), bufAddress(h, r.next.recs), bufAddress(h, r.sortTris), bufAddress(h, r.sortRecs), bufAddress(h, r.sortCells),
        bufAddress(h, r.staticCounter) + 48, count, 0, r.planEye[0], r.planEye[1], 256.0f / (2.0f * 1.05f * std::max(r.planRadius, 100.0f)), g.staticOpaque == 2 ? 1.0f : 0.0f, 0, 0 };
    static_assert(sizeof pc == 80);
    d.CmdBindPipeline(r.scb, VK_PIPELINE_BIND_POINT_COMPUTE, g.sortPipe);
    const uint32_t groups{(count + 255) / 256}, gx{std::min(groups, 65535u)}, gy{(groups + gx - 1) / gx};
    for (uint32_t pass = 0; pass < 3; pass++) {
        pc.pass = pass;
        d.CmdPushConstants(r.scb, g.sortPl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
        if (pass == 1) d.CmdDispatch(r.scb, 1, 1, 1); else d.CmdDispatch(r.scb, gx, gy, 1);
        barrier(h, r.scb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
    }
    staticTs(r.scb, false, 1);
    d.EndCommandBuffer(r.scb);
    scMark("sortrec");
    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &r.scb, 0, nullptr };
    { std::lock_guard l{d.submitMutex}; d.QueueSubmit(d.computeQueue, 1, &si, r.sfence); }
    return true;
}

void staticStep(Host* h, bool start) {
    DeviceData& d{*h->d};
    if (r.staticStage == 0 && start) {
        r.staticJobList = r.snapJobs;
        if (r.staticJobList.empty()) return;
        r.staticMaxSub = r.snapMaxSub;
        scMark("enter");
        if (r.spare.tris.b && !r.next.tris.b) { r.next.tris = r.spare.tris; r.next.recs = r.spare.recs; for (uint32_t i = 0; i < kChunks; i++) r.next.blas[i].buf = r.spare.blas[i].buf; r.spare = {}; }
        uint32_t cap{12u << 20};
        while (cap >= (1u << 20) && !(makeBuf(h, r.next.tris, VkDeviceSize(cap) * 48,
                VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true)
                && makeBuf(h, r.next.recs, VkDeviceSize(cap) * 48, 0, true))) { freeScene(h, r.next); cap /= 2; }
        scMark("tris");
        if (!r.next.tris.b) { h->log("reflections: no memory for the static scene"); return; }
        // the road layer's two halves at the end of the buffers (the decode stays below them; the sort copies only the decoded)
        r.next.cap = cap; r.next.roadHalf = std::min(kRoadHalfMax, cap / 16); r.next.roadBase = cap - 2 * r.next.roadHalf;
        r.next.count = r.next.roadBase;   // capacity until the decode reports the real count
        makeBuf(h, r.staticJobs, r.staticJobList.size() * sizeof(Job));
        std::memcpy(r.staticJobs.p, r.staticJobList.data(), r.staticJobList.size() * sizeof(Job));
        makeBuf(h, r.staticPages, std::max<size_t>(r.snapPages.size(), 16) * 8);
        std::memset(r.staticPages.p, 0, std::max<size_t>(r.snapPages.size(), 16) * 8);
        std::memcpy(r.staticPages.p, r.snapPages.data(), r.snapPages.size() * 8);
        scMark("jobs+pages");
        std::memset(r.staticCounter.p, 0, 128);
        if (makeBuf(h, r.terrainCov, VkDeviceSize(4) * 512 * 512 * 4, 0, true)) {   // (its address in terr[14..15]: the decode's coverage test)
            const uint64_t ca{bufAddress(h, r.terrainCov)};
            static_cast<uint32_t*>(r.staticCounter.p)[30] = uint32_t(ca); static_cast<uint32_t*>(r.staticCounter.p)[31] = uint32_t(ca >> 32);
        }
        if (g.staticOpaque && r.cbvTable.b) {   // the decode's opacity classification (stats[5..7]: on, the material CBV table)
            uint32_t* sc{static_cast<uint32_t*>(r.staticCounter.p)};
            const uint64_t cbv{bufAddress(h, r.cbvTable)};
            sc[13] = 1; sc[14] = uint32_t(cbv); sc[15] = uint32_t(cbv >> 32);
        }
        const bool dd{makeBuf(h, r.dedupe, VkDeviceSize(kDedupeCap) * 8, 0, true)};
        scMark("dedupe");
        makeBuf(h, r.jobCost, std::max<size_t>(r.staticJobList.size(), 16) * 4, 0, false, true);
        writeDecodeSet(h, r.staticDecodeSet, r.staticJobs, r.staticPages, r.staticCounter, r.next.tris, r.next.recs, r.snapHeights, dd ? &r.dedupe : nullptr, &r.jobCost);
        scMark("set");
        r.decodeCap = r.next.roadBase; r.decodeDd = dd; r.decodeBase = 0; r.decodeBatches = 0; r.decodePre = false; r.decodeSub = 0; r.decodeZ = 0; r.next.opaque = 0; r.next.opaqueChunks = 0;
        decodeBatch(h);   // (the first batch; the rest one per present: a whole static decode at once stalls frames for ~300 ms)
        scMark("batch");
        r.staticStage = 1;
        r.stageT0 = std::chrono::steady_clock::now();
        return;
    }
    if (r.staticStage == 0 || d.WaitForFences(d.device, 1, &r.sfence, VK_TRUE, 0) != VK_SUCCESS) return;
    d.ResetFences(d.device, 1, &r.sfence);
    staticTsRead(h);
    const double stageMs{std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - r.stageT0).count()};
    if (r.staticStage == 1 && r.decodeBase < uint32_t(r.staticJobList.size())) { decodeBatch(h); return; }   // (the next batch)
    if (r.staticStage == 1) {
        const uint32_t total{static_cast<uint32_t*>(r.staticCounter.p)[11]}, room{r.next.count};   // (within the plan's radius; the buffers' room)
        const uint32_t count{std::min(total, room)};
        // overflow: the decode kept what fit in its order, the road pieces carried from earlier plans last (the road behind the
        // car, what the mirrors show: it went missing in dense parts). The next plan's radius is fitted to the buffers (by the
        // share that fits, 90 % of the room: the geometry is denser near the camera than the area's square root assumes, which
        // took two plans to fit while driving), so what stays out is the farthest geometry; it grows back 15 % a plan while a
        // plan fills less than 70 %
        if (total > room) {
            r.radiusFit = std::clamp(r.planRadius * 0.9f * float(room) / float(total), 400.0f, g.staticRadius);
            r.fitReplan = r.radiusFit < r.planRadius - 1.0f;   // (at once when this scene swaps in; not at the floor, where it would loop)
            h->log("reflections: static scene full: %u triangles within %.0f m for room for %u; the next plan within %.0f m", total, r.planRadius, room, r.radiusFit);
        } else if (r.radiusFit > 0.0f && float(total) < 0.7f * float(room)) {
            r.radiusFit = r.planRadius * 1.15f;
            if (r.radiusFit >= g.staticRadius) r.radiusFit = 0.0f;
        }
        h->log("reflections: static decode done in %.0f ms over %u batches (%zu jobs, %u triangles, sub-draws up to %u); GPU-driven draws: %u from Z12RAYS's culling (%u view copies merged), %u from the game's",
            stageMs, r.decodeBatches, r.staticJobList.size(), count, r.staticMaxSub, r.gc.mirrored, r.gc.deduped, r.gc.unmirrored);
        {   uint32_t ln[5]{};   // (jobs by their material's layers; the decode keeps the layered ones' second UV set)
            for (const Job& j : r.staticJobList) if (!(j.pad2 & kJobMatV0)) ln[jobLayers(j)]++;
            if (ln[2] + ln[3] + ln[4]) h->log("reflections: static layered materials: %u jobs with 2 layers, %u with 3, %u with 4 (%u single)", ln[2], ln[3], ln[4], ln[1]); }
        r.next.count = count;
        scMark("count");
        {   const uint32_t* b{static_cast<uint32_t*>(r.staticCounter.p)};   // (the decode's opacity classes, triangles before culling and dedupe)
            h->log("reflections: static opacity classes: opaque %u; tested: vehicle %u, terrain %u, decal %u, terrain map %u, unread %u, v0 %u, v1.5 %u",
                b[7], b[0], b[1], b[2], b[3], b[4], b[5], b[6]);
            if (b[16]) h->log("reflections: static terrain: %u cells drawn by all views, %u distinct kept, %u triangles under a finer cell dropped, %u impossible cells", b[16], b[19], b[18], b[17]); }
        if (sortStatic(h, count)) { r.staticStage = 3; r.stageT0 = std::chrono::steady_clock::now(); return; }   // (the pieces next present)
        r.staticStage = 4;
    }
    if (r.staticStage == 3) {   // sorted: the scene takes the sorted copy; the decode's buffers are the next rebuild's sort destination
        std::swap(r.next.tris, r.sortTris); std::swap(r.next.recs, r.sortRecs);
        r.next.opaque = std::min(static_cast<uint32_t*>(r.staticCounter.p)[12], r.next.count);
        h->log("reflections: static triangles sorted by place in %.0f ms (%u of %u opaque to shadow rays)", stageMs, r.next.opaque, r.next.count);
        r.staticStage = 4;
    }
    if (r.staticStage == 4) {
        const uint32_t count{r.next.count};
        Buf& scratch{r.staticScratch};   // (kept between rebuilds; grows when a bigger scene needs more)
        r.next.chunks = std::min(std::min(kChunks, g.staticChunks), std::max(1u, (count + kChunkTris - 1) / kChunkTris));
        // the opaque triangles (first) and the see-through ones in pieces of their own, by their shares (one each at least)
        const uint32_t nO{r.next.opaque}, nT{count - std::min(count, nO)};
        uint32_t cO{0};
        if (nO > 0 && nT == 0) cO = r.next.chunks;
        else if (nO > 0 && r.next.chunks >= 2) cO = std::clamp<uint32_t>(uint32_t(std::lround(double(r.next.chunks) * nO / count)), 1u, r.next.chunks - 1);
        if (nO > 0 && nT > 0 && r.next.chunks < 2) cO = 0;   // (one piece: mixed, tested as before)
        r.next.opaqueChunks = cO;
        bool ok{count > 0 && count < (1u << 24)};   // (the chunk's first triangle travels in the 24-bit instance custom index)
        for (uint32_t i = 0; ok && i < r.next.chunks; i++) {
            const bool op{i < cO};
            const uint32_t first{op ? 0u : (cO ? nO : 0u)}, n{op ? nO : count - first}, pieces{op ? cO : r.next.chunks - cO}, k{op ? i : i - cO};
            const uint32_t per{(n + pieces - 1) / pieces};
            r.next.chunkFirst[i] = first + k * per;
            r.next.chunkCount[i] = std::min(per, n - std::min(n, k * per));
            ok = r.next.chunkCount[i] > 0 && createAs(h, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
                triGeometry(h, r.next.tris, r.next.chunkCount[i], r.next.chunkFirst[i]), r.next.chunkCount[i],
                VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR, r.next.blas[i], scratch);
        }
        scMark("createAs");
        if (!ok) { h->log("reflections: static BLAS failed (%u triangles)", count); freeScene(h, r.next); r.staticStage = 0; return; }
        r.next.built = 0;
        submitStaticChunk(h, 0);
        r.staticStage = 2;
        r.stageT0 = std::chrono::steady_clock::now();
        return;
    }
    if (r.staticStage == 2 && ++r.next.built < r.next.chunks) { submitStaticChunk(h, r.next.built); return; }   // (the next piece, next present)
    if (r.staticStage == 2) {
        h->log("reflections: static BLAS built in %.0f ms (%u triangles, %u pieces, one per present); GPU per present: decode batch max %.1f avg %.1f ms (%u), sort %.1f ms, BLAS piece max %.1f avg %.1f ms (%u); decode throughput %.0f units/ms",
            stageMs, r.next.count, r.next.chunks, r.sqpMax[0], r.sqpN[0] ? r.sqpSum[0] / r.sqpN[0] : 0.0, r.sqpN[0], r.sqpMax[1], r.sqpMax[2], r.sqpN[2] ? r.sqpSum[2] / r.sqpN[2] : 0.0, r.sqpN[2],
            r.decRate);
        for (int k = 0; k < 3; k++) { r.sqpMax[k] = r.sqpSum[k] = 0; r.sqpN[k] = 0; }
        r.retired.push_back({ r.frameNo + kSlots + 1, r.stat });   // (with its snapshot)
        r.next.snap = r.snapBuf;   // the new scene's records point into this snapshot: it lives as long as the scene
        // the props it holds, except those that moved after the snapshot (a car parked, then teleported while the scene was
        // being built): they stay dynamic, and their stale copy in this scene goes with the next rebuild
        r.propsInScene.clear();
        bool stale{false};
        for (const uint64_t p : r.snapProps) {
            const auto tr{r.track.find(p)};
            if (tr != r.track.end() && tr->second.lastMoved > r.snapFrame) { stale = true; continue; }
            r.propsInScene.insert(p);
        }
        r.staticDirty = stale || r.fitReplan;   // (a full scene: the fitted plan next, not after the next 450 m or 60 s)
        r.fitReplan = false;
        r.staticEye = r.planEye;
        r.snapBuf = {};
        r.stat = r.next;
        r.carry = std::move(r.snapCarry); r.carryHeights = std::move(r.snapCarryHeights);   // (offsets in this scene's snapshot)
        r.snapCarry.clear(); r.snapCarryCopies.clear(); r.snapCarrySrc = VK_NULL_HANDLE; r.snapRoadCopies.clear();
        r.statSwapFrame = r.frameNo;   // (the kernels average fast for a while after a new scene: Z12RAYS_SCENE_AGE)
        // the scene's classic/terrain textures: a fresh remap buffer (the old one stays valid for frames in flight), with the
        // road layer's two halves after the scene's
        const size_t remapRoad{(std::max<size_t>(r.snapRemap.size(), 32) + 31) & ~size_t(31)};
        if (makeBuf(h, r.nextRemap, (remapRoad + 2 * size_t(kRoadRemapSets) * 32) * 4)) {
            std::memcpy(r.nextRemap.p, r.snapRemap.data(), r.snapRemap.size() * 4);
            r.roadRemapBase = uint32_t(remapRoad);
            StaticScene old; old.recs = r.remapBuf;   // retire the previous remap buffer with the scene
            r.retired.push_back({ r.frameNo + kSlots + 1, old });
            r.remapBuf = r.nextRemap;
            r.nextRemap = {};
            r.texViews = r.snapTex; r.texSrcs = r.snapTexSrcs; r.texFmts = r.snapTexFmts; r.texImgs = r.snapTexImgs;
            r.slotUsers.assign(r.texViews.size(), {});
            for (size_t e = 0; e < r.snapRemap.size(); e++) if (const uint32_t sl{r.snapRemap[e]}; sl && sl < r.slotUsers.size()) r.slotUsers[sl].push_back(uint32_t(e));
            r.texVersion++;
        }
        r.next = {};
        r.staticStage = 0;
        r.lastStatic = std::chrono::steady_clock::now();
        r.ready = true;
        roadSwap(h);   // (the pieces it carries leave the road layer; the rest are decoded into its own halves)
    }
}

}   // namespace z12rays::rtmod
