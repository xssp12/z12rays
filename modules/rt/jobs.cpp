// Draws -> decode jobs: descriptors resolved to device addresses, the job set of a frame's draws, and the identity of an
// object across frames.
#include "rt_internal.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>

using namespace z12rays::rt;

namespace z12rays::rtmod {

// buffer descriptor (set, binding, element) as bound for a draw, with its dynamic offset, as a device address
// (optionally the buffer and the bytes from the address to the end of the range)
uint64_t resolve(Core& c, const Draw& dr, Bind b, uint32_t element, uint32_t* failures, VkBuffer* outBuf, VkDeviceSize* remain) {
    if (!b.ok() || b.set >= 8) { ++*failures; return 0; }
    const BoundSet& bs{(*dr.sets)[b.set]};
    const uint32_t key{(b.binding << 16) | element};
    BufRange r{};
    if (bs.pushed) {
        auto it{bs.pushed->bufs.find(key)};
        if (it == bs.pushed->bufs.end()) { ++*failures; return 0; }
        r = it->second;
    } else {
        auto si{c.sets.find(bs.set)};
        if (si == c.sets.end()) { ++*failures; return 0; }
        auto it{si->second.bufs.find(key)};
        if (it == si->second.bufs.end()) { ++*failures; return 0; }
        r = it->second;
        // dynamic offset: dynamic descriptors are numbered in binding order (per-layout map, built once)
        if (!bs.dyn.empty()) {
            static std::unordered_map<VkDescriptorSetLayout, std::unordered_map<uint32_t, uint32_t>> dynBase;   // binding -> first dynamic index (dynamic bindings only)
            auto dit{dynBase.find(si->second.layout)};
            if (dit == dynBase.end()) {
                std::unordered_map<uint32_t, uint32_t> m;
                auto li{c.layouts.find(si->second.layout)};
                if (li != c.layouts.end()) {
                    std::vector<LayoutBinding> lb{li->second};
                    std::sort(lb.begin(), lb.end(), [](auto& x, auto& y) { return x.binding < y.binding; });
                    uint32_t k{0};
                    for (const auto& e : lb)
                        if (e.type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || e.type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) { m[e.binding] = k; k += e.count; }
                }
                dit = dynBase.emplace(si->second.layout, std::move(m)).first;
            }
            auto bit{dit->second.find(b.binding)};
            if (bit != dit->second.end() && bit->second + element < bs.dyn.size()) r.offset += bs.dyn[bit->second + element];
        }
    }
    auto bi{c.buffers.find(r.buffer)};
    if (bi == c.buffers.end() || !bi->second.addr) { ++*failures; return 0; }
    if (outBuf) *outBuf = r.buffer;
    if (remain) *remain = r.range == VK_WHOLE_SIZE || r.offset + r.range > bi->second.size ? (bi->second.size > r.offset ? bi->second.size - r.offset : 0) : r.range;
    return bi->second.addr + r.offset;
}

TexSrc imageSource(Core& c, const Draw& dr, Bind b, uint32_t element, Bind mat) {
    if (!b.ok() || b.set >= 8) return {};
    const BoundSet& bs{(*dr.sets)[b.set]};
    if (bs.pushed) return {};
    TexSrc t{ bs.set, (b.binding << 16) | element };
    if (mat.ok() && mat.set == b.set && bs.dyn.empty())   // (a dynamic offset would make the block's identity the offset's)
        if (const auto si{c.sets.find(bs.set)}; si != c.sets.end())
            if (const auto bi{si->second.bufs.find(mat.binding << 16)}; bi != si->second.bufs.end() && bi->second.buffer) {
                t.matBuf = bi->second.buffer; t.matOff = bi->second.offset; t.matKey = mat.binding << 16; }
    return t;
}
static VkImageView liveView(Core& c, const SetInfo& si, uint32_t key, VkFormat fmt, bool anyFormat) {
    const auto it{si.imgs.find(key)};
    if (it == si.imgs.end() || !it->second) return VK_NULL_HANDLE;
    const auto vi{c.views.find(it->second)};
    return vi != c.views.end() && (anyFormat || fmt == VK_FORMAT_UNDEFINED || vi->second.format == fmt) ? it->second : VK_NULL_HANDLE;
}
static bool holdsMaterial(const SetInfo& si, const TexSrc& src) {
    const auto bi{si.bufs.find(src.matKey)};
    return bi != si.bufs.end() && bi->second.buffer == src.matBuf && bi->second.offset == src.matOff;
}
VkImageView relinkView(Core& c, TexSrc& src, VkFormat fmt, MatIndex* idx) {
    if (!src.set) return VK_NULL_HANDLE;
    const auto si{c.sets.find(src.set)};
    if (si != c.sets.end()) {
        const bool same{src.matBuf && holdsMaterial(si->second, src)};
        if (same || !src.matBuf) return liveView(c, si->second, src.key, fmt, same);
    }
    if (!src.matBuf || !idx) return VK_NULL_HANDLE;
    if (!idx->built) {   // (the set went, or holds another material now: the set that holds the material's block)
        for (const auto& [set, info] : c.sets)
            for (const auto& [k, br] : info.bufs) {
                if (!br.buffer) continue;
                auto [it, fresh] {idx->m.try_emplace({ br.buffer, br.offset, k }, set)};
                if (!fresh && it->second != set) it->second = VK_NULL_HANDLE;
            }
        idx->built = true;
    }
    const auto it{idx->m.find({ src.matBuf, src.matOff, src.matKey })};
    if (it == idx->m.end() || !it->second) return VK_NULL_HANDLE;
    const auto ni{c.sets.find(it->second)};
    if (ni == c.sets.end()) return VK_NULL_HANDLE;
    const VkImageView v{liveView(c, ni->second, src.key, fmt, true)};
    if (v) src.set = it->second;
    return v;
}
VkImageView resolveImage(Core& c, const Draw& dr, Bind b, uint32_t element) {
    if (!b.ok() || b.set >= 8) return VK_NULL_HANDLE;
    const BoundSet& bs{(*dr.sets)[b.set]};
    const uint32_t key{(b.binding << 16) | element};
    if (bs.pushed) { auto it{bs.pushed->imgs.find(key)}; return it == bs.pushed->imgs.end() ? VK_NULL_HANDLE : it->second; }
    auto si{c.sets.find(bs.set)};
    if (si == c.sets.end()) return VK_NULL_HANDLE;
    auto it{si->second.imgs.find(key)};
    return it == si->second.imgs.end() ? VK_NULL_HANDLE : it->second;
}

constexpr uint32_t kCloudCookieBinding{56};   // cloudTransmittanceCookie (sceneSpace t9)
constexpr uint32_t kCookieBinding{64};  // clusterCookiesFwd[8] (sceneSpace t17)
constexpr uint32_t kLightDataBinding{51};   // LightDataBuffer (sceneSpace t4 + the t shift 47): LightData, 64 B each

// draws -> decode jobs (caller holds c.mu). dynamicOnly: CPU bindless draws (vehicles, props) only
CamVotes frameCamVotes(Core& c, const std::vector<Draw>& draws) {
    CamVotes cv;
    VkPipeline lastPipe{VK_NULL_HANDLE};
    const VsInfo* v{nullptr}; bool colour{false};
    const void* lastSets{nullptr}; uint64_t lastCa{0};
    for (const Draw& dr : draws) {
        if (dr.pipe != lastPipe) {
            lastPipe = dr.pipe; v = nullptr; colour = false; lastSets = nullptr;
            const auto pi{c.pipes.find(dr.pipe)};
            if (pi == c.pipes.end() || !pi->second.vs || !pi->second.fs) continue;
            const auto vi{g.vs.find(pi->second.vs)};   // (analysed by buildJobs: a pipeline it has not seen yet votes from its next frame)
            const auto fi{g.fs.find(pi->second.fs)};
            if (vi == g.vs.end() || fi == g.fs.end() || !vi->second.pass.ok() || fi->second.empty) continue;
            v = &vi->second; colour = true;
        }
        if (!colour) continue;
        if (dr.sets.get() != lastSets) {   // (consecutive draws share one snapshot of the bound sets)
            lastSets = dr.sets.get();
            uint32_t fails{0}; VkBuffer cbuf{};
            lastCa = resolve(c, dr, v->pass, 0, &fails, &cbuf);
            if (lastCa && cbuf && !cv.src.count(lastCa)) if (auto bi{c.buffers.find(cbuf)}; bi != c.buffers.end()) cv.src[lastCa] = { cbuf, lastCa - bi->second.addr };
            if (lastCa && !cv.sunData.count(lastCa)) {
                VkDeviceSize rem{0};
                if (const uint64_t da{resolve(c, dr, Bind{ v->pass.set, kLightDataBinding }, 0, &fails, nullptr, &rem)}) cv.sunData[lastCa] = { da, uint64_t(rem) };
            }
        }
        if (lastCa) cv.cams[lastCa] += dr.camHint ? dr.hintDraws : 1u;
    }
    return cv;
}

// a finished frame's draws (Core::readyDraws: in arrival order) in the order the GPU ran them: by (Draw::cb, Draw::idx), the
// command buffers' submit ranks and the draws' places in them, which the core set at present. Only where the order matters:
// the road layering (roadSequence), a static plan's (each road piece's first draw)
void sortDraws(std::vector<Draw>& draws) {
    const auto t0{std::chrono::steady_clock::now()};
    auto key = [&](size_t i) { return uint64_t(draws[i].cb) << 32 | draws[i].idx; };
    bool sorted{true};
    for (size_t i = 1; i < draws.size() && sorted; i++) sorted = key(i - 1) <= key(i);
    if (!sorted) {
        std::vector<uint32_t> perm(draws.size());
        for (size_t i = 0; i < perm.size(); i++) perm[i] = uint32_t(i);
        std::stable_sort(perm.begin(), perm.end(), [&](uint32_t a, uint32_t b) { return key(a) < key(b); });
        std::vector<Draw> out;
        out.reserve(draws.size());
        for (size_t i = 0; i < perm.size(); i++) { r.ordMoved += perm[i] != i; out.push_back(std::move(draws[perm[i]])); }
        draws.swap(out);
    }
    r.ordSorts++;
    r.ordSortUs += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
}

JobSet buildJobs(Core& c, const std::vector<Draw>& draws, bool dynamicOnly, bool roadsOnly) {
    JobSet js;
    auto& [jobs, pages, pageSets, total, bindless, gpuDriven, failures, noVs, maxSub, strides, cams, undecoded, formats, heightViews, layerViews,
        classicN, terrainN, packedN, w2sOff, eyeOff, remOff, shOff, pssmOff, sunDirOff, sunRadOff, sunIdOff, cloudExtOff, cloudBiasOff, bindlessSet, instAddr, srcs, camSrc, jobCam, emisOff, camLights, camCookies, camSet, pipeClass] {js};
    total = uint32_t(draws.size());
    // the same object drawn in several passes (main view, shadow cascades, cube faces): decode it once
    struct DrawKey {
        std::array<uint32_t, 4> push; VkBuffer index; VkDeviceSize indexOffset; uint32_t indexCount, instanceCount, firstIndex, firstInstance; int32_t vertexOffset;
        VkBuffer vb0; VkDeviceSize vbOffset0; VkDescriptorSet s3; uint32_t dyn3; uint8_t kind;
        bool operator==(const DrawKey& o) const { return std::memcmp(this, &o, sizeof *this) == 0; }
    };
    struct KeyHash { size_t operator()(const DrawKey& k) const {
        const auto* p{reinterpret_cast<const uint64_t*>(&k)}; uint64_t hh{1469598103934665603ULL};
        for (size_t i = 0; i < sizeof k / 8; i++) { hh ^= p[i]; hh *= 1099511628211ULL; }
        return size_t(hh); } };
    std::unordered_map<DrawKey, uint32_t, KeyHash> seen;   // -> its job (UINT32_MAX until pushed)
    seen.reserve(draws.size());
    std::unordered_map<VkDescriptorSet, std::vector<uint64_t>> pageCache;   // arena page table per bindless set
    // consecutive draws mostly share the pipeline and the bound sets (one shared snapshot): remember the last lookups
    VkPipeline lastPipe{VK_NULL_HANDLE};
    decltype(c.pipes)::iterator pi{c.pipes.end()};
    const VsInfo* lastV{nullptr};
    bool lastPacked{false};   // (the pipeline draws road decals: classic, 3 x 21-bit position across two uint attributes)
    struct Memo { const void* sets{}; const void* bind{}; uint64_t addr{}; VkBuffer buf{}; VkDeviceSize rem{}; uint32_t fail{}; };
    Memo instMemo, passMemo;
    VkDescriptorSet lastArena{VK_NULL_HANDLE}; bool lastPagesOk{false}; uint32_t lastPageSet{0};
    uint64_t lastCam{0}; uint32_t lastCamN{0};
    jobs.reserve(draws.size() / 2); jobCam.reserve(draws.size() / 2);
    if (!dynamicOnly) js.srcs.reserve(draws.size() / 2);
    auto memoResolve = [&](Memo& m, const Draw& dr, const Bind& b, uint32_t* fails, VkBuffer* ob, VkDeviceSize* rem) -> uint64_t {
        if (m.sets != dr.sets.get() || m.bind != &b) {
            m.sets = dr.sets.get(); m.bind = &b; m.fail = 0; m.buf = VK_NULL_HANDLE; m.rem = 0;
            m.addr = resolve(c, dr, b, 0, &m.fail, &m.buf, &m.rem);
        }
        *fails += m.fail;
        if (ob) *ob = m.buf;
        if (rem) *rem = m.rem;
        return m.addr;
    };
    uint32_t materialFixes{0};
    for (const Draw& dr : draws) {
        uint32_t replaceIdx{UINT32_MAX};
        auto keyIt{seen.end()};
        if (dr.pipe != lastPipe) {
            lastPipe = dr.pipe;
            lastV = nullptr; lastPacked = false;
            pi = c.pipes.find(dr.pipe);
            if (pi != c.pipes.end() && pi->second.vs) {
                auto vi{g.vs.find(pi->second.vs)};
                if (vi == g.vs.end()) {
                    char fn[512];
                    std::snprintf(fn, sizeof fn, "%s/%016llx.spv", c.spvDir.c_str(), static_cast<unsigned long long>(pi->second.vs));
                    vi = g.vs.emplace(pi->second.vs, analyse(fn)).first;
                }
                lastV = &vi->second;
                if (lastV->valid && lastV->mode == Classic && lastV->pos2Loc != UINT32_MAX)
                    for (const auto& at : pi->second.attrs) if (at.location == lastV->posLoc && at.format == VK_FORMAT_R32_UINT) lastPacked = true;
            }
        }
        if (dr.camHint && (roadsOnly || !lastV)) continue;   // (a camera hint: a vote below, never a job)
        if (roadsOnly && !lastPacked) continue;
        if (!lastV) { noVs++; if (!dynamicOnly) pipeClass[dr.pipe] = 2; continue; }
        const VsInfo& v{*lastV};
        // (capture classes: 1 recorded every frame, for the dynamic build, and road decals for the road layer)
        if (!dynamicOnly && !dr.camHint) pipeClass.emplace(dr.pipe, uint8_t((v.valid && v.mode == Bindless && !(v.drawIndex && v.meta.ok())) || (lastPacked && g.roadLayer) ? 1 : 2));
        if (!v.valid && !dr.camHint) { undecoded[pi->second.vs]++; continue; }   // (a camera hint votes whenever its pipeline names the pass constants)
        const FsInfo* vfi{nullptr};   // (votes: colour passes only; shadow and depth passes have empty fragment shaders)
        if (pi->second.fs) {
            auto fit{g.fs.find(pi->second.fs)};
            if (fit == g.fs.end()) {
                char fn2[512];
                std::snprintf(fn2, sizeof fn2, "%s/%016llx.spv", c.spvDir.c_str(), static_cast<unsigned long long>(pi->second.fs));
                fit = g.fs.emplace(pi->second.fs, analyseFs(fn2)).first;
            }
            vfi = &fit->second;
        }
        if (!roadsOnly && v.pass.ok() && vfi && !vfi->empty) {   // every colour-pass draw votes for its view: a sun shadow cascade (its eye far
                                                   // out along the light) draws more cars and props than the screen, but no colour
            uint32_t dummy{0};
            VkBuffer cbuf{};
            if (const uint64_t ca{memoResolve(passMemo, dr, v.pass, &dummy, &cbuf, nullptr)}) {
                if (ca != lastCam) { if (lastCam) cams[lastCam] += lastCamN; lastCam = ca; lastCamN = 0; }
                lastCamN += dr.camHint ? dr.hintDraws : 1u;   // (a camera hint: the draws the capture left out under it)
                if (cbuf && !camSrc.count(ca)) { auto bi{c.buffers.find(cbuf)}; if (bi != c.buffers.end()) camSrc[ca] = { cbuf, ca - bi->second.addr }; }
                if (!camSet.count(ca)) { const BoundSet& ps{(*dr.sets)[v.pass.set]}; camSet[ca] = { ps.set, ps.dyn.empty() ? 0u : ps.dyn[0] }; }
                if (auto cli{camLights.find(ca)}; cli == camLights.end() || (!cli->second[0] && !cli->second[2])) {   // the view's clustered light list: sceneSpace t12 (set of the pass constants, binding 59;
                                                                                                                      // again while none found: a camera hint's pipeline may lack it)
                    uint32_t miss{0};
                    VkDeviceSize lrem{0};
                    const uint64_t la{resolve(c, dr, Bind{ v.pass.set, kLightBinding }, 0, &miss, nullptr, &lrem)};
                    VkDeviceSize drem{0};   // the forward light buffer (LightDataBuffer, sceneSpace t4): the sun's colour as the game shades with it
                    const uint64_t da{resolve(c, dr, Bind{ v.pass.set, kLightDataBinding }, 0, &miss, nullptr, &drem)};
                    camLights[ca] = { la, la ? uint64_t(lrem) : 0, da, da ? uint64_t(drem) : 0 };
                    std::array<VkImageView, 9> ck{};   // the cookie textures beside it (sceneSpace t17 -> binding 64); [8] the cloud shadow cookie (t9 -> 56)
                    const BoundSet& bs{(*dr.sets)[v.pass.set]};
                    const std::unordered_map<uint32_t, VkImageView>* imgs{nullptr};
                    if (bs.pushed) imgs = &bs.pushed->imgs;
                    else if (auto si{c.sets.find(bs.set)}; si != c.sets.end()) imgs = &si->second.imgs;
                    if (imgs) for (uint32_t e = 0; e < 8; e++) if (auto it{imgs->find((kCookieBinding << 16) | e)}; it != imgs->end()) ck[e] = it->second;
                    if (imgs) if (auto it{imgs->find(kCloudCookieBinding << 16)}; it != imgs->end()) ck[8] = it->second;
                    camCookies[ca] = ck;
                }
            }
        }
        if (dr.camHint) continue;
        if (dynamicOnly && !(v.mode == Bindless && !(v.drawIndex && v.meta.ok()))) continue;
        if (dr.kind == Draw::Indexed || dr.kind == Draw::Direct) {   // direct draws: dedupe across passes (depth prepass + G-buffer share the instance slot; indirect ones carry per-view culling)
            DrawKey k;
            std::memset(&k, 0, sizeof k);
            std::memcpy(k.push.data(), dr.push.data(), 16);
            k.index = dr.index; k.indexOffset = dr.indexOffset; k.indexCount = dr.indexCount; k.instanceCount = dr.instanceCount;
            k.firstIndex = dr.firstIndex; k.firstInstance = dr.firstInstance; k.vertexOffset = dr.vertexOffset;
            k.vb0 = dr.vb[0]; k.vbOffset0 = dr.vbOffset[0]; k.s3 = (*dr.sets)[3].set; k.dyn3 = (*dr.sets)[3].dyn.empty() ? 0 : (*dr.sets)[3].dyn[0];
            k.kind = uint8_t(v.mode);
            auto [sit, fresh] {seen.try_emplace(k, UINT32_MAX)};
            if (!fresh) {
                // a classic mesh's first copy may be its depth pass (empty fragment shader, no material): the copy
                // with the material (its colour pass) gives the job its material
                if (sit->second == UINT32_MAX || v.mode != Classic || jobs[sit->second].matRef != 0xFFFFFFFFu) continue;
                replaceIdx = sit->second;
            }
            keyIt = sit;
        }
        uint32_t f0{failures};
        Job j{};
        JobSrc src{};
        VkDeviceSize rem{0};
        j.mode = v.mode;
        j.indexed = dr.kind <= Draw::IndexedIndirectCount ? 1 : 0;
        if (j.indexed) {
            const auto bi{c.buffers.find(dr.index)};
            j.indexAddr = bi != c.buffers.end() && bi->second.addr ? bi->second.addr + dr.indexOffset : 0;
            if (j.indexAddr) j.indexCap = uint32_t(std::min<VkDeviceSize>((bi->second.size > dr.indexOffset ? bi->second.size - dr.indexOffset : 0) / (dr.indexType == VK_INDEX_TYPE_UINT32 ? 4 : 2), UINT32_MAX));
            if (!j.indexAddr) failures++;
            j.indexType = dr.indexType == VK_INDEX_TYPE_UINT32 ? 1 : 0;
        }
        if (v.mode == Bindless) {
            const VkDescriptorSet arenaSet{v.arena.set < 8 && !(*dr.sets)[v.arena.set].pushed && (*dr.sets)[v.arena.set].dyn.empty() ? (*dr.sets)[v.arena.set].set : VK_NULL_HANDLE};
            if (!arenaSet || arenaSet != lastArena) {
                std::vector<uint64_t> pt;
                if (auto pc{arenaSet ? pageCache.find(arenaSet) : pageCache.end()}; pc != pageCache.end()) pt = pc->second;
                else {
                    pt.assign(16, 0);
                    for (uint32_t e = 0; e < 16; e++) { uint32_t dummy{0}; pt[e] = resolve(c, dr, v.arena, e, &dummy); }
                    if (arenaSet) pageCache[arenaSet] = pt;
                }
                lastArena = arenaSet;
                lastPagesOk = pt[0] != 0;
                lastPageSet = 0;
                if (lastPagesOk) {   // (page set i = pages[16 i .. 16 i + 15])
                    if (auto it{pageSets.find(pt)}; it != pageSets.end()) lastPageSet = it->second;
                    else {
                        // a table that only adds pages to a known one (the arena grew; older sets lag a frame): same set
                        uint32_t idx{UINT32_MAX};
                        for (uint32_t ps = 0; ps * 16 < pages.size() && idx == UINT32_MAX; ps++) {
                            bool ok{true};
                            for (uint32_t e = 0; e < 16 && ok; e++) ok = pages[ps * 16 + e] == pt[e] || !pages[ps * 16 + e] || !pt[e];
                            if (ok) idx = ps;
                        }
                        if (idx == UINT32_MAX) { idx = uint32_t(pages.size() / 16); pages.insert(pages.end(), pt.begin(), pt.end()); }
                        else for (uint32_t e = 0; e < 16; e++) if (!pages[idx * 16 + e]) pages[idx * 16 + e] = pt[e];
                        pageSets.emplace(pt, idx);
                        lastPageSet = idx;
                    }
                }
            }
            if (!lastPagesOk) failures++;
            j.instAddr = memoResolve(instMemo, dr, v.instances, &failures, &src.inst, &rem);
            j.instCap = uint32_t(std::min<VkDeviceSize>(rem / 144, UINT32_MAX));
            if (failures != f0) continue;
            j.pageSet = lastPageSet;
            j.stride = v.stride;
            j.primOffset = dr.push[2];
            j.drawIndexOffset = dr.push[3];
            j.matRef = dr.push[0];
            j.category = 1;
            if (!bindlessSet && v.arena.set < 8) bindlessSet = (*dr.sets)[v.arena.set].set;
            if (!instAddr) instAddr = j.instAddr;
            if (!dynamicOnly) strides[v.stride]++;
        } else {   // classic / terrain: position from the bound vertex buffer, as the pipeline's vertex input describes it
            const VertexAttr* attr{nullptr};
            for (const auto& at : pi->second.attrs) if (at.location == v.posLoc) attr = &at;
            if (!attr || attr->binding >= 4 || !dr.vb[attr->binding]) { failures++; continue; }
            uint32_t stride{dr.vbStride[attr->binding]};
            if (!stride) for (const auto& vb : pi->second.vbinds) if (vb.binding == attr->binding) stride = vb.stride;
            const auto vbi{c.buffers.find(dr.vb[attr->binding])};
            if (vbi == c.buffers.end() || !vbi->second.addr || !stride) { failures++; continue; }
            j.vtxAddr = vbi->second.addr + dr.vbOffset[attr->binding];
            src.vb = dr.vb; src.index = j.indexed ? dr.index : VK_NULL_HANDLE;
            j.stride = stride;
            j.posOffset = attr->offset;
            if (attr->format == VK_FORMAT_R32G32B32_SFLOAT || attr->format == VK_FORMAT_R32G32B32A32_SFLOAT) j.posFormat = 0;
            else if (attr->format == VK_FORMAT_R16G16B16A16_SFLOAT) j.posFormat = 1;
            else if (attr->format == VK_FORMAT_R32_UINT && v.pos2Loc != UINT32_MAX) {   // 3 x 21-bit position across two uint attributes
                const VertexAttr* a2{nullptr};
                for (const auto& at : pi->second.attrs) if (at.location == v.pos2Loc) a2 = &at;
                if (!a2 || a2->binding >= 4 || !dr.vb[a2->binding] || a2->format != VK_FORMAT_R32_UINT) { failures++; continue; }
                uint32_t s2{dr.vbStride[a2->binding]};
                if (!s2) for (const auto& vb : pi->second.vbinds) if (vb.binding == a2->binding) s2 = vb.stride;
                const auto vb2{c.buffers.find(dr.vb[a2->binding])};
                if (vb2 == c.buffers.end() || !vb2->second.addr || !s2) { failures++; continue; }
                j.vtx2Addr = vb2->second.addr + dr.vbOffset[a2->binding];
                j.stride2 = s2; j.posOffset2 = a2->offset;
                j.posFormat = 2;
                packedN++;
            }
            else { formats[attr->format]++; failures++; continue; }
            // material of classic/terrain draws: in their fragment shader's descriptors
            const FsInfo* fi{nullptr};
            if (pi->second.fs) {
                auto fit{g.fs.find(pi->second.fs)};
                if (fit == g.fs.end()) {
                    char fn2[512];
                    std::snprintf(fn2, sizeof fn2, "%s/%016llx.spv", c.spvDir.c_str(), static_cast<unsigned long long>(pi->second.fs));
                    fit = g.fs.emplace(pi->second.fs, analyseFs(fn2)).first;
                }
                fi = &fit->second;
            }
            if (fi && v.mode == Classic && fi->cspMaterial.ok()) {
                uint32_t dummy{0};
                j.matAddr = resolve(c, dr, fi->cspMaterial, 0, &dummy, &src.mat);
                if (fi->materialTexture.ok()) for (uint32_t e = 0; e < 32; e++) { src.tex[e] = resolveImage(c, dr, fi->materialTexture, e); if (src.tex[e]) src.texSrc[e] = imageSource(c, dr, fi->materialTexture, e, fi->cspMaterial); }
                // UV: TEXCOORD0, or TEXCOORD1 when TEXCOORD0 carries packed position bits
                const uint32_t uvLoc{j.posFormat == 2 ? v.uv1Loc : v.pos2Loc};
                for (const auto& at : pi->second.attrs)
                    if (at.location == uvLoc && at.binding < 4 && dr.vb[at.binding]) {
                        uint32_t us{dr.vbStride[at.binding]};
                        if (!us) for (const auto& vb : pi->second.vbinds) if (vb.binding == at.binding) us = vb.stride;
                        const auto ub{c.buffers.find(dr.vb[at.binding])};
                        if (ub == c.buffers.end() || !ub->second.addr || !us) break;
                        j.uvFormat = at.format == VK_FORMAT_R32G32_SFLOAT ? 1u : at.format == VK_FORMAT_R16G16_SFLOAT ? 2u : at.format == VK_FORMAT_R32_UINT ? 3u
                            : at.format == VK_FORMAT_R32G32B32A32_SFLOAT ? 4u : 0u;   // (4: VertexIaMeshExtra's texCoords, the second set in zw)
                        if (j.uvFormat) { j.uvAddr = ub->second.addr + dr.vbOffset[at.binding]; j.uvStride = us; j.uvOffset = at.offset; }
                    }
                j.matRef = 0xFFFFFFFEu;
            } else if (v.mode == Classic) { j.matRef = 0xFFFFFFFFu; g.noMatFs[pi->second.fs]++; }
            if (v.mode == Classic && v.nrmLoc != UINT32_MAX)   // vertex normals (smooth shading at hits)
                for (const auto& at : pi->second.attrs)
                    if (at.location == v.nrmLoc && at.binding < 4 && dr.vb[at.binding]) {
                        uint32_t ns{dr.vbStride[at.binding]};
                        if (!ns) for (const auto& vb : pi->second.vbinds) if (vb.binding == at.binding) ns = vb.stride;
                        const auto nb{c.buffers.find(dr.vb[at.binding])};
                        if (nb == c.buffers.end() || !nb->second.addr || !ns) break;
                        const VkFormat f{at.format};
                        j.nrmFormat = (f == VK_FORMAT_R32G32B32_SFLOAT || f == VK_FORMAT_R32G32B32A32_SFLOAT) ? 1u : f == VK_FORMAT_R16G16B16A16_SFLOAT ? 2u
                            : f == VK_FORMAT_R8G8B8A8_SNORM ? 3u : f == VK_FORMAT_R8G8B8A8_UNORM ? 4u : f == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ? 5u
                            : f == VK_FORMAT_R16G16B16A16_SNORM ? 6u : f == VK_FORMAT_B8G8R8A8_UNORM ? 7u
                            : f == VK_FORMAT_R32_UINT ? 4u                // decal roads: normalVisibilityPacked (RGBA8, unpackVectorNormFromRGBA8)
                            : f == VK_FORMAT_R32G32B32_UINT ? 8u : 0u;   // packedTangentWNormalTangent: R11G11B10 normal in .y
                        if (j.nrmFormat) { j.nrmAddr = nb->second.addr + dr.vbOffset[at.binding]; j.nrmStride = ns; j.nrmOffset = at.offset; }
                        else g.nrmFormats[f]++;
                    }
            // terrain: its base colour map (else the flat terrain colour) and its layer map (holes: the decode drops their triangles),
            // the layer map recorded under the job's heightmap once that is known (below)
            VkImageView layerV{};
            if (v.mode == Terrain) {
                if (fi && fi->baseTexMap.ok()) { src.baseTex = resolveImage(c, dr, fi->baseTexMap, 0); j.matRef = 0xFFFFFFFDu; }
                else j.matRef = 0xFFFFFFFFu;
                if (fi && fi->layerTex.ok()) layerV = resolveImage(c, dr, fi->layerTex, 0);
            }
            const uint64_t prim{resolve(c, dr, v.cspPrimitive, 0, &failures, &src.prim)};
            j.primAddr = prim ? prim + v.primOff : 0;
            if (v.mode == Classic) {
                const uint64_t obj{resolve(c, dr, v.cspInstance, 0, &failures, &src.obj)};
                j.objAddr = obj ? obj + v.objOff : 0;
                j.category = 3;
            } else {
                // terrain: its instance records (terrainCellIndex at +108) and cell table change from frame to frame; their
                // buffers are kept so the static plan can copy them (planSnapshot)
                j.instAddr = resolve(c, dr, v.instances, 0, &failures, &src.inst, &rem);
                j.instCap = uint32_t(std::min<VkDeviceSize>(rem / 144, UINT32_MAX));
                VkDeviceSize cellRem{0};
                j.cellAddr = resolve(c, dr, v.cellData, 0, &failures, &src.cell, &cellRem);
                j.metaCap = uint32_t(std::min<VkDeviceSize>(cellRem / 32, UINT32_MAX));   // (terrain has no side table: metaCap = its cells)
                const VkImageView hv{resolveImage(c, dr, v.heightMap, 0)};
                if (!hv) failures++;
                else {
                    auto hit{std::find(heightViews.begin(), heightViews.end(), hv)};
                    if (hit == heightViews.end() && heightViews.size() < 8) { heightViews.push_back(hv); layerViews.push_back(VK_NULL_HANDLE); hit = heightViews.end() - 1; }
                    if (hit == heightViews.end()) failures++;
                    else { j.heightIdx = uint32_t(hit - heightViews.begin()); if (layerV) { layerViews[j.heightIdx] = layerV; j.pad5 = 1; } }
                }
                j.category = 4;
            }
            if (failures != f0) continue;
            (v.mode == Classic ? classicN : terrainN)++;
        }
        const bool direct{dr.kind == Draw::Indexed || dr.kind == Draw::Direct};
        if (direct) {
            j.kind = 0; j.indexCount = dr.indexCount; j.instanceCount = dr.instanceCount; j.firstIndex = dr.firstIndex;
            j.vertexOffset = dr.vertexOffset; j.firstInstance = dr.firstInstance;
        } else {
            const auto ai{c.buffers.find(dr.args)};
            if (ai == c.buffers.end() || !ai->second.addr) { failures++; continue; }
            const bool counted{dr.kind == Draw::IndexedIndirectCount || dr.kind == Draw::DirectIndirectCount};
            j.kind = counted ? 2 : 1;
            j.argsAddr = ai->second.addr + dr.argsOffset;
            src.args = dr.args;
            j.maxDraws = dr.drawCount; j.argStride = dr.stride ? dr.stride : (j.indexed ? 20 : 16);
            if (counted) {
                const auto ci{c.buffers.find(dr.count)};
                if (ci == c.buffers.end() || !ci->second.addr) { failures++; continue; }
                j.countAddr = ci->second.addr + dr.countOffset;
                src.count = dr.count;
            }
            maxSub = std::max(maxSub, std::min(j.maxDraws, 8192u));
        }
        if (v.mode == Bindless && v.drawIndex && v.meta.ok()) {
            j.metaAddr = resolve(c, dr, v.meta, 0, &failures, &src.meta, &rem);
            j.metaCap = uint32_t(std::min<VkDeviceSize>(rem / 16, UINT32_MAX));
            j.compactAddr = v.compact.ok() ? resolve(c, dr, v.compact, 0, &failures, &src.compact, &rem) : 0;
            if (j.compactAddr) j.compactCap = uint32_t(std::min<VkDeviceSize>(rem / 4, UINT32_MAX));
            j.category = 2;
            gpuDriven++;
        }
        uint64_t camA{0};
        if (v.pass.ok() && v.w2sOff != UINT32_MAX && v.eyeOff != UINT32_MAX && v.remOff != UINT32_MAX) {
            uint32_t dummy{0};
            if (const uint64_t ca{memoResolve(passMemo, dr, v.pass, &dummy, nullptr, nullptr)}) {
                camA = ca;
                w2sOff = v.w2sOff; eyeOff = v.eyeOff; remOff = v.remOff;
                if (v.shOff != UINT32_MAX) shOff = v.shOff;
                if (v.pssmOff != UINT32_MAX) pssmOff = v.pssmOff;
                if (v.sunDirOff != UINT32_MAX) sunDirOff = v.sunDirOff;
                if (v.sunRadOff != UINT32_MAX) sunRadOff = v.sunRadOff;
                if (v.sunIdOff != UINT32_MAX) sunIdOff = v.sunIdOff;
                if (v.cloudExtOff != UINT32_MAX && v.pssmOff != UINT32_MAX) { cloudExtOff = v.pssmOff + v.cloudExtOff; if (v.cloudBiasOff != UINT32_MAX) cloudBiasOff = v.pssmOff + v.cloudBiasOff; }
                if (v.emisOff[0] != UINT32_MAX) emisOff = v.emisOff;
            }
        }
        // the material's version and layers, from the fragment shader (colour passes; depth-only copies: version 1.5, one layer)
        if (vfi && vfi->v0) j.pad2 |= kJobMatV0;
        else if (vfi && vfi->layers > 1 && (v.mode == Bindless || v.mode == Classic)) j.pad2 |= (std::min(vfi->layers, 4u) - 1) << kJobLayerShift;
        if (replaceIdx != UINT32_MAX) {   // the material of a job seen before without one
            if (j.matRef == 0xFFFFFFFEu) {
                Job& o{jobs[replaceIdx]};
                o.matRef = j.matRef; o.matAddr = j.matAddr; o.texBase = j.texBase;
                o.pad2 = (o.pad2 & ~kJobMatBits) | (j.pad2 & kJobMatBits);
                o.uvAddr = j.uvAddr; o.uvStride = j.uvStride; o.uvOffset = j.uvOffset; o.uvFormat = j.uvFormat;
                if (!dynamicOnly) { js.srcs[replaceIdx].mat = src.mat; js.srcs[replaceIdx].tex = src.tex; js.srcs[replaceIdx].texSrc = src.texSrc; }
                materialFixes++;
            }
            continue;
        }
        if (keyIt != seen.end()) keyIt->second = uint32_t(jobs.size());
        jobs.push_back(j);
        if (!dynamicOnly) js.srcs.push_back(src);   // (snapshot sources: static plans only)
        jobCam.push_back(camA);
        bindless++;
    }
    if (lastCam) cams[lastCam] += lastCamN;
    if (!dynamicOnly && !roadsOnly) g.materialFixes = materialFixes;   // (the last plan's)
    // every terrain job takes its heightmap's layer map (holes), also the shadow passes' copies (depth-only shaders)
    for (Job& j : jobs) if (j.mode == Terrain && j.heightIdx < layerViews.size() && layerViews[j.heightIdx]) j.pad5 = 1;
    // and its base colour map (one per terrain, terrain-space UVs), which only the colour pass binds: the static decode keeps
    // one copy of each cell, whichever view's claims it first, and a shadow cascade's copy shaded in the flat fallback colour
    if (!dynamicOnly && js.srcs.size() == jobs.size()) {
        std::vector<VkImageView> baseOf(heightViews.size(), VK_NULL_HANDLE);
        for (size_t i = 0; i < jobs.size(); i++)
            if (jobs[i].mode == Terrain && jobs[i].matRef == 0xFFFFFFFDu && jobs[i].heightIdx < baseOf.size() && js.srcs[i].baseTex) baseOf[jobs[i].heightIdx] = js.srcs[i].baseTex;
        for (size_t i = 0; i < jobs.size(); i++)
            if (jobs[i].mode == Terrain && jobs[i].matRef != 0xFFFFFFFDu && jobs[i].heightIdx < baseOf.size() && baseOf[jobs[i].heightIdx]) {
                js.srcs[i].baseTex = baseOf[jobs[i].heightIdx]; jobs[i].matRef = 0xFFFFFFFDu;
            }
    }
    if (!dynamicOnly && !roadsOnly) { g.terrainJobs = 0; g.terrainHoleJobs = 0; for (const Job& j : jobs) if (j.mode == Terrain) { g.terrainJobs++; if (j.pad5) g.terrainHoleJobs++; } }
    return js;
}

uint64_t fnvHash(const void* p, size_t n) {   // word-wise (n is a multiple of 8 for every caller), with a final mix
    uint64_t h{1469598103934665603ULL};
    const auto* b{static_cast<const unsigned char*>(p)};
    for (size_t i{0}; i + 8 <= n; i += 8) { uint64_t w; std::memcpy(&w, b + i, 8); h = (h ^ w) * 0x100000001B3ULL; h ^= h >> 29; }
    for (size_t i{n & ~size_t(7)}; i < n; ++i) { h ^= b[i]; h *= 1099511628211ULL; }
    h ^= h >> 32; h *= 0xD6E8FEB86659FD93ULL; h ^= h >> 32;
    return h;
}

// an object's identity across frames: the job without its per-frame instance ring position (CPU draws get a fresh ring
// slot and a fresh firstInstance every frame), plus which occurrence of that mesh range it is in the frame's draw order
uint64_t jobIdentity(const Job& j) {
    Job k{j};
    k.instAddr = 0; k.instCap = 0; k.pad3 = UINT32_MAX; k.firstInstance = 0;
    return fnvHash(&k, sizeof k);
}
// identities of the dynamic candidates of a job set (0 = not a candidate, or a copy of one). A CPU-drawn object is drawn
// once per view (main view, shadow cascades, cube faces), each time from a fresh instance ring slot, so the copies can't
// be matched directly; within one view every draw of a mesh range is a distinct object (four wheels: four draws). So per
// mesh range keep the draws of one view and number them in draw order: the main view whenever it draws the range, else the
// view that drew it most often. (The view that drew it most often everywhere flipped from frame to frame as the game
// redraws its shadow cascades and reflection faces on some frames only: driving in traffic ~100 of ~400 selected parts got
// other ids on 2 frames of 3 and were zeroed or matched to another car's track, a traffic car's body left the scene every
// other frame and its shadow flickered. An on-screen part the main view culls (a wheel past the edge) is the price.)
std::vector<uint64_t> jobIds(const JobSet& js, uint64_t mainCam, uint32_t* copies, std::vector<uint8_t>* fromMain) {
    const std::vector<Job>& jobs{js.jobs};
    std::vector<uint64_t> ids(jobs.size(), 0), base(jobs.size(), 0);
    struct PairHash { size_t operator()(const std::pair<uint64_t, uint64_t>& p) const { return size_t(p.first * 0x9E3779B97F4A7C15ULL ^ p.second); } };
    std::unordered_map<std::pair<uint64_t, uint64_t>, uint32_t, PairHash> perView;
    perView.reserve(jobs.size());
    for (size_t i = 0; i < jobs.size(); i++) {
        if (jobs[i].category != 1 || jobs[i].kind != 0) continue;
        base[i] = jobIdentity(jobs[i]);
        perView[{ base[i], i < js.jobCam.size() ? js.jobCam[i] : 0 }]++;
    }
    struct Best { uint64_t cam; uint32_t n; };
    std::unordered_map<uint64_t, Best> best;
    best.reserve(perView.size());
    for (auto& [k, n] : perView) {
        auto [it, fresh] {best.emplace(k.first, Best{ k.second, n })};
        if (!fresh && it->second.cam != mainCam && (k.second == mainCam || n > it->second.n || (n == it->second.n && k.second < it->second.cam)))
            it->second = { k.second, n };
    }
    std::unordered_map<uint64_t, uint32_t> occ;
    occ.reserve(best.size());
    uint32_t dropped{0};
    if (fromMain) fromMain->assign(jobs.size(), 0);
    for (size_t i = 0; i < jobs.size(); i++) {
        if (!base[i]) continue;
        const uint64_t cam{i < js.jobCam.size() ? js.jobCam[i] : 0};
        if (cam != best[base[i]].cam) { dropped++; continue; }
        const uint32_t o{occ[base[i]]++};
        ids[i] = (base[i] ^ (uint64_t(o) * 0x9E3779B97F4A7C15ULL)) | 1;
        if (fromMain) (*fromMain)[i] = cam == mainCam ? 1 : cam == 0 ? 2 : 3;
    }
    if (copies) *copies = dropped;
    return ids;
}

// the decode's terrain image slots (binding 4): heightmaps 0..7, their layer maps (holes) 8..15
std::vector<VkImageView> terrainViews(const JobSet& js) {
    std::vector<VkImageView> v(16, VK_NULL_HANDLE);
    for (size_t i = 0; i < 8 && i < js.heightViews.size(); i++) v[i] = js.heightViews[i];
    for (size_t i = 0; i < 8 && i < js.layerViews.size(); i++) v[8 + i] = js.layerViews[i];
    return v;
}

}   // namespace z12rays::rtmod
