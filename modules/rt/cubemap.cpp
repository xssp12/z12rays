// Ray-traced reflection capture: the faces of the game's dynamic reflection cubemap, filled at its GGX prefilter.
#include "rt_internal.hpp"
#include <algorithm>
#include <cstdio>

using namespace z12rays::rt;

namespace z12rays::rtmod {

// the game's GGX prefilter of its dynamic reflection capture, at each dispatch: notes the cube it reads; at the frame's first,
// fills the faces the game rendered this frame (their raster draws were skipped) by ray tracing, before the prefilter
// builds the mips from them (the core rebinds the game's pipeline and sets afterwards)
void atCubeDispatch(Host* h, VkCommandBuffer cb, const BoundSet* sets8) {
    Core& c{*h->core};
    DeviceData& d{*h->d};
    VkImage img{};
    VkImageLayout srcLayout{VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};   // (as the prefilter's descriptor declares it)
    if (r.cubeSrc.ok() && r.cubeSrc.set < 8) {
        const BoundSet& bs{sets8[r.cubeSrc.set]};
        const uint32_t key{r.cubeSrc.binding << 16};
        std::lock_guard lk{c.mu};
        VkImageView v{};
        if (bs.pushed) { auto it{bs.pushed->imgs.find(key)}; if (it != bs.pushed->imgs.end()) v = it->second; }
        else if (auto si{c.sets.find(bs.set)}; si != c.sets.end()) { auto it{si->second.imgs.find(key)}; if (it != si->second.imgs.end()) v = it->second; }
        if (auto vi{c.views.find(v)}; v && vi != c.views.end()) img = vi->second.image;
        if (auto li{c.viewLayout.find(v)}; v && li != c.viewLayout.end()) srcLayout = li->second;
    }
    std::lock_guard rl{g_reflectMu};
    r.cubeBinds++;
    if (img) r.cubeSeen = img;
    if (!r.cubeOn || !img || img != r.cubeImage || r.cubeMark == r.frameNo) return;
    r.cubeMark = r.frameNo;
    const uint32_t layers{c.skipLayers.exchange(0)};
    if (!layers) return;
    const VkPipeline pipe{r.cubeFormat == VK_FORMAT_R16G16B16A16_SFLOAT ? r.cubePipeRgba16f : r.cubeFormat == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ? r.cubePipeR11g11b10f : VK_NULL_HANDLE};
    if (!pipe) return;
    // the scene: this frame's if built already, else last frame's (the capture renders first in the frame, before the game
    // has recorded the main view this frame's build needs; last frame's slot is intact for kSlots frames)
    const Slot* sp{r.slots[r.recordSlot].recorded ? &r.slots[r.recordSlot] : r.lastBuiltFrame + 1 == r.frameNo ? &r.slots[r.lastBuiltSlot] : nullptr};
    if (!sp || !sp->set6) { r.cubeNoScene++; return; }
    const Slot& s{*sp};
    struct Face { uint32_t pc[9]; };
    std::vector<Face> faces;
    std::vector<uint32_t> missing;
    for (uint32_t l = 0; l < 8 && l < r.cubeLayers; l++) {
        if (!(layers & (1u << l))) continue;
        std::array<Draw, 6> cand; uint32_t cn{0}; uint64_t noted{0};
        { std::lock_guard ll{c.layerMu}; cand = c.layerDraw[l]; cn = c.layerDrawN[l]; noted = c.layerDrawFrame[l]; }
        if (!cn || noted + 1 < c.frame) { missing.push_back(l); continue; }   // (the eye from another face of this frame, below)
        if (!r.faceImage)   // the copy into the cube (the tracked pass's draw): the image it reads is where the face's scene renders
            for (uint32_t ci = 0; ci < cn; ci++) {
                const Draw& dr{cand[ci]};
                if (!dr.sets) continue;
                uint64_t fs{0};
                { std::lock_guard lk{c.mu}; if (auto pi{c.pipes.find(dr.pipe)}; pi != c.pipes.end()) fs = pi->second.fs; }
                auto fi{r.cubeCopyFs.find(fs)};
                if (fi == r.cubeCopyFs.end()) {
                    char fn[512];
                    std::snprintf(fn, sizeof fn, "%s/%016llx.spv", c.spvDir.c_str(), static_cast<unsigned long long>(fs));
                    fi = r.cubeCopyFs.emplace(fs, fs ? analyseCopyFs(fn) : Bind{}).first;
                }
                if (!fi->second.ok()) continue;
                std::lock_guard lk{c.mu};
                const VkImageView v{resolveImage(c, dr, fi->second, 0)};
                auto vi2{c.views.find(v)};
                if (!v || vi2 == c.views.end()) continue;
                auto ii{c.images.find(vi2->second.image)};
                if (ii == c.images.end() || ii->second.extent.width != r.cubeSize || ii->second.layers != 1) continue;
                r.faceImage = vi2->second.image;
                h->log("reflections: reflection capture: face scenes render into %ux%u format %d (%p): their draws are %s", ii->second.extent.width, ii->second.extent.height,
                    int(ii->second.format), (void*)r.faceImage, g.rtCube == 2 ? "kept (check)" : "skipped");
                break;
            }
        uint64_t pa{0};
        const VsInfo* pv{nullptr};
        for (uint32_t ci = 0; ci < cn && !pa; ci++) {   // the first candidate draw that binds the face's pass constants
            const Draw& dr{cand[ci]};
            if (!dr.sets) continue;
            uint64_t vs{0};
            { std::lock_guard lk{c.mu}; if (auto pi{c.pipes.find(dr.pipe)}; pi != c.pipes.end()) vs = pi->second.vs; }
            auto vi{r.cubeVs.find(vs)};
            if (vi == r.cubeVs.end()) {
                char fn[512];
                std::snprintf(fn, sizeof fn, "%s/%016llx.spv", c.spvDir.c_str(), static_cast<unsigned long long>(vs));
                vi = r.cubeVs.emplace(vs, vs ? analyse(fn) : VsInfo{}).first;
            }
            const VsInfo& v{vi->second};
            if (v.pass.ok() && v.w2sOff != UINT32_MAX && v.eyeOff != UINT32_MAX) { uint32_t fail{0}; std::lock_guard lk{c.mu}; pa = resolve(c, dr, v.pass, 0, &fail); pv = &v; }
        }
        if ((!pa || !pv) && r.cubeDbgN < 3 && cn) {   // (debug: what the face pass's draw reads)
            r.cubeDbgN++;
            const Draw& dr{cand[0]};
            std::string o;
            std::lock_guard lk{c.mu};
            if (auto pi{c.pipes.find(dr.pipe)}; pi != c.pipes.end()) { char b[96]; std::snprintf(b, sizeof b, "vs %016llx fs %016llx;", (unsigned long long)pi->second.vs, (unsigned long long)pi->second.fs); o += b; }
            for (uint32_t si = 0; si < 8 && dr.sets; si++) {
                const BoundSet& bs{(*dr.sets)[si]};
                const std::unordered_map<uint32_t, VkImageView>* imgs{nullptr};
                if (bs.pushed) imgs = &bs.pushed->imgs; else if (auto it{c.sets.find(bs.set)}; it != c.sets.end()) imgs = &it->second.imgs;
                if (!imgs) continue;
                for (auto& [k, v] : *imgs) {
                    auto vi2{c.views.find(v)}; if (vi2 == c.views.end()) continue;
                    auto ii{c.images.find(vi2->second.image)}; if (ii == c.images.end()) continue;
                    if (ii->second.extent.width < 256) continue;
                    char b[200]; std::snprintf(b, sizeof b, " [set %u b%u.%u: %ux%u x%u fmt %d usage 0x%x flags 0x%x img %p]", si, k >> 16, k & 0xFFFF, ii->second.extent.width, ii->second.extent.height,
                        ii->second.layers, int(ii->second.format), unsigned(ii->second.usage), unsigned(ii->second.flags), (void*)vi2->second.image);
                    o += b;
                }
            }
            h->log("reflections: reflection capture: face %u pass draw: %s", l, o.c_str());
        }
        if (!pa || !pv) { missing.push_back(l); continue; }
        Face f{ { uint32_t(pa), uint32_t(pa >> 32), pv->w2sOff, pv->eyeOff, pv->remOff, l, r.cubeSize, g.cubeDiv, g.rtCube == 2 ? 1u : g.rtCube == 3 ? 2u : 0u } };
        faces.push_back(f);
    }
    // faces whose scene left no usable draw (e.g. only sky in view): every face shares one centre, so they take the eye of
    // another face rendered this frame (else they keep what the game's pass drew, the sky)
    const bool anyEye{!faces.empty()};
    const Face first{anyEye ? faces.front() : Face{}};
    for (uint32_t l : missing) {
        Face f{first};
        if (!anyEye) {   // no face of this frame has an eye: the centre the last fill stored (flag 8)
            if (!r.cubeEyeStored) { r.cubeNoDraw++; continue; }
            f = Face{ { 0, 0, 0, 0, 0xFFFFFFFFu, l, r.cubeSize, g.cubeDiv, (g.rtCube == 2 ? 1u : g.rtCube == 3 ? 2u : 0u) | 8u } };
            r.cubeStoredEye++;
        } else r.cubeBorrowed++;
        f.pc[5] = l;
        faces.push_back(f);
    }
    if (anyEye) r.cubeEyeStored = true;
    if (faces.empty()) return;
    VkImageMemoryBarrier2 ib{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
        VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
        srcLayout, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, r.cubeImage,
        { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, r.cubeLayers } };
    VkDependencyInfo di{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &ib };
    const uint32_t cq{r.recordSlot * 2};
    if (r.cubeQp && r.ts && r.qreset && r.timing) { r.qreset(cb, r.cubeQp, cq, 2); r.ts(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.cubeQp, cq); }
    d.CmdPipelineBarrier2KHR(cb, &di);
    d.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    VkDescriptorSet bset{c.watchSet.load(std::memory_order_relaxed)};
    if (!bset) bset = r.bindlessSet;
    const VkDescriptorSet sets[3]{ bset, s.set6, r.cubeSet };
    d.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, r.cubeLayout, 5, 3, sets, 0, nullptr);
    const uint32_t n{(r.cubeSize / g.cubeDiv + 7) / 8};
    for (const Face& f : faces) {
        d.CmdPushConstants(cb, r.cubeLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof f.pc, f.pc);
        d.CmdDispatch(cb, n, n, 1);
    }
    ib.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT; ib.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    ib.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT; ib.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_GENERAL;   // (written by the fill)
    if (r.cubeDumpWant && makeBuf(h, r.cubeDumpBuf, VkDeviceSize(r.cubeSize) * r.cubeSize * 8 * r.cubeLayers, 0, false, true)) {   // (debug: the faces as they are now)
        r.cubeDumpWant = false;
        ib.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT; ib.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT; ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        d.CmdPipelineBarrier2KHR(cb, &di);
        const VkBufferImageCopy bic{ 0, 0, 0, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, r.cubeLayers }, {}, { r.cubeSize, r.cubeSize, 1 } };
        d.CmdCopyImageToBuffer(cb, r.cubeImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r.cubeDumpBuf.b, 1, &bic);
        ib.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT; ib.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        ib.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT; ib.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT;
        ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        r.cubeDumpAt = r.frameNo + 4;
    } else ib.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    ib.newLayout = srcLayout;   // (back to what the prefilter expects)
    d.CmdPipelineBarrier2KHR(cb, &di);
    if (r.cubeQp && r.ts && r.qreset && r.timing) r.ts(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.cubeQp, cq + 1);
    r.cubeFills++; r.cubeFaces += faces.size();
}

// the cube the prefilter reads: a 2D-array storage view of its top mip for the fill kernel (set 7)
void setupCube(Host* h, VkImage img) {
    Core& c{*h->core};
    DeviceData& d{*h->d};
    ImageInfo ii{};
    { std::lock_guard lk{c.mu}; auto it{c.images.find(img)}; if (it == c.images.end()) return; ii = it->second; }
    if (r.cubeView) d.DestroyImageView(d.device, r.cubeView, nullptr);   // (the old one: only after kSlots frames without use, see reflectFrame)
    r.cubeView = VK_NULL_HANDLE;
    r.cubeImage = img; r.faceImage = VK_NULL_HANDLE; r.cubeEyeStored = false; r.cubeFormat = ii.format; r.cubeSize = ii.extent.width; r.cubeLayers = std::min<uint32_t>(ii.layers, 8);
    r.cubeStorage = (ii.usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
    r.cubeImageChanges++;
    h->log("reflections: reflection capture: cube %ux%u x%u, %u mips, format %d, usage 0x%x, flags 0x%x, storage %s", ii.extent.width, ii.extent.height, ii.layers, ii.mips, int(ii.format),
        unsigned(ii.usage), unsigned(ii.flags), r.cubeStorage ? "yes" : "no (the game's raster faces stay)");
    if (!r.cubeStorage || !r.cubeSet) return;
    VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, img, VK_IMAGE_VIEW_TYPE_2D_ARRAY, ii.format, {},
        { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, r.cubeLayers } };
    if (d.CreateImageView(d.device, &vi, nullptr, &r.cubeView) != VK_SUCCESS) { r.cubeView = VK_NULL_HANDLE; r.cubeStorage = false; return; }
    const VkDescriptorImageInfo dii{ VK_NULL_HANDLE, r.cubeView, VK_IMAGE_LAYOUT_GENERAL };
    const VkDescriptorBufferInfo dbi{ r.cubeStats.b, 0, VK_WHOLE_SIZE };
    VkWriteDescriptorSet w[2]{ { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, r.cubeSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dii, nullptr, nullptr },
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, r.cubeSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbi, nullptr } };
    d.UpdateDescriptorSets(d.device, 2, w, 0, nullptr);
}

}   // namespace z12rays::rtmod
