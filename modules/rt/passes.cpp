// Callbacks the core calls at the game's passes (sun shadow mask, fog, cluster shade, GTAO, SSSR, forward pipelines), and
// Z12RAYS kernels built on a game pass's pipeline layout.
#include "rt_internal.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>

using namespace z12rays::rt;

namespace z12rays::rtmod {

// at the game's sun shadow mask bind: the frame's scene is built here when this is the frame's first ray-traced pass
void beforeSun(Host* h, VkCommandBuffer cb) {
    std::lock_guard rl{g_reflectMu};
    Slot& s{r.slots[r.recordSlot]};
    r.sunBinds++;
    if (s.recorded) r.sunAfterBuild++;
    else if (s.prepared) { r.sunFirst++; recordFrameBuild(h, cb, s); }
    if (s.recorded && r.qp && r.ts && r.timing) { if (r.tsMark[0] != r.frameNo) { r.tsMark[0] = r.frameNo; r.ts(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.qp, r.recordSlot * kQueries + 8); } }
}
// at the game's fog bind: the frame's scene must be built by now (it is, by the lighting passes; else here)
void beforeFog(Host* h, VkCommandBuffer cb) {
    std::lock_guard rl{g_reflectMu};
    Slot& s{r.slots[r.recordSlot]};
    r.fogBinds++;
    if (!s.recorded && s.prepared) recordFrameBuild(h, cb, s);
}
// the image behind a binding of a dispatch's bound sets (caller holds c.mu)
static VkImage boundImage(Core& c, const BoundSet* sets8, const Bind& b) {
    if (!b.ok() || b.set >= 8) return VK_NULL_HANDLE;
    const BoundSet& bs{sets8[b.set]};
    const std::unordered_map<uint32_t, VkImageView>* imgs{nullptr};
    if (bs.pushed) imgs = &bs.pushed->imgs;
    else if (auto si{c.sets.find(bs.set)}; si != c.sets.end()) imgs = &si->second.imgs;
    if (!imgs) return VK_NULL_HANDLE;
    auto it{imgs->find(b.binding << 16)};
    if (it == imgs->end()) return VK_NULL_HANDLE;
    auto vi{c.views.find(it->second)};
    return vi != c.views.end() ? vi->second.image : VK_NULL_HANDLE;
}
// at each dispatch of the game's sun shadow mask pass (replaced or not): the shadow map images it would read
void atSunDispatch(Host* h, VkCommandBuffer cb, const BoundSet* sets8) {
    (void)cb;
    Core& c{*h->core};
    std::lock_guard rl{g_reflectMu};
    if (!r.init) return;
    std::lock_guard lk{c.mu};
    r.shadowImg[0] = boundImage(c, sets8, r.sunMapBind);
    r.shadowImg[1] = boundImage(c, sets8, r.sunVehBind);
}
void afterSun(Host* h, VkCommandBuffer cb) {
    (void)h;
    std::lock_guard rl{g_reflectMu};
    if (r.slots[r.recordSlot].recorded && r.qp && r.ts && r.timing) { if (r.tsMark[1] != r.frameNo) { r.tsMark[1] = r.frameNo; r.ts(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.qp, r.recordSlot * kQueries + 9); } }
}

// before each cluster_shade dispatch (probe: its place in the frame relative to the scene build at the GTAO bind)
void atShadeDispatch(Host* h, VkCommandBuffer cb, const BoundSet* sets8) {
    std::lock_guard rl{g_reflectMu};
    if (!r.init) return;
    if (r.spotAtlasBind.ok()) { std::lock_guard lk{h->core->mu}; r.spotAtlasImg = boundImage(*h->core, sets8, r.spotAtlasBind); }   // (the local lights' shadow atlas: kept)
    // the lights' cookie textures as the game binds them for this frame's lighting: the hits' local lights index the same
    // slots with ClusterLight.cookieIndex. The forward pass's copy, taken at the periodic scene scan, went stale when the game
    // reassigned its slots (a brake lamp lit through a headlight's beam pattern: red x a green-heavy texel = a green glow)
    if (r.shadeCookieBind[0].ok() && r.shadeCookieBind[0].set < 8) {
        std::array<VkImageView, 8> lc{};
        bool all{true};
        {   std::lock_guard lk{h->core->mu};
            Core& c{*h->core};
            for (uint32_t i = 0; i < 8; i++) {
                const Bind& b{r.shadeCookieBind[i]};
                if (!b.ok() || b.set >= 8) { all = false; break; }
                const BoundSet& bs{sets8[b.set]};
                const std::unordered_map<uint32_t, VkImageView>* imgs{nullptr};
                if (bs.pushed) imgs = &bs.pushed->imgs;
                else if (auto si{c.sets.find(bs.set)}; si != c.sets.end()) imgs = &si->second.imgs;
                auto it{imgs ? imgs->find(b.binding << 16) : decltype(imgs->end()){}};
                if (!imgs || it == imgs->end() || !c.views.count(it->second)) { all = false; break; }
                lc[i] = it->second;
            }
        }
        if (all) {
            r.cookieFromShade++;
            if (lc != r.cookieViews) { r.cookieViews = lc; r.texVersion++; r.cookieChanges++; }
        }
    }
    const Slot& s{r.slots[r.recordSlot]};
    if (s.recorded) r.shadeAfterBuild++; else r.shadeBeforeBuild++;
    if (cb == r.lastAoCb) r.shadeSameCbAsAo++;
    r.lastShadeCb = cb;
    const bool afterUp{r.aoUpSeq > r.shadeSeq};   // (an AO upsample since the last shade dispatch)
    if (afterUp) r.shadeAfterUp++; else r.shadeBeforeUp++;
    if (cb == r.aoUpCb) r.shadeSameCbAsUp++;
    r.shadeSeq = ++r.evSeq;
    // own lighting: which of this slot's final AO slots the upsample just wrote (recorded before submission: the slot's
    // constants are host memory the GPU reads when it runs this command buffer); none: the kernel adds no sky change
    uint32_t idx{UINT32_MAX};
    if (afterUp && cb == r.aoUpCb && r.aoCur && r.aoFinalFrame == r.frameNo)
        for (uint32_t i = 0; i < 2; i++) if (s.aoBound[i] == r.aoCur) idx = i;
    if (s.frame.p) std::memcpy(static_cast<uint8_t*>(s.frame.p) + 428, &idx, 4);
}

// at each dispatch of the game's GTAO upsample: its output view (the final AO), and its place before cluster_shade
void atAoUpDispatch(Host* h, VkCommandBuffer cb, const BoundSet* sets8) {
    Core& c{*h->core};
    std::lock_guard rl{g_reflectMu};
    if (!r.init) return;
    r.aoUpN++;
    r.aoUpSeq = ++r.evSeq;
    r.aoUpCb = cb;
    if (!r.aoUpOut.ok() || r.aoUpOut.set >= 8) return;
    std::lock_guard lk{c.mu};
    const BoundSet& bs{sets8[r.aoUpOut.set]};
    const std::unordered_map<uint32_t, VkImageView>* imgs{nullptr};
    if (bs.pushed) imgs = &bs.pushed->imgs;
    else if (auto si{c.sets.find(bs.set)}; si != c.sets.end()) imgs = &si->second.imgs;
    if (!imgs) return;
    auto it{imgs->find(r.aoUpOut.binding << 16)};
    if (it == imgs->end() || !c.views.count(it->second)) return;
    const VkImageView v{it->second};
    if (v != r.aoViews[0] && v != r.aoViews[1]) { r.aoViews[r.aoViewNext] = v; r.aoViewNext ^= 1u; r.aoFinalChanges++; r.texVersion++; }
    r.aoCur = v;
    r.aoFinalFrame = r.frameNo;
    if (r.aoUpVel.ok() && r.aoUpVel.set < 8) {   // the velocity input (same pass): for the bounce light's history
        const BoundSet& vs{sets8[r.aoUpVel.set]};
        const std::unordered_map<uint32_t, VkImageView>* vimgs{nullptr};
        if (vs.pushed) vimgs = &vs.pushed->imgs;
        else if (auto si{c.sets.find(vs.set)}; si != c.sets.end()) vimgs = &si->second.imgs;
        if (vimgs) {
            auto vit{vimgs->find(r.aoUpVel.binding << 16)};
            if (vit != vimgs->end() && c.views.count(vit->second)) {
                if (vit->second != r.velView) {
                    r.velView = vit->second; r.velChanges++; r.texVersion++;
                    auto ext = [&](VkImageView view, uint32_t& w, uint32_t& hh, uint32_t* mip, int* fmt) {
                        auto vi{c.views.find(view)}; if (vi == c.views.end()) return;
                        auto ii{c.images.find(vi->second.image)}; if (ii == c.images.end()) return;
                        w = std::max(ii->second.extent.width >> vi->second.baseMip, 1u); hh = std::max(ii->second.extent.height >> vi->second.baseMip, 1u);
                        if (mip) *mip = vi->second.baseMip;
                        if (fmt) *fmt = int(vi->second.format);
                    };
                    ext(r.velView, r.velW, r.velH, &r.velMip, &r.velFmt);
                    ext(v, r.aoW, r.aoH, nullptr, nullptr);
                }
                r.velFrame = r.frameNo;
            }
        }
    }
}

// at the game's cluster_shade bind: this frame's bounce light (written by the AO kernel earlier in this command buffer) visible
void beforeShade(Host* h, VkCommandBuffer cb) {
    { std::lock_guard rl{g_reflectMu}; r.shadeBinds++; }
    barrier(h, cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
    std::lock_guard rl{g_reflectMu};
    if (r.slots[r.recordSlot].recorded && r.qp && r.ts && r.timing) { if (r.tsMark[2] != r.frameNo) { r.tsMark[2] = r.frameNo; r.ts(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.qp, r.recordSlot * kQueries + 10); } }
}
void afterShade(Host* h, VkCommandBuffer cb) {
    (void)h;
    std::lock_guard rl{g_reflectMu};
    if (r.slots[r.recordSlot].recorded && r.qp && r.ts && r.timing) { if (r.tsMark[3] != r.frameNo) { r.tsMark[3] = r.frameNo; r.ts(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.qp, r.recordSlot * kQueries + 11); } }
}

// whenever the game binds its GTAO main pass (game thread, inside its command buffer)
void beforeAo(Host* h, VkCommandBuffer cb) {
    std::lock_guard rl{g_reflectMu};
    Slot& s{r.slots[r.recordSlot]};
    r.aoBinds++;
    if (s.recorded) r.aoSecond++; else r.aoFirst++;
    r.lastAoCb = cb; r.lastAoFrame = r.frameNo;
    if (!s.prepared) return;
    if (!s.recorded) recordFrameBuild(h, cb, s);   // (the scene for the AO and, later in this command buffer, the reflections)
    if (r.qp && r.ts && r.timing) r.ts(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.qp, r.recordSlot * kQueries + 6);
}
void afterAo(Host* h, VkCommandBuffer cb) {
    std::lock_guard rl{g_reflectMu};
    if (r.qp && r.ts && r.timing) r.ts(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.qp, r.recordSlot * kQueries + 7);
    if (r.ready && h->d->CmdPipelineBarrier2KHR) {   // the AO kernel's view choice (z12raysViewPass, in the samples buffer) visible to the later passes
        VkMemoryBarrier2 mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT };
        VkDependencyInfo di{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &mb, 0, nullptr, 0, nullptr };
        h->d->CmdPipelineBarrier2KHR(cb, &di);
    }
}

// right after the replaced dispatch: the kernel's end
void afterSssr(Host* h, VkCommandBuffer cb) {
    (void)h;
    std::lock_guard rl{g_reflectMu};
    if (r.qp && r.ts && r.timing) r.ts(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.qp, r.recordSlot * kQueries + 5);
}

// inside the game's command buffer, right before its SSSR intersection dispatch
void beforeSssr(Host* h, VkCommandBuffer cb) {
    std::lock_guard rl{g_reflectMu};
    roadCopies(h, cb);   // (the road layer's new pieces' inputs: before a plan's copies, which may carry them)
    // the frame's culling output and transforms are final here. Only for a fresh plan: one that waited (the SSR pass was not
    // running: switched off, or rebuilt by a settings change) holds addresses of game buffers the change may have freed; its
    // culling and decode read them by device address (a GPU fault 5 s after the SSR pass came back, three times)
    if (r.snapState == 1 && r.copy && r.snapBuf.b && r.frameNo - r.snapStateFrame <= kPlanFresh) {
        barrier(h, cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        std::map<VkBuffer, std::vector<VkBufferCopy>> bySrc;
        {   // only from buffers that still exist, inside their size (a source may have gone since the plan)
            std::lock_guard lk{h->core->mu};
            for (const auto& rg : r.snapRegions) {
                auto bi{h->core->buffers.find(rg.src)};
                if (bi == h->core->buffers.end() || rg.srcOff + rg.size > bi->second.size || rg.dstOff + rg.size > r.snapBuf.size) { r.snapDropped++; continue; }
                bySrc[rg.src].push_back({ rg.srcOff, rg.dstOff, rg.size });
            }
        }
        for (auto& [src, cps] : bySrc) r.copy(cb, src, r.snapBuf.b, uint32_t(cps.size()), cps.data());
        if (!r.snapCarryCopies.empty()) {   // the carried road surfaces' inputs, from the live scene's snapshot (alive until this plan's scene replaces it)
            if (r.snapCarrySrc && r.stat.snap.b == r.snapCarrySrc) r.copy(cb, r.snapCarrySrc, r.snapBuf.b, uint32_t(r.snapCarryCopies.size()), r.snapCarryCopies.data());
            else { r.snapDropped += uint32_t(r.snapCarryCopies.size()); h->log("reflections: carried road surfaces not copied: the live scene changed since the plan"); }
        }
        for (auto& [src, cps] : r.snapRoadCopies) {   // the road layer's pieces' inputs, from its pool buffers (alive until this plan's scene swaps in)
            bool own{false};
            for (const RoadPool& q : r.roadPools) own |= q.buf.b == src;
            if (own) r.copy(cb, src, r.snapBuf.b, uint32_t(cps.size()), cps.data());
            else { r.snapDropped += uint32_t(cps.size()); h->log("reflections: road layer pieces not copied: their pool buffer is gone"); }
        }
        barrier(h, cb, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        r.fill(cb, r.snapFlag.b, 0, 4, ++r.snapTag);
        r.snapState = 2;
        r.snapStateFrame = r.frameNo;
    }
    Slot& s{r.slots[r.recordSlot]};
    if (!s.prepared) return;
    if (!s.recorded) recordFrameBuild(h, cb, s);
    r.lastSssrCb = cb;
    if (r.qp && r.ts && r.timing) r.ts(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.qp, r.recordSlot * kQueries + 4);
}

// a pipeline from one of Z12RAYS's kernels on a game compute pipeline's layout, sets 0-4 as the game's (padded with empty ones),
// 5 the bindless set, 6 Z12RAYS's: for a kernel that replaces that game pass with the same bindings (null handles on failure)
std::pair<VkPipelineLayout, VkPipeline> pipeOnGameLayout(Host* h, VkPipeline gamePipe, const char* file, const char* entry) {
    Core& c{*h->core};
    DeviceData& d{*h->d};
    PipeLayoutInfo li;
    {
        std::lock_guard lk{c.mu};
        if (auto pi{c.pipes.find(gamePipe)}; pi != c.pipes.end())
            if (auto it{c.pipeLayouts.find(pi->second.layout)}; it != c.pipeLayouts.end()) li = it->second;
    }
    if (li.sets.empty() || li.sets.size() > 5) return {};
    std::vector<VkDescriptorSetLayout> sets{li.sets};
    while (sets.size() < 5) sets.push_back(r.emptyLayout);
    sets.push_back(r.bindlessLayout);
    sets.push_back(r.set6Layout);
    VkPipelineLayout lay{};
    const VkPipelineLayoutCreateInfo lci{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, uint32_t(sets.size()), sets.data(), uint32_t(li.push.size()), li.push.data() };
    if (d.CreatePipelineLayout(d.device, &lci, nullptr, &lay) != VK_SUCCESS) return {};
    const std::vector<uint32_t> spv{spvWords(h->libDir + file)};
    VkShaderModule sm{};
    const VkShaderModuleCreateInfo mci{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, spv.size() * 4, spv.data() };
    VkPipeline pipe{};
    if (!spv.empty() && d.CreateShaderModule(d.device, &mci, nullptr, &sm) == VK_SUCCESS) {
        const VkComputePipelineCreateInfo pci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
            { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, entry }, lay };
        if (createComputePipe(h, pci, &pipe) != VK_SUCCESS) pipe = VK_NULL_HANDLE;
        d.DestroyShaderModule(d.device, sm, nullptr);
    }
    if (!pipe) h->log("reflections: %s: no pipeline", file);
    return { lay, pipe };
}

// at each dispatch of the game's SSSR intersection (replaced): the views it reads its scene history from (last frame's HDR
// scene and depth), for the bounce light's lit-pixel lookups early in the next frame
void atSssrDispatch(Host* h, VkCommandBuffer cb, const BoundSet* sets8) {
    (void)cb;
    Core& c{*h->core};
    std::lock_guard rl{g_reflectMu};
    if (!r.init || r.gamePipes.empty()) return;
    std::lock_guard lk{c.mu};
    if ((!r.litBind.ok() || !r.litDepthBind.ok()) && r.frameNo != r.litTryFrame) {   // (any SSSR variant; again next frame until found)
        r.litTryFrame = r.frameNo;
        for (VkPipeline gp : r.gamePipes) {
            auto pi{c.pipes.find(gp)};
            if (pi == c.pipes.end() || !pi->second.cs) continue;
            char fn[512];
            std::snprintf(fn, sizeof fn, "%s/%016llx.spv", c.spvDir.c_str(), static_cast<unsigned long long>(pi->second.cs));
            const Bind lb{spvBinding(fn, "g_lit_scene")}, db{spvBinding(fn, "g_scene_history_depth")};
            if (lb.ok() && db.ok()) { r.litBind = lb; r.litDepthBind = db; break; }
        }
    }
    auto viewAt = [&](const Bind& b) -> VkImageView {
        if (!b.ok() || b.set >= 8) return VK_NULL_HANDLE;
        const BoundSet& bs{sets8[b.set]};
        const std::unordered_map<uint32_t, VkImageView>* imgs{nullptr};
        if (bs.pushed) imgs = &bs.pushed->imgs;
        else if (auto si{c.sets.find(bs.set)}; si != c.sets.end()) imgs = &si->second.imgs;
        if (!imgs) return VK_NULL_HANDLE;
        auto it{imgs->find(b.binding << 16)};
        return it != imgs->end() && c.views.count(it->second) ? it->second : VK_NULL_HANDLE;
    };
    const VkImageView lv{viewAt(r.litBind)}, dv{viewAt(r.litDepthBind)};
    if (!lv || !dv) return;
    if (lv != r.litView || dv != r.litDepthView) { r.litView = lv; r.litDepthView = dv; r.litChanges++; r.texVersion++; }
    r.litFrame = r.frameNo;
}

// at each bind of a game forward pipeline that has a replacement (game recording threads): the set 6 to bind with it. This
// frame's slot once its scene build is recorded (the forward passes come after the lighting passes that build it, in the same
// or a later command buffer); before that (the planar water reflection renders first), last frame's built slot, which stays
// intact for kSlots frames; else none (the game's pipeline)
VkDescriptorSet fwdSet6(Host* h, VkCommandBuffer cb, uint32_t kind) {
    (void)h; (void)cb;
    std::lock_guard rl{g_reflectMu};
    if (!r.init || r.stopping || !r.fwdOn) return VK_NULL_HANDLE;
    kind &= 3u;
    const Slot& s{r.slots[r.recordSlot]};
    if (s.recorded) { r.fwdAfter[kind]++; return s.set6; }
    if (r.lastBuiltFrame != UINT32_MAX && r.frameNo - r.lastBuiltFrame <= 2 && r.lastBuiltSlot != r.recordSlot) { r.fwdBefore[kind]++; return r.slots[r.lastBuiltSlot].set6; }
    r.fwdNone[kind]++;
    r.keptFrame = r.frameNo;
    return VK_NULL_HANDLE;
}

}   // namespace z12rays::rtmod
