// The game's light culling and GPU instance culling, observed at their dispatches, and Z12RAYS's own culling of the instance
// registry for the static scene.
#include "rt_internal.hpp"
#include <algorithm>
#include <cstring>
#include <memory>

using namespace z12rays::rt;

namespace z12rays::rtmod {

// before each light-culling dispatch (game thread, inside its command buffer): copy the live light count next to Z12RAYS's
// data on the GPU, remember which list it counts
void atCullDispatch(Host* h, VkCommandBuffer cb, const BoundSet* sets8) {
    if (g.rtSkip & 2u) return;   // (rt_skip 2, experiment)
    std::lock_guard rl{g_reflectMu};
    if (!r.init || !r.lightCount.b || !r.copy) return;
    Core& c{*h->core};
    Draw dr;
    auto arr{std::make_shared<std::array<BoundSet, 8>>()};
    for (uint32_t i = 0; i < 8; i++) (*arr)[i] = sets8[i];
    dr.sets = arr;
    uint32_t miss{0};
    VkBuffer cbuf{};
    VkDeviceSize lrem{0}, cbase{0};
    uint64_t ca{0}, la{0};
    {
        std::lock_guard lk{c.mu};
        ca = resolve(c, dr, r.cullCb, 0, &miss, &cbuf);
        la = resolve(c, dr, r.cullLights, 0, &miss, nullptr, &lrem);
        if (cbuf) if (auto bi{c.buffers.find(cbuf)}; bi != c.buffers.end()) cbase = bi->second.addr;
    }
    if (!ca || !cbuf || !cbase || !la) { r.cullFail++; return; }
    if (r.lightAddr && la != r.lightAddr) r.cullMismatch++;
    r.cullLightAddr = la; r.cullLightBytes = lrem; r.cullSeen++; r.cullFrame = r.frameNo;
    // (the constants are host-written; a transfer the game may have recorded into them is covered, nothing else is waited for)
    barrier(h, cb, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const VkBufferCopy cc{ ca - cbase + r.cullCountOff, 0, 4 };
    r.copy(cb, cbuf, r.lightCount.b, 1, &cc);
}

// at each of the game's GPU culling dispatches (game thread, inside its command buffer): the registry's buffers and the views'
// output buffers; in the frames before a static plan, a copy of the view's constants (counts, level-of-detail scale)
static Draw boundDraw(const BoundSet* sets8) {
    Draw dr;
    auto arr{std::make_shared<std::array<BoundSet, 8>>()};
    for (uint32_t i = 0; i < 8; i++) (*arr)[i] = sets8[i];
    dr.sets = arr;
    return dr;
}
static void noteOutput(Core& c, const Draw& dr, Bind b, std::unordered_set<VkBuffer>& bufs, VkDeviceSize& bytes, VkDeviceSize& off) {   // (c.mu held)
    uint32_t miss{0};
    VkBuffer buf{};
    const uint64_t a{resolve(c, dr, b, 0, &miss, &buf)};
    const auto bi{buf ? c.buffers.find(buf) : c.buffers.end()};
    if (!a || bi == c.buffers.end() || !bi->second.addr) return;
    if (!bufs.empty() && a - bi->second.addr != off) r.gc.offsetsDiffer = true;
    off = a - bi->second.addr;
    bufs.insert(buf);
    bytes = std::max(bytes, bi->second.size);
}
void atGpuCullScatter(Host* h, VkCommandBuffer cb, const BoundSet* sets8) {
    std::lock_guard rl{g_reflectMu};
    if (!r.init || !r.copy) return;
    Core& c{*h->core};
    R::GpuCull& gc{r.gc};
    const Draw dr{boundDraw(sets8)};
    uint32_t miss{0};
    VkBuffer vb{};
    VkDeviceSize vrem{0}, vbase{0};
    uint64_t va{0};
    {
        std::lock_guard lk{c.mu};
        auto in = [&](Bind b) { VkDeviceSize rem{0}; const uint64_t a{resolve(c, dr, b, 0, &miss, nullptr, &rem)}; return R::GpuCull::In{ a, rem }; };
        const R::GpuCull::In cd{in(gc.cullData)}, si{in(gc.shapeInfos)}, lg{in(gc.lodGroups)}, gb{in(gc.groupStaticBase)};
        if (!miss && cd.addr && si.addr && lg.addr && gb.addr) { gc.inCullData = cd; gc.inShapeInfos = si; gc.inLodGroups = lg; gc.inGroupBase = gb; }   // (only whole sets)
        noteOutput(c, dr, gc.records, gc.recordBufs, gc.recordBytes, gc.recordOff);
        va = resolve(c, dr, gc.view, 0, &miss, &vb, &vrem);
        if (vb) if (auto bi{c.buffers.find(vb)}; bi != c.buffers.end()) vbase = bi->second.addr;
    }
    gc.scatterSeen++;
    if (miss || !va || !vbase || !r.fullPending || !gc.views.b) return;   // (the views' constants: only for the plan that is coming)
    if (gc.viewFrame != r.frameNo) { gc.viewFrame = r.frameNo; gc.viewCopies = 0; }
    if (gc.viewCopies >= kCullViews) return;
    barrier(h, cb, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const VkBufferCopy cc{ va - vbase, VkDeviceSize(gc.viewCopies) * 512, std::min<VkDeviceSize>(vrem, 512) };
    r.copy(cb, vb, gc.views.b, 1, &cc);
    gc.viewCopies++;
    gc.viewsCopied = std::max(gc.viewsCopied, gc.viewCopies);
}
void atGpuCullFinalize(Host* h, VkCommandBuffer cb, const BoundSet* sets8) {
    (void)cb;
    std::lock_guard rl{g_reflectMu};
    if (!r.init) return;
    Core& c{*h->core};
    R::GpuCull& gc{r.gc};
    const Draw dr{boundDraw(sets8)};
    uint32_t miss{0};
    std::lock_guard lk{c.mu};
    auto in = [&](Bind b) { VkDeviceSize rem{0}; const uint64_t a{resolve(c, dr, b, 0, &miss, nullptr, &rem)}; return R::GpuCull::In{ a, rem }; };
    const R::GpuCull::In bf{in(gc.batchFirstCmd)}, dm{in(gc.drawMeta)}, dc{in(gc.drawCmds)};
    if (!miss && bf.addr && dm.addr && dc.addr) { gc.inBatchFirst = bf; gc.inDrawMeta = dm; gc.inDrawCmds = dc; }   // (only whole sets)
    noteOutput(c, dr, gc.cmds, gc.cmdBufs, gc.cmdBytes, gc.cmdOff);
    noteOutput(c, dr, gc.meta, gc.metaBufs, gc.metaBytes, gc.metaOff);
    noteOutput(c, dr, gc.batchCount, gc.countBufs, gc.countBytes, gc.countOff);
    gc.finalizeSeen++;
}

// the static scene's GPU-driven geometry from Z12RAYS's own culling of the game's registry (instead of the views' outputs,
// which hold only the views that wrote them last): mirrors allocated, arguments written. False: the game's outputs are used
bool prepareStaticCull(Host* h) {
    R::GpuCull& gc{r.gc};
    if (!g.staticCull) return false;
    const bool known{g.cullPipe && gc.viewsCopied && !gc.offsetsDiffer && gc.inCullData.addr && gc.inShapeInfos.addr && gc.inLodGroups.addr
        && gc.inGroupBase.addr && gc.inDrawCmds.addr && gc.inDrawMeta.addr && gc.inBatchFirst.addr && gc.recordBytes && gc.cmdBytes && gc.metaBytes
        && gc.countBytes && gc.offInstances != UINT32_MAX && gc.offGroups != UINT32_MAX && gc.offCmds != UINT32_MAX && gc.offBatches != UINT32_MAX
        && gc.offDistAdjust != UINT32_MAX && gc.offShadowPass != UINT32_MAX && gc.offCamPos != UINT32_MAX && gc.offPixelSize != UINT32_MAX};
    if (!known) {
        h->log("reflections: static scene from the game's culling outputs (Z12RAYS's culling not ready: pipeline %d, view constants %u, offsets %s, registry %d%d%d%d, commands %d%d%d, outputs %d%d%d%d, layout %u %u %u %u %u %u %u %u)",
            g.cullPipe != VK_NULL_HANDLE, gc.viewsCopied, gc.offsetsDiffer ? "differ" : "agree", gc.inCullData.addr != 0, gc.inShapeInfos.addr != 0, gc.inLodGroups.addr != 0,
            gc.inGroupBase.addr != 0, gc.inDrawCmds.addr != 0, gc.inDrawMeta.addr != 0, gc.inBatchFirst.addr != 0, gc.recordBytes != 0, gc.cmdBytes != 0, gc.metaBytes != 0, gc.countBytes != 0,
            gc.offInstances, gc.offGroups, gc.offCmds, gc.offBatches, gc.offDistAdjust, gc.offShadowPass, gc.offCamPos, gc.offPixelSize);
        return false;
    }
    if (!makeBuf(h, gc.outRecords, gc.recordBytes, 0, true) || !makeBuf(h, gc.outCmds, gc.cmdBytes, 0, true) || !makeBuf(h, gc.outMeta, gc.metaBytes, 0, true)
            || !makeBuf(h, gc.outBatchCount, gc.countBytes, 0, true) || !makeBuf(h, gc.groupWrite, std::max<VkDeviceSize>(gc.inGroupBase.bytes, 4), 0, true)) {
        h->log("reflections: static scene from the game's culling outputs (no memory for Z12RAYS's culling mirrors)");
        return false;
    }
    auto cap = [](VkDeviceSize bytes, VkDeviceSize each) { return uint32_t(std::min<VkDeviceSize>(bytes / each, UINT32_MAX)); };
    CullArgs a{};
    a.cullData = gc.inCullData.addr; a.shapeInfos = gc.inShapeInfos.addr; a.lodGroups = gc.inLodGroups.addr; a.groupStaticBase = gc.inGroupBase.addr;
    a.drawCmds = gc.inDrawCmds.addr; a.drawMeta = gc.inDrawMeta.addr; a.batchFirstCmd = gc.inBatchFirst.addr; a.views = bufAddress(h, gc.views);
    a.records = bufAddress(h, gc.outRecords) + gc.recordOff; a.cmds = bufAddress(h, gc.outCmds) + gc.cmdOff; a.meta = bufAddress(h, gc.outMeta) + gc.metaOff;
    a.batchCount = bufAddress(h, gc.outBatchCount) + gc.countOff; a.groupWrite = bufAddress(h, gc.groupWrite);
    a.eyeX = r.eye[0]; a.eyeY = r.eye[1]; a.eyeZ = r.eye[2]; a.radius = sceneRadius();
    a.instanceCap = cap(gc.inCullData.bytes, 32); a.shapeCap = cap(gc.inShapeInfos.bytes, 48);
    a.groupCap = std::min(cap(gc.inLodGroups.bytes, 16), cap(gc.inGroupBase.bytes, 4));
    a.cmdCap = std::min(cap(gc.inDrawCmds.bytes, 40), cap(gc.inDrawMeta.bytes, 16));
    a.batchCap = std::min(cap(gc.inBatchFirst.bytes, 4), cap(gc.countBytes - gc.countOff, 4));
    a.recordCap = cap(gc.recordBytes - gc.recordOff, 4);
    a.outCmdCap = std::min(cap(gc.cmdBytes - gc.cmdOff, 40), cap(gc.metaBytes - gc.metaOff, 16));
    a.viewCount = std::min(gc.viewsCopied, kCullViews);
    a.offInstances = gc.offInstances; a.offGroups = gc.offGroups; a.offCmds = gc.offCmds; a.offBatches = gc.offBatches;
    a.offDistAdjust = gc.offDistAdjust; a.offShadowPass = gc.offShadowPass; a.offCamPos = gc.offCamPos; a.viewEye = r.haveEye ? 0 : 1; a.offPixelSize = gc.offPixelSize;
    std::memcpy(gc.args.p, &a, sizeof a);
    return true;
}

}   // namespace z12rays::rtmod
