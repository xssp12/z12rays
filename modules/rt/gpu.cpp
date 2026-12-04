// GPU helpers: memory types, buffers, the decode and trace pipelines, acceleration structures, the decode descriptor set,
// barriers and device addresses.
#include "rt_internal.hpp"
#include "z12rays_rt_shaders.hpp"
#include <algorithm>

using namespace z12rays::rt;

namespace z12rays::rtmod {

uint32_t memType(Host* h, uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid) {
    VkPhysicalDeviceMemoryProperties mp{};
    h->d->instance->GetPhysicalDeviceMemoryProperties(h->d->physdev, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want && (mp.memoryTypes[i].propertyFlags & avoid) == 0) return i;
    return UINT32_MAX;
}

// deviceOnly: GPU memory; readback: host-cached system memory (the CPU reads it: never read device-local BAR memory)
bool makeBuf(Host* h, Buf& b, VkDeviceSize size, VkBufferUsageFlags extra, bool deviceOnly, bool readback) {
    DeviceData& d{*h->d};
    if (b.size >= size) return true;
    if (b.b) { d.DestroyBuffer(d.device, b.b, nullptr); d.FreeMemory(d.device, b.m, nullptr); b = {}; }
    extra |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;   // (every module buffer: kernels and decodes take addresses of most of them)
    VkBufferCreateInfo bi{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, size,
        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | extra };
    if (d.CreateBuffer(d.device, &bi, nullptr, &b.b) != VK_SUCCESS) return false;
    VkMemoryRequirements mr{};
    d.GetBufferMemoryRequirements(d.device, b.b, &mr);
    uint32_t t{deviceOnly ? memType(h, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
        : readback ? memType(h, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT)
        : memType(h, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    if (t == UINT32_MAX) t = memType(h, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    const VkMemoryAllocateFlagsInfo fi{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, nullptr, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkMemoryAllocateInfo ai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, (extra & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) ? &fi : nullptr, mr.size, t };
    VkResult ar{d.AllocateMemory(d.device, &ai, nullptr, &b.m)};
    if (ar != VK_SUCCESS && !deviceOnly && !readback) {   // (the host-visible video memory is full, e.g. 256 MB without resizable BAR: system memory)
        const uint32_t t2{memType(h, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
        if (t2 != UINT32_MAX && t2 != t) { ai.memoryTypeIndex = t2; ar = d.AllocateMemory(d.device, &ai, nullptr, &b.m); }
    }
    if (ar != VK_SUCCESS) { d.DestroyBuffer(d.device, b.b, nullptr); b = {}; return false; }
    if (d.BindBufferMemory(d.device, b.b, b.m, 0) != VK_SUCCESS
        || (!deviceOnly && (d.MapMemory(d.device, b.m, 0, VK_WHOLE_SIZE, 0, &b.p) != VK_SUCCESS || !b.p))) {   // (callers write through b.p)
        d.DestroyBuffer(d.device, b.b, nullptr); d.FreeMemory(d.device, b.m, nullptr); b = {}; return false;
    }
    b.size = size;
    return true;
}

bool initGpu(Host* h) {
    DeviceData& d{*h->d};
    VkCommandPoolCreateInfo pci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, d.computeFamily };
    if (d.CreateCommandPool(d.device, &pci, nullptr, &g.pool) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo cai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, g.pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    d.AllocateCommandBuffers(d.device, &cai, &g.cb);
    h->d->setLoaderData(d.device, g.cb);
    VkFenceCreateInfo fci{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    d.CreateFence(d.device, &fci, nullptr, &g.fence);
    VkDescriptorSetLayoutBinding b[8]{};
    for (uint32_t i = 0; i < 4; i++) b[i] = { i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    b[4] = { 4, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };   // heightmaps 0..7, their layer maps 8..15
    b[5] = { 5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    b[6] = { 6, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    b[7] = { 7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };   // static decode: (sub-mesh, instance) dedupe table
    VkDescriptorSetLayoutCreateInfo dli{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 8, b };
    d.CreateDescriptorSetLayout(d.device, &dli, nullptr, &g.dsl);
    VkPushConstantRange pr{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 64 };
    VkPipelineLayoutCreateInfo pli{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &g.dsl, 1, &pr };
    d.CreatePipelineLayout(d.device, &pli, nullptr, &g.pl);
    VkShaderModuleCreateInfo mi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(spv::rt_decode), spv::rt_decode };
    VkShaderModule sm{};
    if (d.CreateShaderModule(d.device, &mi, nullptr, &sm) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo ci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main" }, g.pl };
    const VkResult r{d.CreateComputePipelines(d.device, VK_NULL_HANDLE, 1, &ci, nullptr, &g.pipe)};
    d.DestroyShaderModule(d.device, sm, nullptr);
    if (r != VK_SUCCESS) return false;
    VkDescriptorPoolSize ps[2]{ { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 7 }, { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16 } };
    VkDescriptorPoolCreateInfo dpi{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 2, ps };
    d.CreateDescriptorPool(d.device, &dpi, nullptr, &g.dp);
    VkDescriptorSetAllocateInfo dai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, g.dp, 1, &g.dsl };
    d.AllocateDescriptorSets(d.device, &dai, &g.ds);
    // trace pipeline (ray queries)
    {
        auto P = [&](const char* n) { return d.gdpa(d.device, n); };
        g.asSizes = reinterpret_cast<PFN_vkGetAccelerationStructureBuildSizesKHR>(P("vkGetAccelerationStructureBuildSizesKHR"));
        g.asCreate = reinterpret_cast<PFN_vkCreateAccelerationStructureKHR>(P("vkCreateAccelerationStructureKHR"));
        g.asDestroy = reinterpret_cast<PFN_vkDestroyAccelerationStructureKHR>(P("vkDestroyAccelerationStructureKHR"));
        g.asBuild = reinterpret_cast<PFN_vkCmdBuildAccelerationStructuresKHR>(P("vkCmdBuildAccelerationStructuresKHR"));
        g.asAddr = reinterpret_cast<PFN_vkGetAccelerationStructureDeviceAddressKHR>(P("vkGetAccelerationStructureDeviceAddressKHR"));
        g.bufAddr = reinterpret_cast<PFN_vkGetBufferDeviceAddress>(P("vkGetBufferDeviceAddress"));
        VkDescriptorSetLayoutBinding tb[3]{ { 0, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
            { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr }, { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr } };
        VkDescriptorSetLayoutCreateInfo tli{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 3, tb };
        d.CreateDescriptorSetLayout(d.device, &tli, nullptr, &g.tdsl);
        VkPushConstantRange tpr{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 32 };
        VkPipelineLayoutCreateInfo tpli{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &g.tdsl, 1, &tpr };
        d.CreatePipelineLayout(d.device, &tpli, nullptr, &g.tpl);
        VkShaderModuleCreateInfo tmi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(spv::rt_trace), spv::rt_trace };
        VkShaderModule tsm{};
        if (g.asSizes && d.CreateShaderModule(d.device, &tmi, nullptr, &tsm) == VK_SUCCESS) {
            VkComputePipelineCreateInfo tci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, tsm, "main" }, g.tpl };
            if (d.CreateComputePipelines(d.device, VK_NULL_HANDLE, 1, &tci, nullptr, &g.tpipe) != VK_SUCCESS) g.tpipe = VK_NULL_HANDLE;
            d.DestroyShaderModule(d.device, tsm, nullptr);
        }
        VkDescriptorPoolSize tps[2]{ { VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1 }, { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 } };
        VkDescriptorPoolCreateInfo tdpi{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 2, tps };
        d.CreateDescriptorPool(d.device, &tdpi, nullptr, &g.tdp);
        VkDescriptorSetAllocateInfo tdai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, g.tdp, 1, &g.tdsl };
        d.AllocateDescriptorSets(d.device, &tdai, &g.tds);
        h->log("ray queries %s", g.tpipe ? "ready" : "unavailable (trace pipeline failed)");
    }
    {   // static-scene culling: push constants only (the address of its arguments, the pass)
        const VkPushConstantRange cpr{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 16 };
        const VkPipelineLayoutCreateInfo cpli{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 0, nullptr, 1, &cpr };
        const VkShaderModuleCreateInfo cmi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(spv::rt_cull), spv::rt_cull };
        VkShaderModule csm{};
        if (d.CreatePipelineLayout(d.device, &cpli, nullptr, &g.cullPl) == VK_SUCCESS && d.CreateShaderModule(d.device, &cmi, nullptr, &csm) == VK_SUCCESS) {
            const VkComputePipelineCreateInfo cci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, csm, "main" }, g.cullPl };
            if (d.CreateComputePipelines(d.device, VK_NULL_HANDLE, 1, &cci, nullptr, &g.cullPipe) != VK_SUCCESS) g.cullPipe = VK_NULL_HANDLE;
            d.DestroyShaderModule(d.device, csm, nullptr);
        }
    }
    {   // static-scene sort by place: push constants only (buffer addresses, counts)
        const VkPushConstantRange spr{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 80 };
        const VkPipelineLayoutCreateInfo spli{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 0, nullptr, 1, &spr };
        const VkShaderModuleCreateInfo smi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(spv::rt_sort), spv::rt_sort };
        VkShaderModule ssm{};
        if (d.CreatePipelineLayout(d.device, &spli, nullptr, &g.sortPl) == VK_SUCCESS && d.CreateShaderModule(d.device, &smi, nullptr, &ssm) == VK_SUCCESS) {
            const VkComputePipelineCreateInfo sci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, ssm, "main" }, g.sortPl };
            if (d.CreateComputePipelines(d.device, VK_NULL_HANDLE, 1, &sci, nullptr, &g.sortPipe) != VK_SUCCESS) g.sortPipe = VK_NULL_HANDLE;
            d.DestroyShaderModule(d.device, ssm, nullptr);
        }
    }
    return makeBuf(h, g.bbox, 64, 0, false, true);
}

void freeBuf(Host* h, Buf& b) {
    DeviceData& d{*h->d};
    if (b.b) { d.DestroyBuffer(d.device, b.b, nullptr); d.FreeMemory(d.device, b.m, nullptr); }
    b = {};
}

void freeGpu(Host* h) {
    DeviceData& d{*h->d};
    if (g.tpipe) d.DestroyPipeline(d.device, g.tpipe, nullptr);
    if (g.sortPipe) d.DestroyPipeline(d.device, g.sortPipe, nullptr);
    if (g.sortPl) d.DestroyPipelineLayout(d.device, g.sortPl, nullptr);
    if (g.cullPipe) d.DestroyPipeline(d.device, g.cullPipe, nullptr);
    if (g.cullPl) d.DestroyPipelineLayout(d.device, g.cullPl, nullptr);
    if (g.tpl) d.DestroyPipelineLayout(d.device, g.tpl, nullptr);
    if (g.tdp) d.DestroyDescriptorPool(d.device, g.tdp, nullptr);
    if (g.tdsl) d.DestroyDescriptorSetLayout(d.device, g.tdsl, nullptr);
    for (Buf* b : { &g.jobs, &g.pages, &g.bbox, &g.image }) if (b->b) { d.DestroyBuffer(d.device, b->b, nullptr); d.FreeMemory(d.device, b->m, nullptr); *b = {}; }
    if (g.pipe) d.DestroyPipeline(d.device, g.pipe, nullptr);
    if (g.pl) d.DestroyPipelineLayout(d.device, g.pl, nullptr);
    if (g.dp) d.DestroyDescriptorPool(d.device, g.dp, nullptr);
    if (g.dsl) d.DestroyDescriptorSetLayout(d.device, g.dsl, nullptr);
    if (g.fence) d.DestroyFence(d.device, g.fence, nullptr);
    if (g.pool) d.DestroyCommandPool(d.device, g.pool, nullptr);
    g = M{};
}

void freeAs(Host* h, As& a) {
    if (a.as) g.asDestroy(h->d->device, a.as, nullptr);
    freeBuf(h, a.buf);
    a = {};
}

VkImageView g_fillView{};   // a 2D R16 view of the game (placeholder for unused heightmap slots), found once
static VkImageView anyHeightView(Core& c) {
    if (g_fillView) return g_fillView;
    for (auto& [view, vi] : c.views) {
        auto ii{c.images.find(vi.image)};
        if (vi.type == VK_IMAGE_VIEW_TYPE_2D && ii != c.images.end() && (ii->second.usage & VK_IMAGE_USAGE_SAMPLED_BIT) && ii->second.layers == 1
                && vi.format == VK_FORMAT_R16_UNORM) return g_fillView = view;
    }
    return VK_NULL_HANDLE;
}

// decode descriptor set: jobs, pages, counter (as the Bbox binding), dummy image, heightmaps, triangles, records
void writeDecodeSet(Host* h, VkDescriptorSet set, Buf& jobs, Buf& pages, Buf& counter, Buf& tris, Buf& recs, const std::vector<VkImageView>& hv, Buf* dedupe, Buf* img) {
    DeviceData& d{*h->d};
    VkDescriptorBufferInfo bi[7]{ { jobs.b, 0, VK_WHOLE_SIZE }, { pages.b, 0, VK_WHOLE_SIZE }, { counter.b, 0, VK_WHOLE_SIZE },
        { img && img->b ? img->b : counter.b, 0, VK_WHOLE_SIZE }, { tris.b, 0, VK_WHOLE_SIZE }, { recs.b, 0, VK_WHOLE_SIZE }, { dedupe ? dedupe->b : counter.b, 0, VK_WHOLE_SIZE } };
    VkWriteDescriptorSet w[8]{};
    for (uint32_t i = 0; i < 6; i++) w[i] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i < 4 ? i : i + 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bi[i], nullptr };
    w[7] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 7, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bi[6], nullptr };
    VkDescriptorImageInfo ii[16];
    VkImageView fill{VK_NULL_HANDLE};
    {
        std::lock_guard lk{h->core->mu};
        for (VkImageView v : hv) if (v && h->core->views.count(v)) { fill = v; break; }
        if (!fill) fill = anyHeightView(*h->core);
        for (uint32_t i = 0; i < 16; i++) {
            const VkImageView v{i < hv.size() && hv[i] && h->core->views.count(hv[i]) ? hv[i] : fill};   // never a destroyed view
            ii[i] = { VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        }
    }
    w[6] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 4, 0, 16, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, ii, nullptr, nullptr };
    if (!fill) w[6] = w[7];   // (no heightmap view to bind: skip that write)
    d.UpdateDescriptorSets(d.device, fill ? 8 : 7, w, 0, nullptr);
}

void barrier(Host* h, VkCommandBuffer cb, VkPipelineStageFlags2 srcS, VkAccessFlags2 srcA, VkPipelineStageFlags2 dstS, VkAccessFlags2 dstA) {
    const VkMemoryBarrier2 mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, srcS, srcA, dstS, dstA };
    const VkDependencyInfo di{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &mb, 0, nullptr, 0, nullptr };
    h->d->CmdPipelineBarrier2KHR(cb, &di);
}

VkDeviceAddress bufAddress(Host* h, const Buf& b) {
    const VkBufferDeviceAddressInfo ai{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, b.b };
    return g.bufAddr(h->d->device, &ai);
}
VkDeviceAddress asAddress(Host* h, const As& a) {
    const VkAccelerationStructureDeviceAddressInfoKHR ai{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, nullptr, a.as };
    return g.asAddr(h->d->device, &ai);
}

// AS with capacity for `maxPrims` (created once), plus scratch
bool createAs(Host* h, VkAccelerationStructureTypeKHR type, const VkAccelerationStructureGeometryKHR& geo, uint32_t maxPrims, VkBuildAccelerationStructureFlagsKHR flags,
              As& out, Buf& scratch) {
    DeviceData& d{*h->d};
    VkAccelerationStructureBuildGeometryInfoKHR bi{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
    bi.type = type; bi.flags = flags; bi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR; bi.geometryCount = 1; bi.pGeometries = &geo;
    VkAccelerationStructureBuildSizesInfoKHR sz{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };
    g.asSizes(d.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi, &maxPrims, &sz);
    // big buffers with a quarter of headroom: the static pieces' sizes wander by a few % from rebuild to rebuild, and every growth
    // freed and allocated ~100-200 MB at the present (9-18 ms of the frame per rebuild)
    auto roomy = [](VkDeviceSize n) { return n < (VkDeviceSize(8) << 20) ? n : ((n + n / 4) + ((VkDeviceSize(1) << 20) - 1)) & ~((VkDeviceSize(1) << 20) - 1); };
    if (out.buf.size < sz.accelerationStructureSize
        && !makeBuf(h, out.buf, roomy(sz.accelerationStructureSize), VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true)) return false;
    VkAccelerationStructureCreateInfoKHR ci{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR, nullptr, 0, out.buf.b, 0, sz.accelerationStructureSize, type, 0 };
    if (g.asCreate(d.device, &ci, nullptr, &out.as) != VK_SUCCESS) return false;
    const VkDeviceSize sn{std::max(sz.buildScratchSize, sz.updateScratchSize) + 256};
    return scratch.size >= sn || makeBuf(h, scratch, roomy(sn), VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true);
}

VkAccelerationStructureGeometryKHR triGeometry(Host* h, const Buf& tris, uint32_t count, uint32_t first) {
    VkAccelerationStructureGeometryKHR geo{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
    geo.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    geo.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    geo.geometry.triangles = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR, nullptr, VK_FORMAT_R32G32B32_SFLOAT,
        { bufAddress(h, tris) + VkDeviceAddress(first) * 48 }, 16, std::max(count, 1u) * 3 - 1, VK_INDEX_TYPE_NONE_KHR, {}, {} };   // (float3 + packed normal per vertex; 48 B per triangle)
    return geo;
}
VkAccelerationStructureGeometryKHR instGeometry(Host* h, const Buf& inst) {
    VkAccelerationStructureGeometryKHR geo{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
    geo.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    geo.geometry.instances = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR, nullptr, VK_FALSE, { bufAddress(h, inst) } };
    return geo;
}
void recordBuild(Host* h, VkCommandBuffer cb, VkAccelerationStructureTypeKHR type, const VkAccelerationStructureGeometryKHR& geo, uint32_t prims,
                 VkBuildAccelerationStructureFlagsKHR flags, As& as, Buf& scratch, bool update) {
    VkAccelerationStructureBuildGeometryInfoKHR bi{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
    bi.type = type; bi.flags = flags; bi.geometryCount = 1; bi.pGeometries = &geo;
    bi.mode = update ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    if (update) bi.srcAccelerationStructure = as.as;   // refit in place
    bi.dstAccelerationStructure = as.as;
    bi.scratchData.deviceAddress = (bufAddress(h, scratch) + 255) & ~VkDeviceAddress(255);
    const VkAccelerationStructureBuildRangeInfoKHR range{ prims, 0, 0, 0 };
    const VkAccelerationStructureBuildRangeInfoKHR* pr{&range};
    g.asBuild(cb, 1, &bi, &pr);
}

}   // namespace z12rays::rtmod
