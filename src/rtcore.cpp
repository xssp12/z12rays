// Z12RAYS ray-tracing groundwork (see rtcore.hpp).
#include <thread>
#include <atomic>
#include <chrono>
#include <algorithm>
#include <condition_variable>
#include <memory>
#include "rtcore.hpp"
#include "gfxcopy.hpp"
#include <deque>
#include "config.hpp"
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include "platform.hpp"

namespace z12rays::rt {
namespace {

#define RT_FUNCS(X) \
    X(CreateBuffer) X(DestroyBuffer) X(BindBufferMemory) X(BindBufferMemory2) X(AllocateMemory) X(GetBufferDeviceAddress) \
    X(CreateDescriptorSetLayout) X(AllocateDescriptorSets) X(FreeDescriptorSets) X(ResetDescriptorPool) X(DestroyDescriptorPool) \
    X(UpdateDescriptorSets) X(CreateDescriptorUpdateTemplate) X(UpdateDescriptorSetWithTemplate) \
    X(CreateShaderModule) X(CreateGraphicsPipelines) X(CreateComputePipelines) X(CreatePipelineLayout) \
    X(BeginCommandBuffer) X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushDescriptorSetKHR) \
    X(CmdPushDescriptorSetWithTemplateKHR) X(CmdPushConstants) X(CmdBindIndexBuffer) X(CmdBindIndexBuffer2KHR) \
    X(CmdDrawIndexed) X(CmdDrawIndexedIndirect) X(CmdDrawIndexedIndirectCount) X(CmdExecuteCommands) X(DeviceWaitIdle) \
    X(CreateImage) X(DestroyImage) X(CreateImageView) X(DestroyImageView) X(CmdBindVertexBuffers) X(CmdBindVertexBuffers2) \
    X(CmdDraw) X(CmdDrawIndirect) X(CmdDrawIndirectCount) X(CmdDispatch) X(CmdDispatchIndirect) X(CmdDispatchBase) X(FreeMemory) \
    X(CmdBeginRendering) X(CmdBeginRenderPass) X(CmdBeginRenderPass2) X(CreateFramebuffer) X(DestroyFramebuffer) \
    X(DestroyPipeline) X(DestroyShaderModule) X(DestroyPipelineLayout) X(DestroyDescriptorSetLayout) \
    X(CreatePipelineCache) X(GetPipelineCacheData) X(DestroyPipelineCache) X(DestroyRenderPass)

struct Fns {
#define X(n) PFN_vk##n n{};
    RT_FUNCS(X)
#undef X
};

struct CbState {
    VkPipeline pipe{};
    bool capture{true};   // record this pipeline's draws (capture filter)
    std::array<BoundSet, 8> sets;
    VkBuffer index{}; VkDeviceSize indexOffset{}; VkIndexType indexType{};
    std::array<uint32_t, 8> push{};
    std::array<VkBuffer, 4> vb{}; std::array<VkDeviceSize, 4> vbOffset{}; std::array<uint32_t, 4> vbStride{};
    std::vector<Draw> draws;
    std::shared_ptr<const std::array<BoundSet, 8>> snap;   // `sets` as of the last change (draws share it)
    int8_t skipLayer{-1};   // inside a render pass into Core::skipImage (0): its draws are not issued (see Core)
    int8_t trackLayer{-1};  // inside a render pass into Core::trackImage (its layer)
    bool dskip{false};      // inside a render pass into one of Core::depthSkip: its draws are not issued
    bool haveFirst{false}; Draw first;   // (while skipping: this command buffer's first draw, for a secondary executed in such a pass)
    uint64_t hintKey{0}; size_t hintIdx{SIZE_MAX};   // (the camera hint the draws left out add to: its bindings' key, its place in draws)
    uint32_t seq{0}, nextIdx{0};   // this recording's number and its draws so far (Draw::cb, Draw::idx)
};

// the game's compute bindings in a command buffer (restored after module work recorded into it)
struct ComputeState {
    VkPipeline pipe{};
    std::array<VkDescriptorSet, 8> sets{}; std::array<VkPipelineLayout, 8> setLayout{}; std::array<std::vector<uint32_t>, 8> dyn;
    VkPipelineLayout pushLayout{}; VkShaderStageFlags pushStages{}; uint32_t pushLo{UINT32_MAX}, pushHi{0};
    std::array<uint8_t, 256> push{};
    bool pushedDescriptors{false};
    const Substitute* active{};   // substituted pipeline currently bound
    Substitute activeCopy;
    void (*observe)(Host*, VkCommandBuffer, const BoundSet*){};   // observer of the bound (not replaced) pipeline
    bool observeRecords{false};                                     // it records commands: rebind the game's state after it
    std::array<PushedSet, 8> pushed;                               // compute push descriptors (for observers)
};

struct State;
// destruction of game objects deferred while the RT module is loaded: its async static decode and its descriptors may still
// read them for a few frames after the game is done with them (the core forgets them at once; the driver frees them later)
struct Deferred { uint64_t at; int kind; uint64_t handle; const VkAllocationCallbacks* alloc; VkDevice dev; };   // kind: 0 buffer, 1 image, 2 view, 3 memory
constexpr uint64_t kDeferFrames{16};
struct State {
    Core core;
    std::atomic<uint32_t> layoutGen{0};
    std::mutex deferMu;
    std::deque<Deferred> deferred;
    std::atomic<bool> deferOn{false};
    std::mutex csMu;
    std::unordered_map<VkCommandBuffer, ComputeState> cs;
    Fns next;   // the next layer's or driver's functions
    struct Shard { std::mutex mu; std::unordered_map<VkCommandBuffer, CbState> map; };
    std::array<Shard, 32> shards;   // per command buffer state, sharded: the game records on several threads
    std::atomic<uint32_t> cbSeq{1};   // command buffer recordings (CbState::seq)
    std::unordered_map<uint32_t, uint32_t> frameRank;   // (under core.mu) this frame's submitted recordings -> their submit order
    // module
    void* mod{};
    PFN_z12raysRtFrame modFrame{};
    PFN_z12raysRtShutdown modShutdown{};
    std::atomic<PFN_z12raysRtSubmit> modSubmit{nullptr};   // (game threads call it: cleared before the module drains)
    int64_t modMtime{0}, modFailedMtime{0};
    std::string modPath;
    std::string modCopy;   // the private copy loaded (removed after unloading: Windows keeps a loaded library's file locked)
    Host host;
    std::atomic<uint64_t> presents{0};
    bool wantModule{false};
    uint64_t unloadAt{0};   // module draining: unload at this present (command buffers recorded with its objects run first)
    // forward-shader substitution (Core::gfxSubs): the index (game shader hash -> Z12RAYS's file), SPIR-V read once per file,
    // the extended layouts (per game layout; kept until the device goes: command buffers bind sets with them), and the
    // per command buffer state: the replacement layout bound and its two sets (rebound after the game's descriptor binds)
    struct FwdEntry { uint32_t kind; std::string file; };
    std::unordered_map<uint64_t, FwdEntry> fwdFs;
    std::unordered_map<uint64_t, std::string> fwdVs;
    std::mutex fwdMu;   // the three below
    std::unordered_map<std::string, std::vector<uint32_t>> fwdSpv;
    std::unordered_map<VkPipelineLayout, VkPipelineLayout> fwdLayouts;
    std::vector<VkPipelineLayout> fwdLayoutsAll;
    // background creation of the replacements: one compiles in ~0.5 s on a cold driver cache, and made inside the game's
    // pipeline creation they stalled the first launch (~2100 of them) and every new material for that long. A game pipeline
    // with a replacement on the way is listed in gfxSubs without one (its binds count as orphan binds: the module keeps the
    // game's shadow maps meanwhile). Jobs carry a copy of the game's create info; the render pass in it outlives the game's
    // destroy call until no job needs it; every other stage's module is made from the game's SPIR-V saved by hash
    struct FwdJob {
        uint64_t id{}; VkDevice dev{}; VkPipeline game{}; uint64_t fs{}; uint32_t kind{}; VkPipelineLayout layout{};
        std::string fsFile, vsFile;     // vsFile: particles only (their vertex stage traces)
        std::vector<uint64_t> spv;      // per stage: the game module's hash
        std::unique_ptr<GraphicsPipelineCopy> ci;
    };
    std::mutex fwdQMu;   // everything below up to the workers (taken before gfxMu where both are needed)
    std::condition_variable fwdQCv;
    std::deque<FwdJob> fwdJobs;
    std::unordered_map<VkPipeline, uint64_t> fwdPending;   // game pipeline -> its job (gone: destroyed, the result is dropped)
    std::unordered_map<VkRenderPass, uint32_t> fwdPassRefs;
    std::vector<std::pair<VkRenderPass, const VkAllocationCallbacks*>> fwdPassDead;   // destroyed by the game while a job needed them
    uint64_t fwdNextId{1};
    uint32_t fwdRunning{0};
    bool fwdStop{false};
    std::vector<std::thread> fwdWorkers;
    struct GfxCb { VkPipelineLayout layout{}; VkDescriptorSet s5{}, s6{}; };
    struct GfxShard { std::mutex mu; std::unordered_map<VkCommandBuffer, GfxCb> map; std::atomic<uint32_t> active{0}; };   // active: entries with a layout (no lock taken while 0)
    std::array<GfxShard, 32> gfxShards;
    std::atomic<uint32_t> heapLayouts{0};
    std::unordered_set<uint64_t> shadowReaders;   // (under core.mu) shader modules that name the sun's shadow maps
    // Z12RAYS's own pipeline cache for the replacements (<cacheDir>/fwd-pipelines.bin: the driver's disk cache is too small for
    // them next to the game's), saved once creation has been quiet for a while
    VkPipelineCache fwdCache{};
    uint32_t fwdSavedAt{0}, fwdSeen{0}; uint64_t fwdQuietSince{0};
    // the cache is saved off the present path (joined at device destruction; at a process exit without one it is simply cut
    // off: its temporary file is never renamed over the cache)
    struct Saver { std::thread t; std::atomic<bool> busy{false}; } fwdSaver;
    // the game's descriptor set layouts it destroyed while Z12RAYS still builds pipeline layouts from them (the module's kernels
    // on the game's layouts, the forward replacements): destroyed with the device instead (they are tiny)
    std::vector<std::pair<VkDescriptorSetLayout, const VkAllocationCallbacks*>> deadSetLayouts;
    std::chrono::steady_clock::time_point fwdLastSave{};
};
// never destroyed: the game's threads and Z12RAYS's workers may still be running while a process exits (a game that quits without
// destroying its device), and a destroyed std::thread that is still joinable aborts the process
State& g{*new State};
uint64_t presentCount() { return g.presents.load(std::memory_order_relaxed); }


bool isDynamic(VkDescriptorType t) {
    return t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
}
bool isBuffer(VkDescriptorType t) {
    return t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || isDynamic(t);
}
bool isImage(VkDescriptorType t) {
    return t == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || t == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
}
uint64_t fnv(const void* p, size_t n) {
    uint64_t h{1469598103934665603ULL};
    for (size_t i{0}; i < n; ++i) { h ^= static_cast<const unsigned char*>(p)[i]; h *= 1099511628211ULL; }
    return h;
}

// ---------------------------------------------------------------- resources
VKAPI_ATTR VkResult VKAPI_CALL CreateBuffer(VkDevice dev, const VkBufferCreateInfo* ci, const VkAllocationCallbacks* a, VkBuffer* b) {
    VkBufferCreateInfo c{*ci};
    const VkBufferUsageFlags geo{VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT
        | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
    if (g.core.d && g.core.d->rtPrep && (c.usage & geo) && !(c.flags & VK_BUFFER_CREATE_SPARSE_BINDING_BIT))
        c.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR
            | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkResult r{g.next.CreateBuffer(dev, &c, a, b)};
    if (r != VK_SUCCESS && c.usage != ci->usage)   // never fail the game because of us
        r = g.next.CreateBuffer(dev, ci, a, b), c.usage = ci->usage;
    if (r == VK_SUCCESS) {
        std::lock_guard l{g.core.mu};
        g.core.buffers[*b] = { c.size, c.usage, 0 };
    }
    return r;
}
bool defer(VkDevice dev, int kind, uint64_t handle, const VkAllocationCallbacks* a) {
    if (!handle || !g.deferOn.load(std::memory_order_relaxed)) return false;
    std::lock_guard l{g.deferMu};
    g.deferred.push_back({ presentCount() + kDeferFrames, kind, handle, a, dev });
    return true;
}
void destroyNow(const Deferred& d) {
    switch (d.kind) {
        case 0: g.next.DestroyBuffer(d.dev, reinterpret_cast<VkBuffer>(d.handle), d.alloc); break;
        case 1: g.next.DestroyImage(d.dev, reinterpret_cast<VkImage>(d.handle), d.alloc); break;
        case 2: g.next.DestroyImageView(d.dev, reinterpret_cast<VkImageView>(d.handle), d.alloc); break;
        case 3: g.next.FreeMemory(d.dev, reinterpret_cast<VkDeviceMemory>(d.handle), d.alloc); break;
    }
}
void flushDeferred(bool all) {   // (present thread; all: device teardown or module gone)
    std::vector<Deferred> due;
    {
        std::lock_guard l{g.deferMu};
        const uint64_t now{presentCount()};
        while (!g.deferred.empty() && (all || g.deferred.front().at <= now)) { due.push_back(g.deferred.front()); g.deferred.pop_front(); }
    }
    for (const Deferred& d : due) destroyNow(d);   // (in order: a buffer before the memory it was bound to)
}
VKAPI_ATTR void VKAPI_CALL DestroyBuffer(VkDevice dev, VkBuffer b, const VkAllocationCallbacks* a) {
    if (b) { std::lock_guard l{g.core.mu}; g.core.buffers.erase(b); }
    if (defer(dev, 0, reinterpret_cast<uint64_t>(b), a)) return;
    g.next.DestroyBuffer(dev, b, a);
}
VKAPI_ATTR void VKAPI_CALL FreeMemory(VkDevice dev, VkDeviceMemory m, const VkAllocationCallbacks* a) {
    if (defer(dev, 3, reinterpret_cast<uint64_t>(m), a)) return;
    g.next.FreeMemory(dev, m, a);
}
void noteAddress(VkDevice dev, VkBuffer b) {
    VkBufferUsageFlags usage{0};
    {
        std::lock_guard l{g.core.mu};
        auto it{g.core.buffers.find(b)};
        if (it == g.core.buffers.end()) return;
        usage = it->second.usage;
    }
    if (!(usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) || !g.next.GetBufferDeviceAddress) return;
    const VkBufferDeviceAddressInfo ai{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, b };
    const VkDeviceAddress addr{g.next.GetBufferDeviceAddress(dev, &ai)};
    std::lock_guard l{g.core.mu};
    auto it{g.core.buffers.find(b)};
    if (it != g.core.buffers.end()) it->second.addr = addr;
}
VKAPI_ATTR VkResult VKAPI_CALL BindBufferMemory(VkDevice dev, VkBuffer b, VkDeviceMemory m, VkDeviceSize o) {
    const VkResult r{g.next.BindBufferMemory(dev, b, m, o)};
    if (r == VK_SUCCESS) noteAddress(dev, b);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL BindBufferMemory2(VkDevice dev, uint32_t n, const VkBindBufferMemoryInfo* bi) {
    const VkResult r{g.next.BindBufferMemory2(dev, n, bi)};
    if (r == VK_SUCCESS) for (uint32_t i = 0; i < n; i++) noteAddress(dev, bi[i].buffer);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL AllocateMemory(VkDevice dev, const VkMemoryAllocateInfo* ai, const VkAllocationCallbacks* a, VkDeviceMemory* m) {
    // every allocation may back a buffer we gave SHADER_DEVICE_ADDRESS usage: it needs the DEVICE_ADDRESS flag
    if (!g.core.d || !g.core.d->rtPrep) return g.next.AllocateMemory(dev, ai, a, m);
    VkMemoryAllocateInfo c{*ai};
    VkMemoryAllocateFlagsInfo own{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, c.pNext, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0 };
    VkMemoryAllocateFlagsInfo* appFlags{nullptr};
    for (auto* p{static_cast<const VkBaseInStructure*>(ai->pNext)}; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO)
            appFlags = const_cast<VkMemoryAllocateFlagsInfo*>(reinterpret_cast<const VkMemoryAllocateFlagsInfo*>(p));
    VkMemoryAllocateFlags saved{0};
    if (appFlags) { saved = appFlags->flags; appFlags->flags |= VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT; }   // restored below
    else c.pNext = &own;
    VkResult r{g.next.AllocateMemory(dev, &c, a, m)};
    if (appFlags) appFlags->flags = saved;
    if (r != VK_SUCCESS) r = g.next.AllocateMemory(dev, ai, a, m);
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateImage(VkDevice dev, const VkImageCreateInfo* ci, const VkAllocationCallbacks* a, VkImage* img) {
    // cube-compatible colour targets (the game's dynamic reflection captures): STORAGE usage too, so the module can write
    // ray-traced faces into them (when the format supports storage images; the game's own use is unchanged)
    VkImageCreateInfo c2;
    if (g.core.d && g.core.d->rtPrep && (ci->flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) && (ci->usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)
        && !(ci->usage & VK_IMAGE_USAGE_STORAGE_BIT) && ci->tiling == VK_IMAGE_TILING_OPTIMAL && g.core.d->instance && g.core.d->instance->GetPhysicalDeviceFormatProperties) {
        VkFormatProperties fp{};
        g.core.d->instance->GetPhysicalDeviceFormatProperties(g.core.d->physdev, ci->format, &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) {
            c2 = *ci; c2.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
            const VkResult r2{g.next.CreateImage(dev, &c2, a, img)};
            if (r2 == VK_SUCCESS) {
                g.core.storageCubes.fetch_add(1);
                log("rt core: cube target %ux%u x%u layers, %u mips, format %d: storage usage added", ci->extent.width, ci->extent.height, ci->arrayLayers, ci->mipLevels, int(ci->format));
                std::lock_guard l{g.core.mu}; g.core.images[*img] = { ci->extent, ci->format, ci->mipLevels, ci->arrayLayers, c2.usage, ci->flags };
                return r2;
            }
        }
    }
    const VkResult r{g.next.CreateImage(dev, ci, a, img)};
    if (r == VK_SUCCESS) { std::lock_guard l{g.core.mu}; g.core.images[*img] = { ci->extent, ci->format, ci->mipLevels, ci->arrayLayers, ci->usage, ci->flags }; }
    return r;
}
void clearSkipTargets(VkImage only) {   // (VK_NULL_HANDLE: all) the render targets whose draws the core skips or tracks
    VkImage e{only};
    if (!only || g.core.skipImage.load() == only) g.core.skipImage.store(VK_NULL_HANDLE);
    if (!only || g.core.trackImage.load() == only) g.core.trackImage.store(VK_NULL_HANDLE);
    for (auto& d : g.core.depthSkip) { e = only; if (!only) d.store(VK_NULL_HANDLE); else d.compare_exchange_strong(e, VK_NULL_HANDLE); }
}
VKAPI_ATTR void VKAPI_CALL DestroyImage(VkDevice dev, VkImage img, const VkAllocationCallbacks* a) {
    if (img) { clearSkipTargets(img); std::lock_guard l{g.core.mu}; g.core.images.erase(img); }   // (a reused handle must not inherit a skip)
    if (defer(dev, 1, reinterpret_cast<uint64_t>(img), a)) return;
    g.next.DestroyImage(dev, img, a);
}
VKAPI_ATTR VkResult VKAPI_CALL CreateImageView(VkDevice dev, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks* a, VkImageView* v) {
    const VkResult r{g.next.CreateImageView(dev, ci, a, v)};
    if (r == VK_SUCCESS) { std::lock_guard l{g.core.mu}; g.core.views[*v] = { ci->image, ci->format, ci->viewType, ci->subresourceRange.baseMipLevel,
        ci->subresourceRange.baseArrayLayer, ci->subresourceRange.layerCount }; }
    return r;
}
VKAPI_ATTR void VKAPI_CALL DestroyImageView(VkDevice dev, VkImageView v, const VkAllocationCallbacks* a) {
    if (v) { std::lock_guard l{g.core.mu}; g.core.views.erase(v); }
    if (defer(dev, 2, reinterpret_cast<uint64_t>(v), a)) return;
    g.next.DestroyImageView(dev, v, a);
}

// ---------------------------------------------------------------- descriptors
VKAPI_ATTR VkResult VKAPI_CALL CreateDescriptorSetLayout(VkDevice dev, const VkDescriptorSetLayoutCreateInfo* ci, const VkAllocationCallbacks* a,
                                                         VkDescriptorSetLayout* l) {
    // the game's bindless texture heap (a sampled-image array of thousands): visible to compute too, so the RT kernels can
    // sample material textures through the game's own set (the game declares it for its graphics stages only, and a
    // compute dispatch then reads its descriptors as null). Same bindings, order and pNext (binding flags stay aligned)
    std::vector<VkDescriptorSetLayoutBinding> wide;
    VkDescriptorSetLayoutCreateInfo ci2;
    bool heap{false};
    for (uint32_t i = 0; i < ci->bindingCount; i++)
        if (ci->pBindings[i].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE && ci->pBindings[i].descriptorCount >= 4096) heap = true;
    if (heap) {
        wide.assign(ci->pBindings, ci->pBindings + ci->bindingCount);
        uint32_t was{0};
        for (auto& b : wide) { was |= b.stageFlags; if (b.stageFlags != VK_SHADER_STAGE_ALL) b.stageFlags |= VK_SHADER_STAGE_COMPUTE_BIT; }
        ci2 = *ci; ci2.pBindings = wide.data(); ci = &ci2;
        log("rt core: bindless layout (%u bindings): compute stage added (stages were 0x%x)", ci->bindingCount, was);
    }
    const VkResult r{g.next.CreateDescriptorSetLayout(dev, ci, a, l)};
    if (r == VK_SUCCESS && heap) {   // (the forward replacement pipelines take the first one as their set 5)
        VkDescriptorSetLayout none{VK_NULL_HANDLE};
        g.core.heapLayout.compare_exchange_strong(none, *l);
        g.heapLayouts.fetch_add(1);
    }
    if (r == VK_SUCCESS) {
        std::vector<LayoutBinding> b;
        for (uint32_t i = 0; i < ci->bindingCount; i++) b.push_back({ ci->pBindings[i].binding, ci->pBindings[i].descriptorType, ci->pBindings[i].descriptorCount });
        std::lock_guard lk{g.core.mu};
        g.core.layouts[*l] = std::move(b);
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL CreatePipelineLayout(VkDevice dev, const VkPipelineLayoutCreateInfo* ci, const VkAllocationCallbacks* a, VkPipelineLayout* l) {
    const VkResult r{g.next.CreatePipelineLayout(dev, ci, a, l)};
    if (r == VK_SUCCESS) {
        std::lock_guard lk{g.core.mu};
        if (g.core.pipeLayouts.count(*l)) { g.layoutGen.fetch_add(1); std::lock_guard fl{g.fwdMu}; g.fwdLayouts.erase(*l); }   // a reused handle: thread caches (and forward layouts) start over
        PipeLayoutInfo& pli{g.core.pipeLayouts[*l]};
        pli.sets.assign(ci->pSetLayouts, ci->pSetLayouts + ci->setLayoutCount);
        pli.push.assign(ci->pPushConstantRanges, ci->pPushConstantRanges + ci->pushConstantRangeCount);
        pli.dyn = {};
        for (uint32_t i = 0; i < ci->setLayoutCount && i < 8; i++)
            if (auto li{g.core.layouts.find(ci->pSetLayouts[i])}; li != g.core.layouts.end())
                for (const auto& b : li->second) if (isDynamic(b.type)) pli.dyn[i] = uint8_t(std::min<uint32_t>(255, pli.dyn[i] + b.count));
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL AllocateDescriptorSets(VkDevice dev, const VkDescriptorSetAllocateInfo* ai, VkDescriptorSet* s) {
    const VkResult r{g.next.AllocateDescriptorSets(dev, ai, s)};
    if (r == VK_SUCCESS) {
        std::lock_guard lk{g.core.mu};
        for (uint32_t i = 0; i < ai->descriptorSetCount; i++) g.core.sets[s[i]] = { ai->pSetLayouts[i], ai->descriptorPool, {} };
    }
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL FreeDescriptorSets(VkDevice dev, VkDescriptorPool p, uint32_t n, const VkDescriptorSet* s) {
    {
        std::lock_guard lk{g.core.mu};
        for (uint32_t i = 0; i < n; i++) g.core.sets.erase(s[i]);
    }
    return g.next.FreeDescriptorSets(dev, p, n, s);
}
void dropPool(VkDescriptorPool p) {
    std::lock_guard lk{g.core.mu};
    for (auto it{g.core.sets.begin()}; it != g.core.sets.end();)
        it = it->second.pool == p ? g.core.sets.erase(it) : std::next(it);
}
VKAPI_ATTR VkResult VKAPI_CALL ResetDescriptorPool(VkDevice dev, VkDescriptorPool p, VkDescriptorPoolResetFlags f) {
    dropPool(p);
    return g.next.ResetDescriptorPool(dev, p, f);
}
VKAPI_ATTR void VKAPI_CALL DestroyDescriptorPool(VkDevice dev, VkDescriptorPool p, const VkAllocationCallbacks* a) {
    dropPool(p);
    g.next.DestroyDescriptorPool(dev, p, a);
}
template <class Bufs, class Imgs>
void applyWrite(Bufs& bufs, Imgs& imgs, const VkWriteDescriptorSet& w, bool layouts = false) {   // layouts: core.mu held, note each view's layout
    if (isBuffer(w.descriptorType) && w.pBufferInfo)
        for (uint32_t k = 0; k < w.descriptorCount; k++)   // (array overflow into the next binding is not modelled)
            bufs[(w.dstBinding << 16) | (w.dstArrayElement + k)] = { w.pBufferInfo[k].buffer, w.pBufferInfo[k].offset, w.pBufferInfo[k].range };
    else if (isImage(w.descriptorType) && w.pImageInfo)
        for (uint32_t k = 0; k < w.descriptorCount; k++) {
            imgs[(w.dstBinding << 16) | (w.dstArrayElement + k)] = w.pImageInfo[k].imageView;
            if (layouts && w.pImageInfo[k].imageView) g.core.viewLayout[w.pImageInfo[k].imageView] = w.pImageInfo[k].imageLayout;
        }
}
VKAPI_ATTR void VKAPI_CALL UpdateDescriptorSets(VkDevice dev, uint32_t nw, const VkWriteDescriptorSet* w, uint32_t nc, const VkCopyDescriptorSet* c) {
    bool any{nc > 0};
    for (uint32_t i = 0; i < nw && !any; i++) any = isBuffer(w[i].descriptorType) || isImage(w[i].descriptorType);
    if (any) {
        std::lock_guard lk{g.core.mu};
        for (uint32_t i = 0; i < nw; i++) {
            auto it{g.core.sets.find(w[i].dstSet)};
            if (it != g.core.sets.end()) applyWrite(it->second.bufs, it->second.imgs, w[i], true);
        }
        for (uint32_t i = 0; i < nc; i++) {
            auto src{g.core.sets.find(c[i].srcSet)}, dst{g.core.sets.find(c[i].dstSet)};
            if (src == g.core.sets.end() || dst == g.core.sets.end()) continue;
            for (uint32_t k = 0; k < c[i].descriptorCount; k++) {
                const uint32_t sk{(c[i].srcBinding << 16) | (c[i].srcArrayElement + k)}, dk{(c[i].dstBinding << 16) | (c[i].dstArrayElement + k)};
                if (auto e{src->second.bufs.find(sk)}; e != src->second.bufs.end()) dst->second.bufs[dk] = e->second;
                if (auto e{src->second.imgs.find(sk)}; e != src->second.imgs.end()) dst->second.imgs[dk] = e->second;
            }
        }
    }
    g.next.UpdateDescriptorSets(dev, nw, w, nc, c);
}
VKAPI_ATTR VkResult VKAPI_CALL CreateDescriptorUpdateTemplate(VkDevice dev, const VkDescriptorUpdateTemplateCreateInfo* ci,
                                                              const VkAllocationCallbacks* a, VkDescriptorUpdateTemplate* t) {
    const VkResult r{g.next.CreateDescriptorUpdateTemplate(dev, ci, a, t)};
    if (r == VK_SUCCESS) {
        std::lock_guard lk{g.core.mu};
        g.core.templates[*t] = { { ci->pDescriptorUpdateEntries, ci->pDescriptorUpdateEntries + ci->descriptorUpdateEntryCount },
                                 ci->templateType, ci->descriptorSetLayout };
    }
    return r;
}
template <class Bufs, class Imgs>
void applyTemplate(Bufs& bufs, Imgs& imgs, const TemplateInfo& t, const void* data) {
    for (const auto& e : t.entries) {
        for (uint32_t k = 0; k < e.descriptorCount; k++) {
            const char* p{static_cast<const char*>(data) + e.offset + k * e.stride};
            if (isBuffer(e.descriptorType)) {
                const auto* bi{reinterpret_cast<const VkDescriptorBufferInfo*>(p)};
                bufs[(e.dstBinding << 16) | (e.dstArrayElement + k)] = { bi->buffer, bi->offset, bi->range };
            } else if (isImage(e.descriptorType)) {
                const auto* ii{reinterpret_cast<const VkDescriptorImageInfo*>(p)};
                imgs[(e.dstBinding << 16) | (e.dstArrayElement + k)] = ii->imageView;
                if (ii->imageView) g.core.viewLayout[ii->imageView] = ii->imageLayout;
            }
        }
    }
}
VKAPI_ATTR void VKAPI_CALL UpdateDescriptorSetWithTemplate(VkDevice dev, VkDescriptorSet s, VkDescriptorUpdateTemplate t, const void* data) {
    {
        std::lock_guard lk{g.core.mu};
        auto ti{g.core.templates.find(t)};
        auto si{g.core.sets.find(s)};
        if (ti != g.core.templates.end() && si != g.core.sets.end()) applyTemplate(si->second.bufs, si->second.imgs, ti->second, data);
    }
    g.next.UpdateDescriptorSetWithTemplate(dev, s, t, data);
}

// ---------------------------------------------------------------- shaders and pipelines
VKAPI_ATTR VkResult VKAPI_CALL CreateShaderModule(VkDevice dev, const VkShaderModuleCreateInfo* ci, const VkAllocationCallbacks* a, VkShaderModule* m) {
    const VkResult r{g.next.CreateShaderModule(dev, ci, a, m)};
    if (r == VK_SUCCESS) {
        const uint64_t h{fnv(ci->pCode, ci->codeSize)};
        char fn[64];
        std::snprintf(fn, sizeof fn, "%016llx.spv", static_cast<unsigned long long>(h));
        const std::string path{g.core.spvDir + "/" + fn};
        if (!plat::exists(path)) {   // (written whole under another name, then renamed: a reader never sees part of one)
            const std::string tmp{path + "." + std::to_string(plat::processId()) + "." + std::to_string(reinterpret_cast<uintptr_t>(*m)) + ".tmp"};
            if (FILE* f{plat::fopen(tmp, "wb")}) {
                const bool ok{std::fwrite(ci->pCode, 1, ci->codeSize, f) == ci->codeSize};
                if (std::fclose(f) == 0 && ok) plat::renameFile(tmp, path); else plat::removeFile(tmp);
            }
        }
        // readers of the sun's shadow maps (names in the module: the forward shaders keep only what they use)
        const std::string_view code{reinterpret_cast<const char*>(ci->pCode), ci->codeSize};
        const bool shadow{code.find(std::string_view{"ShadowMap\0", 10}) != std::string_view::npos || code.find(std::string_view{"shadowMapTex\0", 13}) != std::string_view::npos
            || code.find(std::string_view{"ShadowMapTex\0", 13}) != std::string_view::npos};
        std::lock_guard lk{g.core.mu};
        g.core.modules[*m] = h;
        if (shadow) g.shadowReaders.insert(h);
    }
    return r;
}
uint64_t stageHash(const VkPipelineShaderStageCreateInfo& s) {
    auto it{g.core.modules.find(s.module)};
    return it != g.core.modules.end() ? it->second : 0;
}
// ---------------------------------------------------------------- forward-shader substitution (Core::gfxSubs)
bool readSpv(const std::string& path, std::vector<uint32_t>& out) {
    FILE* f{plat::fopen(path, "rb")};
    if (!f) return false;
    std::vector<uint32_t> w;
    uint32_t buf[4096];
    size_t n;
    while ((n = std::fread(buf, 4, 4096, f)) > 0) w.insert(w.end(), buf, buf + n);
    std::fclose(f);
    if (w.size() < 5 || w[0] != 0x07230203u) return false;
    out.swap(w);
    return true;
}
void loadFwdIndex() {
    const std::string path{g.host.libDir + "fwd/index.txt"};
    FILE* f{plat::fopen(path, "r")};
    if (!f) { log("rt core: no forward shaders (%s): forward-lit surfaces keep the game's shadow maps", path.c_str()); return; }
    char line[512];
    while (std::fgets(line, sizeof line, f)) {
        if (line[0] == '#') continue;
        std::string_view tok[4];   // "fs KIND HASH FILE" or "vs - HASH FILE"
        size_t n{0};
        for (const char* p{line}; n < 4;) {
            while (*p == ' ' || *p == '\t') p++;
            const char* b{p};
            while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
            if (p == b) break;
            tok[n++] = { b, size_t(p - b) };
        }
        if (n != 4) continue;
        const uint64_t h{plat::parseUnsigned(tok[2], 16)};
        if (tok[0] == "fs") g.fwdFs[h] = { uint32_t(plat::parseUnsigned(tok[1])), std::string(tok[3]) };
        else if (tok[0] == "vs") g.fwdVs[h] = std::string(tok[3]);
    }
    std::fclose(f);
    g.core.gfxIndexed.store(uint32_t(g.fwdFs.size() + g.fwdVs.size()));
    log("rt core: forward shaders: %zu fragment, %zu vertex (%s)", g.fwdFs.size(), g.fwdVs.size(), path.c_str());
}
std::string fwdCachePath() { return g.host.cacheDir + "/fwd-pipelines.bin"; }
// the forward build the cache was made for (a hash of fwd/index.txt): the cache only grows, so after a rebuild of the forward
// shaders it starts again instead of carrying every earlier build's pipelines (it reached 5 GB)
std::string fwdBuildKey() {
    FILE* f{plat::fopen(g.host.libDir + "fwd/index.txt", "rb")};
    if (!f) return {};
    std::string text; char buf[4096]; size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
    std::fclose(f);
    char key[32];
    std::snprintf(key, sizeof key, "%016llx", static_cast<unsigned long long>(fnv(text.data(), text.size())));
    return key;
}
void loadFwdCache(VkDevice dev) {
    std::vector<char> data;
    std::string stored;
    if (FILE* k{plat::fopen(fwdCachePath() + ".key", "rb")}) { char buf[64]{}; if (std::fgets(buf, sizeof buf, k)) stored = buf; std::fclose(k); }
    const bool sameBuild{!stored.empty() && stored == fwdBuildKey()};
    if (FILE* f{sameBuild ? plat::fopen(fwdCachePath(), "rb") : nullptr}) {
        char buf[65536];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) data.insert(data.end(), buf, buf + n);
        std::fclose(f);
    }
    VkPipelineCacheCreateInfo ci{ VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, nullptr, 0, data.size(), data.empty() ? nullptr : data.data() };
    if (g.next.CreatePipelineCache(dev, &ci, nullptr, &g.fwdCache) != VK_SUCCESS) {   // (data from another driver: start empty)
        ci.initialDataSize = 0; ci.pInitialData = nullptr;
        if (g.next.CreatePipelineCache(dev, &ci, nullptr, &g.fwdCache) != VK_SUCCESS) g.fwdCache = VK_NULL_HANDLE;
    }
    log("rt core: forward pipeline cache %s (%zu bytes)", g.fwdCache ? "ready" : "unavailable", data.size());
}
void saveFwdCache(VkDevice dev) {
    if (!g.fwdCache || !g.next.GetPipelineCacheData) return;
    size_t n{0};
    if (g.next.GetPipelineCacheData(dev, g.fwdCache, &n, nullptr) != VK_SUCCESS || !n) return;
    std::vector<char> data(n);
    if (g.next.GetPipelineCacheData(dev, g.fwdCache, &n, data.data()) != VK_SUCCESS) return;
    const std::string path{fwdCachePath()}, tmp{path + ".new"};
    FILE* f{plat::fopen(tmp, "wb")};
    if (!f) return;
    const bool ok{std::fwrite(data.data(), 1, n, f) == n};
    std::fclose(f);
    if (ok && plat::renameFile(tmp, path)) {
        if (FILE* k{plat::fopen(path + ".key", "wb")}) { std::fputs(fwdBuildKey().c_str(), k); std::fclose(k); }
        log("rt core: forward pipeline cache saved (%zu bytes, %u pipelines)", n, g.core.gfxCreated.load());
    }
}
// the save off the present path: the driver's cache for ~3000 forward pipelines is ~4 GB, and copying and writing it inside
// vkQueuePresentKHR froze the game for 4-5 s every time new pipelines stopped coming (several times a drive). The pipeline
// cache is internally synchronised, so a worker may read it while the game creates pipelines. At most one save at a time,
// and at most one every 5 minutes while playing (the unload saves the rest)
void saveFwdCacheAsync(VkDevice dev) {
    if (g.fwdSaver.busy.exchange(true)) return;
    if (g.fwdSaver.t.joinable()) g.fwdSaver.t.join();
    g.fwdLastSave = std::chrono::steady_clock::now();
    g.fwdSaver.t = std::thread([dev] { saveFwdCache(dev); g.fwdSaver.busy.store(false); });
}
void createSet6Layout(VkDevice dev) {
    const VkShaderStageFlags st{VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT};
    VkDescriptorSetLayoutBinding b[14]{ { 0, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, st, nullptr }, { 1, VK_DESCRIPTOR_TYPE_SAMPLER, 1, st, nullptr } };
    for (uint32_t i = 2; i < 8; i++) b[i] = { i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, st, nullptr };   // triangle/position buffers, frame, samples
    b[8] = { 8, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kSet6TexSlots, st, nullptr };   // classic/terrain textures, cookies, cloud shadow
    b[9] = { 9, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, st, nullptr };               // texture remap
    b[10] = { 10, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2, st, nullptr };              // bounce light (ping-pong)
    b[11] = { 11, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, st, nullptr };              // the game's last-frame HDR scene
    b[12] = { 12, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, st, nullptr };              // and its depth
    b[13] = { 13, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, st, nullptr };             // world light cache
    VkDescriptorSetLayoutCreateInfo li{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 14, b };
    if (g.next.CreateDescriptorSetLayout(dev, &li, nullptr, &g.core.set6Layout) != VK_SUCCESS) g.core.set6Layout = VK_NULL_HANDLE;
    VkDescriptorSetLayoutCreateInfo ei{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    if (g.next.CreateDescriptorSetLayout(dev, &ei, nullptr, &g.core.emptyLayout) != VK_SUCCESS) g.core.emptyLayout = VK_NULL_HANDLE;
}
// the game's layout + empty sets up to 4 + set 5 (the bindless heap) + set 6 (Z12RAYS's), same push constants (VK_NULL_HANDLE: not possible)
VkPipelineLayout extLayout(VkDevice dev, VkPipelineLayout game) {
    PipeLayoutInfo pli;
    {
        std::lock_guard lk{g.core.mu};
        auto it{g.core.pipeLayouts.find(game)};
        if (it == g.core.pipeLayouts.end()) return VK_NULL_HANDLE;
        pli = it->second;
    }
    const VkDescriptorSetLayout heap{g.core.heapLayout.load()};
    if (pli.sets.size() > 5 || !heap || !g.core.set6Layout || !g.core.emptyLayout) return VK_NULL_HANDLE;
    std::lock_guard l{g.fwdMu};
    if (auto it{g.fwdLayouts.find(game)}; it != g.fwdLayouts.end()) return it->second;
    std::vector<VkDescriptorSetLayout> sets{pli.sets};
    for (VkDescriptorSetLayout& s : sets) if (!s) s = g.core.emptyLayout;
    while (sets.size() < 5) sets.push_back(g.core.emptyLayout);
    sets.push_back(heap);
    sets.push_back(g.core.set6Layout);
    VkPipelineLayoutCreateInfo ci{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, uint32_t(sets.size()), sets.data(), uint32_t(pli.push.size()), pli.push.data() };
    VkPipelineLayout out{};
    if (g.next.CreatePipelineLayout(dev, &ci, nullptr, &out) != VK_SUCCESS) return VK_NULL_HANDLE;
    g.fwdLayouts[game] = out;
    g.fwdLayoutsAll.push_back(out);
    return out;
}
VkShaderModule fwdModule(VkDevice dev, const std::string& file) {
    std::vector<uint32_t> w;
    {
        std::lock_guard l{g.fwdMu};
        auto it{g.fwdSpv.find(file)};
        if (it == g.fwdSpv.end()) {
            std::vector<uint32_t> v;
            if (!readSpv(g.host.libDir + "fwd/" + file, v)) { log("rt core: forward shader fwd/%s unreadable", file.c_str()); v.clear(); }
            it = g.fwdSpv.emplace(file, std::move(v)).first;
        }
        w = it->second;
    }
    if (w.empty()) return VK_NULL_HANDLE;
    VkShaderModuleCreateInfo mi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, w.size() * 4, w.data() };
    VkShaderModule m{};
    return g.next.CreateShaderModule(dev, &mi, nullptr, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
}
constexpr uint32_t kGfxPending{0xFEu};   // GfxSub::kind of a game pipeline whose replacement is being compiled
std::atomic<bool> gExiting{false};        // (the process is exiting: workers touch nothing after their compile)

// the game's SPIR-V of a module seen at creation (CreateShaderModule saves every module under its hash)
VkShaderModule gameModule(VkDevice dev, uint64_t hash) {
    char fn[32];
    std::snprintf(fn, sizeof fn, "/%016llx.spv", static_cast<unsigned long long>(hash));
    std::vector<uint32_t> w;
    if (!hash || !readSpv(g.core.spvDir + fn, w) || fnv(w.data(), w.size() * 4) != hash) return VK_NULL_HANDLE;   // (the file is the module it is named after)
    VkShaderModuleCreateInfo mi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, w.size() * 4, w.data() };
    VkShaderModule m{};
    return g.next.CreateShaderModule(dev, &mi, nullptr, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
}
// a replacement: the game's create info (or a copy of it) with Z12RAYS's fragment shader, and for particles its vertex shader;
// `spv` (copies only): every other stage's module made from the game's SPIR-V instead of the game's handle
VkPipeline createFwd(VkDevice dev, const VkGraphicsPipelineCreateInfo& ci, VkPipelineLayout lay, const std::string& fsFile, const std::string& vsFile,
                     const std::vector<uint64_t>* spv, VkPipelineCache cache, const VkAllocationCallbacks* a, const char** why) {
    const auto t0{std::chrono::steady_clock::now()};
    std::vector<VkShaderModule> made;
    std::vector<VkPipelineShaderStageCreateInfo> st(ci.pStages, ci.pStages + ci.stageCount);
    VkPipeline rp{};
    *why = nullptr;
    const VkShaderModule fm{fwdModule(dev, fsFile)}, vm{vsFile.empty() ? VK_NULL_HANDLE : fwdModule(dev, vsFile)};
    if (fm) made.push_back(fm);
    if (vm) made.push_back(vm);
    if (!fm) *why = "fragment module";
    else if (!vsFile.empty() && !vm) *why = "vertex module";
    for (size_t k = 0; k < st.size() && !*why; k++) {
        if (st[k].stage == VK_SHADER_STAGE_FRAGMENT_BIT) { st[k].module = fm; st[k].pName = "main"; }
        else if (st[k].stage == VK_SHADER_STAGE_VERTEX_BIT && vm) { st[k].module = vm; st[k].pName = "main"; }
        else if (spv) {
            if (const VkShaderModule m{gameModule(dev, (*spv)[k])}) { made.push_back(m); st[k].module = m; }
            else *why = "the game's SPIR-V of a stage";
        }
    }
    if (!*why) {
        VkGraphicsPipelineCreateInfo c{ci};
        c.pStages = st.data();
        c.layout = lay;
        c.flags &= ~VkPipelineCreateFlags(VK_PIPELINE_CREATE_DERIVATIVE_BIT | VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT);
        c.basePipelineHandle = VK_NULL_HANDLE; c.basePipelineIndex = -1;
        if (g.next.CreateGraphicsPipelines(dev, cache, 1, &c, a, &rp) != VK_SUCCESS) { rp = VK_NULL_HANDLE; *why = "pipeline creation"; }
    }
    for (VkShaderModule m : made) g.next.DestroyShaderModule(dev, m, nullptr);
    g.core.gfxCreateUs.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()));
    return rp;
}
// gfxSubs entries set (copy on write; under gfxMu)
void setGfxSubs(const std::vector<std::pair<VkPipeline, GfxSub>>& made) {
    if (made.empty()) return;
    {
        std::lock_guard l{g.core.gfxMu};
        auto m{g.core.gfxSubs ? std::make_shared<std::unordered_map<VkPipeline, GfxSub>>(*g.core.gfxSubs) : std::make_shared<std::unordered_map<VkPipeline, GfxSub>>()};
        for (auto& [gp, sub] : made) (*m)[gp] = sub;
        g.core.gfxSubs = std::move(m);
    }
    g.core.gfxVersion.fetch_add(1, std::memory_order_release);
}
void countFwd(uint32_t real) {
    if (!real) return;
    const uint32_t total{g.core.gfxCreated.fetch_add(real) + real};
    if (total / 25 != (total - real) / 25 || total <= real) {
        uint32_t queued;
        { std::lock_guard l{g.fwdQMu}; queued = uint32_t(g.fwdJobs.size()) + g.fwdRunning; }
        log("rt core: %u forward replacement pipelines (%u failed, %u compiling), %.1f ms creating them", total, g.core.gfxFailed.load(), queued,
            double(g.core.gfxCreateUs.load()) / 1000.0);
    }
}
void releasePass(VkDevice dev, VkRenderPass rp) {   // (under fwdQMu)
    if (!rp) return;
    auto it{g.fwdPassRefs.find(rp)};
    if (it == g.fwdPassRefs.end() || --it->second) return;
    g.fwdPassRefs.erase(it);
    for (size_t i = 0; i < g.fwdPassDead.size(); i++)
        if (g.fwdPassDead[i].first == rp) {
            g.next.DestroyRenderPass(dev, rp, g.fwdPassDead[i].second);
            g.fwdPassDead.erase(g.fwdPassDead.begin() + ptrdiff_t(i));
            break;
        }
}
void fwdWorker() {
    plat::lowerThreadPriority();
    for (;;) {
        State::FwdJob j;
        {
            std::unique_lock l{g.fwdQMu};
            g.fwdQCv.wait(l, [] { return g.fwdStop || !g.fwdJobs.empty(); });
            if (g.fwdStop) return;
            j = std::move(g.fwdJobs.front());
            g.fwdJobs.pop_front();
            g.fwdRunning++;
        }
        const char* why{};
        VkPipeline rp{createFwd(j.dev, j.ci->info, j.layout, j.fsFile, j.vsFile, &j.spv, g.fwdCache, nullptr, &why)};
        if (gExiting.load()) return;
        bool kept{false};
        {
            std::lock_guard l{g.fwdQMu};
            g.fwdRunning--;
            releasePass(j.dev, j.ci->info.renderPass);
            auto it{g.fwdPending.find(j.game)};
            kept = it != g.fwdPending.end() && it->second == j.id;
            if (kept) {
                g.fwdPending.erase(it);
                // the game's pipeline is still alive (its destroy takes fwdQMu first): the entry is set before it can go
                setGfxSubs({ { j.game, rp ? GfxSub{ rp, j.layout, j.kind } : GfxSub{ VK_NULL_HANDLE, VK_NULL_HANDLE, 0xFFu } } });
            }
        }
        if (!rp) {
            if (g.core.gfxFailed.fetch_add(1) < 8) log("rt core: forward shader %016llx: no replacement (%s)", static_cast<unsigned long long>(j.fs), why ? why : "?");
        } else if (!kept) g.next.DestroyPipeline(j.dev, rp, nullptr);   // (the game destroyed its pipeline meanwhile)
        else countFwd(1);
        bool drained;
        { std::lock_guard l{g.fwdQMu}; drained = g.fwdJobs.empty() && g.fwdRunning == 0; }
        if (drained)   // (the queue ran dry: every replacement asked for so far is made)
            log("rt core: forward replacement pipelines all compiled: %u (%u failed), %.1f ms creating them", g.core.gfxCreated.load(),
                g.core.gfxFailed.load(), double(g.core.gfxCreateUs.load()) / 1000.0);
    }
}
void stopFwdWorkers(VkDevice dev) {
    {
        std::lock_guard l{g.fwdQMu};
        g.fwdStop = true;
    }
    g.fwdQCv.notify_all();
    for (auto& th : g.fwdWorkers) if (th.joinable()) th.join();
    g.fwdWorkers.clear();
    std::lock_guard l{g.fwdQMu};
    for (auto& j : g.fwdJobs) releasePass(dev, j.ci->info.renderPass);
    g.fwdJobs.clear();
    g.fwdPending.clear();
    for (auto& [rp, a] : g.fwdPassDead) g.next.DestroyRenderPass(dev, rp, a);
    g.fwdPassDead.clear();
    g.fwdPassRefs.clear();
    g.fwdStop = false;
}
// replacements for the listed game pipelines just created (inside the game's call: its create infos are still valid): queued
// for the workers where the create info can be copied, made here otherwise
void makeGfxSubs(VkDevice dev, VkPipelineCache cache, uint32_t n, const VkGraphicsPipelineCreateInfo* ci, const VkPipeline* p, const VkAllocationCallbacks* a) {
    std::vector<std::pair<VkPipeline, GfxSub>> made;
    std::vector<State::FwdJob> jobs;
    uint32_t real{0};
    for (uint32_t i = 0; i < n; i++) {
        if (!p[i]) continue;
        uint64_t vs{0}, fs{0};
        bool reader{false};
        std::vector<uint64_t> spv(ci[i].stageCount);
        {
            std::lock_guard lk{g.core.mu};
            auto pi{g.core.pipes.find(p[i])};
            if (pi == g.core.pipes.end()) continue;
            vs = pi->second.vs; fs = pi->second.fs;
            reader = fs && g.shadowReaders.count(fs);
            for (uint32_t k = 0; k < ci[i].stageCount; k++) spv[k] = stageHash(ci[i].pStages[k]);
        }
        auto fe{g.fwdFs.find(fs)};
        if (fe == g.fwdFs.end()) {   // a shadow-map reader Z12RAYS has no shader for (a material compiled after tools/build-kernels.py ran)
            if (reader) {
                made.push_back({ p[i], GfxSub{ VK_NULL_HANDLE, VK_NULL_HANDLE, 0xFFu } });
                if (g.core.gfxFailed.fetch_add(1) < 8) log("rt core: shadow-map reader %016llx without a forward shader (run tools/build-kernels.py again)", static_cast<unsigned long long>(fs));
            }
            continue;
        }
        const bool needVs{fe->second.kind == 2};   // particles: the vertex stage traces, the fragment stage skips the shadow map
        auto ve{g.fwdVs.find(vs)};
        if (needVs && ve == g.fwdVs.end()) { g.core.gfxFailed.fetch_add(1); continue; }
        const std::string vsFile{needVs ? ve->second : std::string{}};
        bool library{(ci[i].flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) != 0};
        for (auto* q{static_cast<const VkBaseInStructure*>(ci[i].pNext)}; q; q = q->pNext)
            if (q->sType == VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR || q->sType == VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT
                || q->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR) library = true;
        const VkPipelineLayout lay{library ? VK_NULL_HANDLE : extLayout(dev, ci[i].layout)};
        if (!lay) {
            if (g.core.gfxFailed.fetch_add(1) < 8)
                log("rt core: forward shader %016llx: no replacement (%s)", static_cast<unsigned long long>(fs), library ? "pipeline library / flags2" : "layout (more than 5 game sets, or no bindless layout)");
            continue;
        }
        auto cp{std::make_unique<GraphicsPipelineCopy>()};
        const bool async{cp->copy(ci[i]) && std::all_of(spv.begin(), spv.end(), [](uint64_t h) { return h != 0; })};
        if (async) {
            State::FwdJob j;
            j.dev = dev; j.game = p[i]; j.fs = fs; j.kind = fe->second.kind; j.layout = lay;
            j.fsFile = fe->second.file; j.vsFile = vsFile; j.spv = std::move(spv); j.ci = std::move(cp);
            jobs.push_back(std::move(j));
            made.push_back({ p[i], GfxSub{ VK_NULL_HANDLE, VK_NULL_HANDLE, kGfxPending } });
            continue;
        }
        const char* why{};
        const VkPipeline rp{createFwd(dev, ci[i], lay, fe->second.file, vsFile, nullptr, g.fwdCache ? g.fwdCache : cache, a, &why)};
        if (!rp) {
            if (g.core.gfxFailed.fetch_add(1) < 8) log("rt core: forward shader %016llx: no replacement (%s)", static_cast<unsigned long long>(fs), why ? why : "?");
            continue;
        }
        made.push_back({ p[i], GfxSub{ rp, lay, fe->second.kind } });
        real++;
    }
    if (!jobs.empty()) {
        std::lock_guard l{g.fwdQMu};
        if (g.fwdWorkers.empty()) {
            static const bool atExit{std::atexit([] { gExiting.store(true); }) == 0};   // (workers touch nothing once the process exits)
            (void)atExit;
            const uint32_t hw{std::max(2u, std::thread::hardware_concurrency())};
            for (uint32_t k = 0; k < std::clamp(hw / 3, 1u, 8u); k++) g.fwdWorkers.emplace_back(fwdWorker);
        }
        for (auto& j : jobs) {
            j.id = g.fwdNextId++;
            if (const VkRenderPass rp{j.ci->info.renderPass}) g.fwdPassRefs[rp]++;
            g.fwdPending[j.game] = j.id;
            g.fwdJobs.push_back(std::move(j));
        }
        setGfxSubs(made);   // (inside fwdQMu: a job that finishes first finds its pending entry set)
    } else setGfxSubs(made);
    if (!jobs.empty()) g.fwdQCv.notify_all();
    countFwd(real);
}
// the replacement of a game pipeline (bind time: a thread-local snapshot of the map, refreshed when it changes)
const GfxSub* gfxFind(VkPipeline p) {
    thread_local std::shared_ptr<const std::unordered_map<VkPipeline, GfxSub>> m;
    thread_local uint32_t ver{UINT32_MAX};
    const uint32_t cur{g.core.gfxVersion.load(std::memory_order_acquire)};
    if (ver != cur) { std::lock_guard l{g.core.gfxMu}; m = g.core.gfxSubs; ver = cur; }
    if (!m) return nullptr;
    auto it{m->find(p)};
    return it == m->end() ? nullptr : &it->second;
}
State::GfxShard& gfxShard(VkCommandBuffer cb) { return g.gfxShards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.gfxShards.size()]; }
// after the game's descriptor binds: sets 5 and 6 again while a replacement is bound (a game layout that is not compatible
// with the replacement's for the lower sets would disturb them)
void gfxRebind(VkCommandBuffer cb) {
    State::GfxCb s;
    {
        auto& sh{gfxShard(cb)};
        if (!sh.active.load(std::memory_order_relaxed)) return;
        std::lock_guard l{sh.mu};
        auto it{sh.map.find(cb)};
        if (it == sh.map.end() || !it->second.layout) return;
        s = it->second;
    }
    const VkDescriptorSet sets[2]{ s.s5, s.s6 };
    g.next.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s.layout, 5, 2, sets, 0, nullptr);
}
VKAPI_ATTR void VKAPI_CALL DestroyPipeline(VkDevice dev, VkPipeline p, const VkAllocationCallbacks* a) {
    VkPipeline rp{VK_NULL_HANDLE};
    if (p && g.core.gfxVersion.load(std::memory_order_relaxed)) {
        { std::lock_guard l{g.fwdQMu}; g.fwdPending.erase(p); }   // (first: a replacement still compiling is dropped when done)
        std::lock_guard l{g.core.gfxMu};
        if (g.core.gfxSubs && g.core.gfxSubs->count(p)) {
            auto m{std::make_shared<std::unordered_map<VkPipeline, GfxSub>>(*g.core.gfxSubs)};
            rp = (*m)[p].pipe;
            m->erase(p);
            g.core.gfxSubs = std::move(m);
            g.core.gfxVersion.fetch_add(1, std::memory_order_release);
        }
    }
    if (rp) g.next.DestroyPipeline(dev, rp, nullptr);   // (used only where the game's was: in the same command buffers)
    if (p) {   // forget it: the driver may hand its handle to an unrelated pipeline later, which must not inherit a substitution
        std::lock_guard lk{g.core.mu};
        g.core.subs.erase(p);
        g.core.pipes.erase(p);
    }
    g.next.DestroyPipeline(dev, p, a);
}

// the game's set layouts outlive its destroy call: Z12RAYS builds pipeline layouts from the handles it recorded (late: the module's
// kernels start minutes into a game), and the spec lets an app destroy a set layout as soon as its pipeline layout exists
VKAPI_ATTR void VKAPI_CALL DestroyDescriptorSetLayout(VkDevice dev, VkDescriptorSetLayout l, const VkAllocationCallbacks* a) {
    if (l) {
        std::lock_guard lk{g.core.mu};
        if (g.core.layouts.count(l)) { g.deadSetLayouts.push_back({ l, a }); return; }
    }
    g.next.DestroyDescriptorSetLayout(dev, l, a);
}

// a render pass a queued replacement was copied with outlives the game's destroy until that job is done
VKAPI_ATTR void VKAPI_CALL DestroyRenderPass(VkDevice dev, VkRenderPass rp, const VkAllocationCallbacks* a) {
    if (rp) {
        std::lock_guard l{g.fwdQMu};
        if (g.fwdPassRefs.count(rp)) { g.fwdPassDead.push_back({ rp, a }); return; }
    }
    g.next.DestroyRenderPass(dev, rp, a);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateGraphicsPipelines(VkDevice dev, VkPipelineCache c, uint32_t n, const VkGraphicsPipelineCreateInfo* ci,
                                                       const VkAllocationCallbacks* a, VkPipeline* p) {
    const VkResult r{g.next.CreateGraphicsPipelines(dev, c, n, ci, a, p)};
    if (r == VK_SUCCESS || r == VK_PIPELINE_COMPILE_REQUIRED) {
        std::lock_guard lk{g.core.mu};
        for (uint32_t i = 0; i < n; i++) {
            if (!p[i]) continue;
            PipeInfo pi{ VK_PIPELINE_BIND_POINT_GRAPHICS, ci[i].layout };
            if (const auto* vi{ci[i].pVertexInputState}) {
                for (uint32_t k = 0; k < vi->vertexAttributeDescriptionCount; k++) {
                    const auto& a2{vi->pVertexAttributeDescriptions[k]};
                    pi.attrs.push_back({ a2.location, a2.binding, a2.format, a2.offset });
                }
                for (uint32_t k = 0; k < vi->vertexBindingDescriptionCount; k++) {
                    const auto& b2{vi->pVertexBindingDescriptions[k]};
                    pi.vbinds.push_back({ b2.binding, b2.stride, b2.inputRate });
                }
            }
            for (uint32_t k = 0; k < ci[i].stageCount; k++) {
                if (ci[i].pStages[k].stage == VK_SHADER_STAGE_VERTEX_BIT) pi.vs = stageHash(ci[i].pStages[k]);
                if (ci[i].pStages[k].stage == VK_SHADER_STAGE_FRAGMENT_BIT) pi.fs = stageHash(ci[i].pStages[k]);
            }
            g.core.pipes[p[i]] = pi;
        }
        g.core.pipesCreated.fetch_add(n, std::memory_order_relaxed);
    }
    if ((r == VK_SUCCESS || r == VK_PIPELINE_COMPILE_REQUIRED) && !g.fwdFs.empty() && g.core.d && g.core.d->rtPrep) makeGfxSubs(dev, c, n, ci, p, a);
    return r;
}
VKAPI_ATTR VkResult VKAPI_CALL CreateComputePipelines(VkDevice dev, VkPipelineCache c, uint32_t n, const VkComputePipelineCreateInfo* ci,
                                                      const VkAllocationCallbacks* a, VkPipeline* p) {
    const VkResult r{g.next.CreateComputePipelines(dev, c, n, ci, a, p)};
    if (r == VK_SUCCESS || r == VK_PIPELINE_COMPILE_REQUIRED) {
        std::lock_guard lk{g.core.mu};
        for (uint32_t i = 0; i < n; i++)
            if (p[i]) g.core.pipes[p[i]] = { VK_PIPELINE_BIND_POINT_COMPUTE, ci[i].layout, 0, 0, stageHash(ci[i].stage) };
        g.core.pipesCreated.fetch_add(n, std::memory_order_relaxed);
    }
    return r;
}

// ---------------------------------------------------------------- command capture (only while recording)
bool rec() { return g.core.recording.load(std::memory_order_relaxed); }
bool skipping() { return g.core.skipImage.load(std::memory_order_relaxed) != VK_NULL_HANDLE || g.core.trackImage.load(std::memory_order_relaxed) != VK_NULL_HANDLE
    || g.core.depthSkipOn.load(std::memory_order_relaxed); }

// a render pass's attachment views: into Core::skipImage (skip = 0) and/or Core::trackImage (track = its layer); -1: no
struct PassKind { int skip{-1}, track{-1}; bool dskip{false}; };
PassKind passKindOf(const VkImageView* v, uint32_t n) {
    PassKind k;
    const VkImage si{g.core.skipImage.load(std::memory_order_relaxed)}, ti{g.core.trackImage.load(std::memory_order_relaxed)};
    const bool ds{g.core.depthSkipOn.load(std::memory_order_relaxed)};
    if (!si && !ti && !ds) return k;
    std::array<VkImage, 4> dsi{};
    if (ds) for (size_t i = 0; i < dsi.size(); i++) dsi[i] = g.core.depthSkip[i].load(std::memory_order_relaxed);
    std::lock_guard l{g.core.mu};
    for (uint32_t i = 0; i < n; i++) {
        if (!v[i]) continue;
        auto it{g.core.views.find(v[i])};
        if (it == g.core.views.end()) continue;
        if (ds) for (VkImage d : dsi) if (d && it->second.image == d) k.dskip = true;
        if (si && it->second.image == si) k.skip = 0;
        if (ti && it->second.image == ti && it->second.layers == 1) k.track = int(std::min<uint32_t>(it->second.baseLayer, 7));   // (one face's view)
    }
    return k;
}
PassKind passKindOfFramebuffer(VkFramebuffer fb, const void* beginNext) {
    if (!skipping() || !fb) return {};
    for (auto* p{static_cast<const VkBaseInStructure*>(beginNext)}; p; p = p->pNext)   // imageless framebuffer: views at begin
        if (p->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO) {
            const auto* ab{reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(p)};
            return passKindOf(ab->pAttachments, ab->attachmentCount);
        }
    std::vector<VkImageView> views;
    { std::lock_guard l{g.core.mu}; auto it{g.core.framebuffers.find(fb)}; if (it == g.core.framebuffers.end()) return {}; views = it->second; }
    return passKindOf(views.data(), uint32_t(views.size()));
}
void setSkip(VkCommandBuffer cb, PassKind k) {
    if (rec() && g.core.camHintMask.load(std::memory_order_relaxed)) {   // (a new render pass: its first draw left out is a camera hint
        auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]};   // afresh, a depth pass's and a colour pass's apart)
        std::lock_guard l{sh_.mu}; sh_.map[cb].hintKey = 0;
    }
    if (!skipping() && k.skip < 0 && k.track < 0 && !k.dskip) return;
    auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]};
    { std::lock_guard l{sh_.mu}; CbState& st{sh_.map[cb]}; st.skipLayer = int8_t(k.skip); st.trackLayer = int8_t(k.track); st.dskip = k.dskip; if (k.skip >= 0 || k.track >= 0) st.haveFirst = false; }
    if (k.dskip) g.core.depthSkippedPasses.fetch_add(1, std::memory_order_relaxed);
    if (k.skip >= 0) g.core.skippedPasses.fetch_add(1, std::memory_order_relaxed);   // (a face scene pass: candidates pile up until its copy)
    if (k.track >= 0) {   // the copy into a cube layer: the pending candidates are that layer's
        g.core.skipLayers.fetch_or(1u << k.track);
        g.core.trackedPasses.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard l{g.core.layerMu};
        for (uint32_t i = 0; i < g.core.pendingN; i++) g.core.layerDraw[k.track][i] = g.core.pendingDraw[i];
        g.core.layerDrawN[k.track] = g.core.pendingN;
        g.core.pendingN = 0;
        reinterpret_cast<std::atomic<uint64_t>&>(g.core.layerDrawFrame[k.track]).store(g.core.frame, std::memory_order_relaxed);
    }
}
// primary draws of a skipped pass dropped: pipelines the module named (all when it named none)
bool skipPipe(VkPipeline p) {
    thread_local std::shared_ptr<const std::unordered_set<VkPipeline>> set;
    thread_local uint32_t ver{UINT32_MAX};
    const uint32_t cur{g.core.skipPipesVersion.load(std::memory_order_acquire)};
    if (ver != cur) { std::lock_guard l{g.core.skipPipesMu}; set = g.core.skipPipes; ver = cur; }
    return !set || set->count(p) != 0;
}
void setSkipPipes(const VkPipeline* p, size_t n) {
    std::shared_ptr<const std::unordered_set<VkPipeline>> m;
    if (n) m = std::make_shared<const std::unordered_set<VkPipeline>>(p, p + n);
    { std::lock_guard l{g.core.skipPipesMu}; g.core.skipPipes = std::move(m); }
    g.core.skipPipesVersion.fetch_add(1, std::memory_order_release);
}

VKAPI_ATTR VkResult VKAPI_CALL CreateFramebuffer(VkDevice dev, const VkFramebufferCreateInfo* ci, const VkAllocationCallbacks* a, VkFramebuffer* fb) {
    const VkResult r{g.next.CreateFramebuffer(dev, ci, a, fb)};
    if (r == VK_SUCCESS && !(ci->flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT)) {
        std::lock_guard l{g.core.mu};
        g.core.framebuffers[*fb].assign(ci->pAttachments, ci->pAttachments + ci->attachmentCount);
    }
    return r;
}
VKAPI_ATTR void VKAPI_CALL DestroyFramebuffer(VkDevice dev, VkFramebuffer fb, const VkAllocationCallbacks* a) {
    if (fb) { std::lock_guard l{g.core.mu}; g.core.framebuffers.erase(fb); }
    g.next.DestroyFramebuffer(dev, fb, a);
}
VKAPI_ATTR void VKAPI_CALL CmdBeginRendering(VkCommandBuffer cb, const VkRenderingInfo* ri) {
    if (skipping()) {
        std::array<VkImageView, 10> v{};
        uint32_t n{0};
        for (uint32_t i = 0; i < ri->colorAttachmentCount && n < 8; i++) v[n++] = ri->pColorAttachments[i].imageView;
        if (ri->pDepthAttachment) v[n++] = ri->pDepthAttachment->imageView;      // (shadow maps: depth only)
        if (ri->pStencilAttachment) v[n++] = ri->pStencilAttachment->imageView;
        setSkip(cb, passKindOf(v.data(), n));
    } else setSkip(cb, {});
    g.next.CmdBeginRendering(cb, ri);
}
VKAPI_ATTR void VKAPI_CALL CmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, VkSubpassContents sc) {
    setSkip(cb, passKindOfFramebuffer(bi->framebuffer, bi->pNext));
    g.next.CmdBeginRenderPass(cb, bi, sc);
}
VKAPI_ATTR void VKAPI_CALL CmdBeginRenderPass2(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, const VkSubpassBeginInfo* sbi) {
    setSkip(cb, passKindOfFramebuffer(bi->framebuffer, bi->pNext));
    g.next.CmdBeginRenderPass2(cb, bi, sbi);
}

// the first draw of a skipped (pending candidate) or tracked pass (that layer's last candidate), for the module
void noteFirst(CbState& s, Draw::Kind k, Draw* keep, int* where) {
    if (s.haveFirst || !s.pipe) return;
    if (!s.snap) s.snap = std::make_shared<const std::array<BoundSet, 8>>(s.sets);
    keep->kind = k; keep->pipe = s.pipe; keep->sets = s.snap; keep->push = s.push;
    *where = s.skipLayer >= 0 ? 8 : s.trackLayer >= 0 ? s.trackLayer : (s.skipLayer < 0 && s.trackLayer < 0 ? 9 : -1);
    s.haveFirst = true;
    if (*where == 9) { s.first = *keep; *where = -1; }   // (any other command buffer: its first draw, for a secondary executed in a skipped pass)
}
void storeFirst(const Draw& d, int where) {
    if (where < 0) return;
    std::lock_guard l{g.core.layerMu};
    if (where == 8) { if (g.core.pendingN < 4) g.core.pendingDraw[g.core.pendingN++] = d; return; }
    if (where < 8 && g.core.layerDrawN[where] < 6) g.core.layerDraw[where][g.core.layerDrawN[where]++] = d;
}

VKAPI_ATTR VkResult VKAPI_CALL BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi) {
    if (rec() || skipping()) {
        PassKind k;   // a secondary continuing a render pass into the skipped image
        if (skipping() && bi && (bi->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) && bi->pInheritanceInfo)
            k = passKindOfFramebuffer(bi->pInheritanceInfo->framebuffer, nullptr);
        auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu}; sh_.map[cb] = {};
        sh_.map[cb].seq = g.cbSeq.fetch_add(1, std::memory_order_relaxed);
        sh_.map[cb].skipLayer = int8_t(k.skip); sh_.map[cb].trackLayer = int8_t(k.track); sh_.map[cb].dskip = k.dskip;
    }
    if (g.core.gfxCreated.load(std::memory_order_relaxed)) {   // (forward-shader substitution state too)
        auto& sh{gfxShard(cb)};
        if (sh.active.load(std::memory_order_relaxed)) {
            std::lock_guard l{sh.mu};
            if (auto it{sh.map.find(cb)}; it != sh.map.end()) { if (it->second.layout) sh.active.fetch_sub(1, std::memory_order_relaxed); sh.map.erase(it); }
        }
    }
    {   // a new recording: no substitution carries over (also when substitutions were just turned off)
        std::lock_guard l{g.csMu};
        if (g.core.anySubs.load(std::memory_order_relaxed)) g.cs[cb] = {};
        else if (auto it{g.cs.find(cb)}; it != g.cs.end()) g.cs.erase(it);
    }
    return g.next.BeginCommandBuffer(cb, bi);
}
void restoreCompute(VkCommandBuffer cb, const ComputeState& s) {
    // descriptor sets with the layouts they were bound with, then push constants
    for (uint32_t i = 0; i < 8; i++)
        if (s.sets[i] && s.setLayout[i])
            g.next.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, s.setLayout[i], i, 1, &s.sets[i], uint32_t(s.dyn[i].size()), s.dyn[i].data());
    if (s.pushLayout && s.pushLo < s.pushHi)
        g.next.CmdPushConstants(cb, s.pushLayout, s.pushStages, s.pushLo, s.pushHi - s.pushLo, s.push.data() + s.pushLo);
}

// dynamic descriptors per set index of a pipeline layout, without the core mutex after a thread's first use of it
std::array<uint8_t, 8> dynPerSet(VkPipelineLayout layout) {
    thread_local std::unordered_map<VkPipelineLayout, std::array<uint8_t, 8>> cache;
    thread_local uint32_t gen{UINT32_MAX};
    const uint32_t cur{g.layoutGen.load(std::memory_order_relaxed)};
    if (gen != cur) { cache.clear(); gen = cur; }
    if (auto it{cache.find(layout)}; it != cache.end()) return it->second;
    std::array<uint8_t, 8> d{};
    {
        std::lock_guard lk{g.core.mu};
        if (auto it{g.core.pipeLayouts.find(layout)}; it != g.core.pipeLayouts.end()) d = it->second.dyn;
    }
    cache.emplace(layout, d);
    return d;
}
// set layouts per set index of a pipeline layout (same caching as dynPerSet)
std::array<VkDescriptorSetLayout, 8> layoutSets(VkPipelineLayout layout) {
    thread_local std::unordered_map<VkPipelineLayout, std::array<VkDescriptorSetLayout, 8>> cache;
    thread_local uint32_t gen{UINT32_MAX};
    const uint32_t cur{g.layoutGen.load(std::memory_order_relaxed)};
    if (gen != cur) { cache.clear(); gen = cur; }
    if (auto it{cache.find(layout)}; it != cache.end()) return it->second;
    std::array<VkDescriptorSetLayout, 8> d{};
    {
        std::lock_guard lk{g.core.mu};
        if (auto it{g.core.pipeLayouts.find(layout)}; it != g.core.pipeLayouts.end())
            for (size_t i = 0; i < it->second.sets.size() && i < 8; i++) d[i] = it->second.sets[i];
    }
    cache.emplace(layout, d);
    return d;
}
// capture filter: record this graphics pipeline's draws?
bool captureFor(VkPipeline p) {
    if (g.core.captureAll.load(std::memory_order_relaxed)) return true;
    thread_local std::shared_ptr<const std::unordered_map<VkPipeline, uint8_t>> cls;
    thread_local uint32_t ver{UINT32_MAX};
    const uint32_t cur{g.core.classVersion.load(std::memory_order_acquire)};
    if (ver != cur) { std::lock_guard l{g.core.classMu}; cls = g.core.captureClass; ver = cur; }
    if (!cls) return true;
    auto it{cls->find(p)};
    return it == cls->end() || it->second != 2;
}

VKAPI_ATTR void VKAPI_CALL CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) {
    if (rec() && bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {
        const bool cap{captureFor(p)};
        auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu};
        CbState& st{sh_.map[cb]}; st.pipe = p; st.capture = cap;
    }
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS && g.core.gfxVersion.load(std::memory_order_relaxed)) {   // forward-shader substitution
        const uint32_t en{g.core.gfxEnable.load(std::memory_order_relaxed)};
        State::GfxCb st;
        const GfxSub* gs{gfxFind(p)};
        if (gs && !gs->pipe) g.core.gfxOrphanBinds.fetch_add(1, std::memory_order_relaxed);   // (a shadow-map reader without a replacement, or one compiling)
        else if (gs && !(en & (1u << gs->kind))) g.core.gfxSkips.fetch_add(1, std::memory_order_relaxed);
        else if (gs) {
            const GfxSet6Fn fn{g.core.gfxSet6.load()};
            st.s6 = fn ? fn(&g.host, cb, gs->kind) : VK_NULL_HANDLE;
            const VkDescriptorSetLayout heap{g.core.heapLayout.load(std::memory_order_relaxed)};
            st.s5 = g.core.watchLayout.load(std::memory_order_relaxed) == heap ? g.core.watchSet.load(std::memory_order_relaxed) : VK_NULL_HANDLE;
            if (!st.s5) st.s5 = g.core.gfxSet5.load(std::memory_order_relaxed);
            if (st.s5 && st.s6) {
                st.layout = gs->layout;
                g.next.CmdBindPipeline(cb, bp, gs->pipe);
                const VkDescriptorSet sets[2]{ st.s5, st.s6 };
                g.next.CmdBindDescriptorSets(cb, bp, gs->layout, 5, 2, sets, 0, nullptr);
                g.core.gfxBinds.fetch_add(1, std::memory_order_relaxed);
            } else g.core.gfxSkips.fetch_add(1, std::memory_order_relaxed);
        }
        if (auto& sh{gfxShard(cb)}; st.layout || sh.active.load(std::memory_order_relaxed)) {
            std::lock_guard l{sh.mu};
            State::GfxCb& e{sh.map[cb]};
            if (!e.layout && st.layout) sh.active.fetch_add(1, std::memory_order_relaxed);
            if (e.layout && !st.layout) sh.active.fetch_sub(1, std::memory_order_relaxed);
            e = st;
        }
        if (st.layout) return;
    }
    if (bp == VK_PIPELINE_BIND_POINT_COMPUTE && !g.core.anySubs.load(std::memory_order_relaxed)) {
        // substitutions off: a command buffer that substituted earlier in its recording must not keep that state
        std::lock_guard l{g.csMu};
        if (auto it{g.cs.find(cb)}; it != g.cs.end()) { it->second.active = nullptr; it->second.observe = nullptr; it->second.pipe = p; }
    }
    if (bp == VK_PIPELINE_BIND_POINT_COMPUTE && g.core.anySubs.load(std::memory_order_relaxed)) {
        Substitute sub;
        bool found{false};
        {
            std::lock_guard lk{g.core.mu};
            auto it{g.core.subs.find(p)};
            if (it != g.core.subs.end()) { sub = it->second; found = true; }
        }
        ComputeState snapshot;
        {
            std::lock_guard l{g.csMu};
            ComputeState& s{g.cs[cb]};
            s.pipe = p;
            s.active = nullptr;
            s.observe = found ? sub.atDispatch : nullptr;   // (replaced pipelines too: the module sees the game's bound sets)
            s.observeRecords = found && sub.atDispatchRecords;
            if (found && !s.pushedDescriptors) { snapshot = s; snapshot.active = &snapshot.activeCopy; }
        }
        if (found && snapshot.active) {
            if (sub.before) { sub.before(&g.host, cb); restoreCompute(cb, snapshot); }
            if (sub.enabled && sub.pipe) {
                { std::lock_guard l{g.csMu}; ComputeState& s{g.cs[cb]}; s.activeCopy = sub; s.active = &s.activeCopy; }
                g.next.CmdBindPipeline(cb, bp, sub.pipe);
                std::lock_guard lk{g.core.mu};
                g.core.substitutions++;
                return;
            }
        }
    }
    g.next.CmdBindPipeline(cb, bp, p);
}

// returns the substitute's after-dispatch callback when this command buffer dispatches with a replacement
void (*bindExtra(VkCommandBuffer cb))(Host*, VkCommandBuffer) {
    Substitute sub;
    {
        std::lock_guard l{g.csMu};
        auto it{g.cs.find(cb)};
        if (it == g.cs.end() || !it->second.active) return nullptr;
        sub = *it->second.active;
    }
    if (!sub.extraSets.empty()) {
        if (const VkDescriptorSetLayout wl{g.core.watchLayout.load(std::memory_order_relaxed)}) {   // the game's current set of the watched layout
            const VkDescriptorSet ws{g.core.watchSet.load(std::memory_order_relaxed)};
            if (ws) {
                std::lock_guard lk{g.core.mu};
                for (VkDescriptorSet& e : sub.extraSets) {
                    if (e == ws) continue;
                    auto si{g.core.sets.find(e)};
                    if (si != g.core.sets.end() && si->second.layout == wl && g.core.sets.count(ws)) { e = ws; g.core.watchSwaps.fetch_add(1, std::memory_order_relaxed); }
                }
            }
        }
        g.next.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, sub.layout, sub.firstExtraSet, uint32_t(sub.extraSets.size()), sub.extraSets.data(), 0, nullptr);
    }
    return sub.after;
}
// an observer of the bound game pipeline sees the dispatch's descriptor sets first
void observeDispatch(VkCommandBuffer cb) {
    if (!g.core.anySubs.load(std::memory_order_relaxed)) return;
    std::array<BoundSet, 8> bs;
    void (*fn)(Host*, VkCommandBuffer, const BoundSet*){};
    bool records{false};
    ComputeState snap;
    {
        std::lock_guard l{g.csMu};
        auto it{g.cs.find(cb)};
        if (it == g.cs.end() || !it->second.observe) return;
        fn = it->second.observe;
        records = it->second.observeRecords;
        if (records && it->second.pushedDescriptors) return;   // (push descriptors cannot be restored after module work)
        if (records) snap = it->second;
        for (uint32_t i = 0; i < 8; i++) { bs[i].set = it->second.sets[i]; bs[i].dyn = it->second.dyn[i]; bs[i].pushed = it->second.pushed[i]; }
    }
    fn(&g.host, cb, bs.data());
    if (records) {   // the module may have bound its own pipeline and sets: the game's (or the replacement's) back
        const VkPipeline p{snap.active ? snap.activeCopy.pipe : snap.pipe};
        if (p) g.next.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p);
        restoreCompute(cb, snap);
    }
}
VKAPI_ATTR void VKAPI_CALL CmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) {
    observeDispatch(cb);
    auto after{bindExtra(cb)};   // whenever this command buffer bound a substituted pipeline (even if substitutions ended since)
    g.next.CmdDispatch(cb, x, y, z);
    if (after) after(&g.host, cb);
}
VKAPI_ATTR void VKAPI_CALL CmdDispatchIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o) {
    observeDispatch(cb);
    auto after{bindExtra(cb)};   // whenever this command buffer bound a substituted pipeline (even if substitutions ended since)
    g.next.CmdDispatchIndirect(cb, b, o);
    if (after) after(&g.host, cb);
}
VKAPI_ATTR void VKAPI_CALL CmdDispatchBase(VkCommandBuffer cb, uint32_t bx, uint32_t by, uint32_t bz, uint32_t x, uint32_t y, uint32_t z) {
    observeDispatch(cb);
    auto after{bindExtra(cb)};   // whenever this command buffer bound a substituted pipeline (even if substitutions ended since)
    g.next.CmdDispatchBase(cb, bx, by, bz, x, y, z);
    if (after) after(&g.host, cb);
}
VKAPI_ATTR void VKAPI_CALL CmdBindDescriptorSetsReal(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t first, uint32_t n,
                                                     const VkDescriptorSet* s, uint32_t nd, const uint32_t* dyn) {
    if (const VkDescriptorSetLayout wl{g.core.watchLayout.load(std::memory_order_relaxed)}) {   // the watched set as the game binds it
        const std::array<VkDescriptorSetLayout, 8> sl{layoutSets(layout)};
        for (uint32_t i = 0; i < n && first + i < 8; i++) if (sl[first + i] == wl && s[i]) g.core.watchSet.store(s[i], std::memory_order_relaxed);
    }
    if (bp == VK_PIPELINE_BIND_POINT_COMPUTE && g.core.anySubs.load(std::memory_order_relaxed)) {
        const std::array<uint8_t, 8> dl{dynPerSet(layout)};
        std::array<uint32_t, 8> perSet{};
        for (uint32_t i = 0; i < n && first + i < 8; i++) perSet[i] = dl[first + i];
        std::lock_guard l{g.csMu};
        ComputeState& st{g.cs[cb]};
        uint32_t k{0};
        for (uint32_t i = 0; i < n && first + i < 8; i++) {
            st.sets[first + i] = s[i]; st.setLayout[first + i] = layout; st.pushed[first + i].reset();
            st.dyn[first + i].assign(dyn + std::min(k, nd), dyn + std::min(k + perSet[i], nd));
            k += perSet[i];
        }
    }
    if (rec() && bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {
        const std::array<uint8_t, 8> dl{dynPerSet(layout)};   // dynamic descriptors per set, in binding order
        std::array<uint32_t, 8> perSet{};
        for (uint32_t i = 0; i < n && first + i < 8; i++) perSet[i] = dl[first + i];
        auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu};
        CbState& st{sh_.map[cb]};
        uint32_t k{0};
        for (uint32_t i = 0; i < n && first + i < 8; i++) {
            st.snap.reset();
            BoundSet& b{st.sets[first + i]};
            b.set = s[i];
            b.pushed.reset();
            b.dyn.assign(dyn + std::min(k, nd), dyn + std::min(k + perSet[i], nd));
            k += perSet[i];
        }
    }
    g.next.CmdBindDescriptorSets(cb, bp, layout, first, n, s, nd, dyn);
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS && g.core.gfxCreated.load(std::memory_order_relaxed) && first < 5) gfxRebind(cb);
}
VKAPI_ATTR void VKAPI_CALL CmdPushDescriptorSetKHR(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout, uint32_t set, uint32_t nw,
                                                   const VkWriteDescriptorSet* w) {
    if (bp == VK_PIPELINE_BIND_POINT_COMPUTE && g.core.anySubs.load(std::memory_order_relaxed)) {
        auto p{std::make_shared<Pushed>()};
        for (uint32_t i = 0; i < nw; i++) applyWrite(p->bufs, p->imgs, w[i]);
        std::lock_guard l{g.csMu};
        ComputeState& cs{g.cs[cb]};
        cs.pushedDescriptors = true;   // can't be restored: no substitution in this command buffer
        if (set < 8) {
            if (cs.pushed[set] && !cs.sets[set]) {   // later pushes add to / replace earlier ones
                for (auto& [k, v] : cs.pushed[set]->bufs) p->bufs.emplace(k, v);
                for (auto& [k, v] : cs.pushed[set]->imgs) p->imgs.emplace(k, v);
            }
            cs.sets[set] = VK_NULL_HANDLE; cs.dyn[set].clear(); cs.pushed[set] = p;
        }
    }
    if (rec() && bp == VK_PIPELINE_BIND_POINT_GRAPHICS && set < 8) {
        auto p{std::make_shared<Pushed>()};
        for (uint32_t i = 0; i < nw; i++) applyWrite(p->bufs, p->imgs, w[i]);
        auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu};
        CbState& cst{sh_.map[cb]};
        cst.snap.reset();
        BoundSet& b{cst.sets[set]};
        if (b.pushed) {   // later pushes add to / replace earlier ones
            for (auto& [k, v] : b.pushed->bufs) p->bufs.emplace(k, v);
            for (auto& [k, v] : b.pushed->imgs) p->imgs.emplace(k, v);
        }
        b.set = VK_NULL_HANDLE; b.dyn.clear(); b.pushed = p;
    }
    g.next.CmdPushDescriptorSetKHR(cb, bp, layout, set, nw, w);
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS && g.core.gfxCreated.load(std::memory_order_relaxed) && set < 5) gfxRebind(cb);
}
VKAPI_ATTR void VKAPI_CALL CmdPushDescriptorSetWithTemplateKHR(VkCommandBuffer cb, VkDescriptorUpdateTemplate t, VkPipelineLayout layout, uint32_t set,
                                                               const void* data) {
    if (rec() && set < 8) {
        auto p{std::make_shared<Pushed>()};
        {
            std::lock_guard lk{g.core.mu};
            auto ti{g.core.templates.find(t)};
            if (ti != g.core.templates.end()) applyTemplate(p->bufs, p->imgs, ti->second, data);
        }
        auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu};
        CbState& cst{sh_.map[cb]};
        cst.snap.reset();
        BoundSet& b{cst.sets[set]};
        if (b.pushed) {
            for (auto& [k, v] : b.pushed->bufs) p->bufs.emplace(k, v);
            for (auto& [k, v] : b.pushed->imgs) p->imgs.emplace(k, v);
        }
        b.set = VK_NULL_HANDLE; b.dyn.clear(); b.pushed = p;
    }
    g.next.CmdPushDescriptorSetWithTemplateKHR(cb, t, layout, set, data);
}
VKAPI_ATTR void VKAPI_CALL CmdPushConstants(VkCommandBuffer cb, VkPipelineLayout layout, VkShaderStageFlags st, uint32_t off, uint32_t size, const void* v) {
    if ((st & VK_SHADER_STAGE_COMPUTE_BIT) && g.core.anySubs.load(std::memory_order_relaxed) && off + size <= 256) {
        std::lock_guard l{g.csMu};
        ComputeState& s{g.cs[cb]};
        if (s.pushLayout != layout) { s.pushLo = UINT32_MAX; s.pushHi = 0; }
        s.pushLayout = layout; s.pushStages = st;
        std::memcpy(s.push.data() + off, v, size);
        s.pushLo = std::min(s.pushLo, off); s.pushHi = std::max(s.pushHi, off + size);
    }
    if (rec() && off < 32) {
        auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu};
        std::memcpy(reinterpret_cast<char*>(sh_.map[cb].push.data()) + off, v, std::min(size, 32 - off));
    }
    g.next.CmdPushConstants(cb, layout, st, off, size, v);
}
VKAPI_ATTR void VKAPI_CALL CmdBindIndexBuffer(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkIndexType t) {
    if (rec()) { auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu}; CbState& s{sh_.map[cb]}; s.index = b; s.indexOffset = o; s.indexType = t; }
    g.next.CmdBindIndexBuffer(cb, b, o, t);
}
VKAPI_ATTR void VKAPI_CALL CmdBindIndexBuffer2KHR(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkDeviceSize size, VkIndexType t) {
    if (rec()) { auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu}; CbState& s{sh_.map[cb]}; s.index = b; s.indexOffset = o; s.indexType = t; }
    g.next.CmdBindIndexBuffer2KHR(cb, b, o, size, t);
}
VKAPI_ATTR void VKAPI_CALL CmdBindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer* b, const VkDeviceSize* o) {
    if (rec()) {
        auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu};
        CbState& s{sh_.map[cb]};
        for (uint32_t i = 0; i < n && first + i < 4; i++) { s.vb[first + i] = b[i]; s.vbOffset[first + i] = o[i]; s.vbStride[first + i] = 0; }
    }
    g.next.CmdBindVertexBuffers(cb, first, n, b, o);
}
VKAPI_ATTR void VKAPI_CALL CmdBindVertexBuffers2(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkBuffer* b, const VkDeviceSize* o,
                                                 const VkDeviceSize* sizes, const VkDeviceSize* strides) {
    if (rec()) {
        auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu};
        CbState& s{sh_.map[cb]};
        for (uint32_t i = 0; i < n && first + i < 4; i++) {
            s.vb[first + i] = b[i]; s.vbOffset[first + i] = o[i]; s.vbStride[first + i] = strides ? uint32_t(strides[i]) : 0;
        }
    }
    g.next.CmdBindVertexBuffers2(cb, first, n, b, o, sizes, strides);
}
Draw& newDraw(CbState& s, Draw::Kind k) {
    Draw& d{s.draws.emplace_back()};
    if (!s.snap) s.snap = std::make_shared<const std::array<BoundSet, 8>>(s.sets);
    d.kind = k; d.pipe = s.pipe; d.sets = s.snap; d.index = s.index; d.indexOffset = s.indexOffset; d.indexType = s.indexType; d.push = s.push;
    d.vb = s.vb; d.vbOffset = s.vbOffset; d.vbStride = s.vbStride;
    d.cb = s.seq; d.idx = s.nextIdx++;
    return d;
}
// a draw the capture filter leaves out: a camera hint at each new binding of the pass-constant sets (Draw::camHint), else one
// more draw for the current one
void noteHint(CbState& s, Draw::Kind k) {
    const uint32_t m{g.core.camHintMask.load(std::memory_order_relaxed)};
    if (!m) return;
    uint64_t key{1469598103934665603ull};
    for (uint32_t i = 0; i < 8; i++) {
        if (!(m & (1u << i))) continue;
        const BoundSet& b{s.sets[i]};
        key = (key ^ uint64_t(reinterpret_cast<uintptr_t>(b.set))) * 1099511628211ull;
        key = (key ^ (b.dyn.empty() ? 0u : b.dyn[0])) * 1099511628211ull;
        key = (key ^ uint64_t(reinterpret_cast<uintptr_t>(b.pushed.get()))) * 1099511628211ull;
    }
    key |= 1;   // (0: none yet, or a new render pass)
    if (key == s.hintKey && s.hintIdx < s.draws.size() && s.draws[s.hintIdx].camHint) { s.draws[s.hintIdx].hintDraws++; return; }
    s.hintKey = key; s.hintIdx = s.draws.size();
    Draw& d{newDraw(s, k)}; d.camHint = true; d.hintDraws = 1;
}
VKAPI_ATTR void VKAPI_CALL CmdDraw(VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) {
    if (rec() || skipping()) {
        Draw keep; int keepLayer{-1}; bool skip{false};
        {
            auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu};
            CbState& cs_{sh_.map[cb]};
            if (rec() && cs_.capture) { Draw& d{newDraw(cs_, Draw::Direct)}; d.indexCount = vc; d.instanceCount = ic; d.vertexOffset = int32_t(fv); d.firstInstance = fi; }
            else if (rec()) noteHint(cs_, Draw::Direct);
            if (skipping()) {
                if (cs_.skipLayer >= 0) { skip = !g.core.skipKeep.load(std::memory_order_relaxed) && skipPipe(cs_.pipe); if (skip) g.core.skippedDraws.fetch_add(1, std::memory_order_relaxed); }
                if (cs_.dskip) { skip = true; g.core.depthSkippedDraws.fetch_add(1, std::memory_order_relaxed); }
                noteFirst(cs_, Draw::Direct, &keep, &keepLayer);
            }
        }
        storeFirst(keep, keepLayer);
        if (skip) return;
    }
    g.next.CmdDraw(cb, vc, ic, fv, fi);
}
VKAPI_ATTR void VKAPI_CALL CmdDrawIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t stride) {
    if (rec() || skipping()) {
        Draw keep; int keepLayer{-1}; bool skip{false};
        {
            auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu};
            CbState& cs_{sh_.map[cb]};
            if (rec() && cs_.capture) { Draw& d{newDraw(cs_, Draw::DirectIndirect)}; d.args = b; d.argsOffset = o; d.drawCount = n; d.stride = stride; }
            else if (rec()) noteHint(cs_, Draw::DirectIndirect);
            if (skipping()) {
                if (cs_.skipLayer >= 0) { skip = !g.core.skipKeep.load(std::memory_order_relaxed) && skipPipe(cs_.pipe); if (skip) g.core.skippedDraws.fetch_add(1, std::memory_order_relaxed); }
                if (cs_.dskip) { skip = true; g.core.depthSkippedDraws.fetch_add(1, std::memory_order_relaxed); }
                noteFirst(cs_, Draw::DirectIndirect, &keep, &keepLayer);
            }
        }
        storeFirst(keep, keepLayer);
        if (skip) return;
    }
    g.next.CmdDrawIndirect(cb, b, o, n, stride);
}
VKAPI_ATTR void VKAPI_CALL CmdDrawIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t maxN, uint32_t stride) {
    if (rec() || skipping()) {
        Draw keep; int keepLayer{-1}; bool skip{false};
        {
            auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu};
            CbState& cs_{sh_.map[cb]};
            if (rec() && cs_.capture) { Draw& d{newDraw(cs_, Draw::DirectIndirectCount)}; d.args = b; d.argsOffset = o; d.drawCount = maxN; d.stride = stride; d.count = cbuf; d.countOffset = co; }
            else if (rec()) noteHint(cs_, Draw::DirectIndirectCount);
            if (skipping()) {
                if (cs_.skipLayer >= 0) { skip = !g.core.skipKeep.load(std::memory_order_relaxed) && skipPipe(cs_.pipe); if (skip) g.core.skippedDraws.fetch_add(1, std::memory_order_relaxed); }
                if (cs_.dskip) { skip = true; g.core.depthSkippedDraws.fetch_add(1, std::memory_order_relaxed); }
                noteFirst(cs_, Draw::DirectIndirectCount, &keep, &keepLayer);
            }
        }
        storeFirst(keep, keepLayer);
        if (skip) return;
    }
    g.next.CmdDrawIndirectCount(cb, b, o, cbuf, co, maxN, stride);
}
VKAPI_ATTR void VKAPI_CALL CmdDrawIndexed(VkCommandBuffer cb, uint32_t ic, uint32_t inst, uint32_t fi, int32_t vo, uint32_t finst) {
    if (rec() || skipping()) {
        Draw keep; int keepLayer{-1}; bool skip{false};
        {
            auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu};
            CbState& cs_{sh_.map[cb]};
            if (rec() && cs_.capture) { Draw& d{newDraw(cs_, Draw::Indexed)}; d.indexCount = ic; d.instanceCount = inst; d.firstIndex = fi; d.vertexOffset = vo; d.firstInstance = finst; }
            else if (rec()) noteHint(cs_, Draw::Indexed);
            if (skipping()) {
                if (cs_.skipLayer >= 0) { skip = !g.core.skipKeep.load(std::memory_order_relaxed) && skipPipe(cs_.pipe); if (skip) g.core.skippedDraws.fetch_add(1, std::memory_order_relaxed); }
                if (cs_.dskip) { skip = true; g.core.depthSkippedDraws.fetch_add(1, std::memory_order_relaxed); }
                noteFirst(cs_, Draw::Indexed, &keep, &keepLayer);
            }
        }
        storeFirst(keep, keepLayer);
        if (skip) return;
    }
    g.next.CmdDrawIndexed(cb, ic, inst, fi, vo, finst);
}
VKAPI_ATTR void VKAPI_CALL CmdDrawIndexedIndirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t stride) {
    if (rec() || skipping()) {
        Draw keep; int keepLayer{-1}; bool skip{false};
        {
            auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu};
            CbState& cs_{sh_.map[cb]};
            if (rec() && cs_.capture) { Draw& d{newDraw(cs_, Draw::IndexedIndirect)}; d.args = b; d.argsOffset = o; d.drawCount = n; d.stride = stride; }
            else if (rec()) noteHint(cs_, Draw::IndexedIndirect);
            if (skipping()) {
                if (cs_.skipLayer >= 0) { skip = !g.core.skipKeep.load(std::memory_order_relaxed) && skipPipe(cs_.pipe); if (skip) g.core.skippedDraws.fetch_add(1, std::memory_order_relaxed); }
                if (cs_.dskip) { skip = true; g.core.depthSkippedDraws.fetch_add(1, std::memory_order_relaxed); }
                noteFirst(cs_, Draw::IndexedIndirect, &keep, &keepLayer);
            }
        }
        storeFirst(keep, keepLayer);
        if (skip) return;
    }
    g.next.CmdDrawIndexedIndirect(cb, b, o, n, stride);
}
VKAPI_ATTR void VKAPI_CALL CmdDrawIndexedIndirectCount(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer cbuf, VkDeviceSize co, uint32_t maxN,
                                                       uint32_t stride) {
    if (rec() || skipping()) {
        Draw keep; int keepLayer{-1}; bool skip{false};
        {
            auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu};
            CbState& cs_{sh_.map[cb]};
            if (rec() && cs_.capture) { Draw& d{newDraw(cs_, Draw::IndexedIndirectCount)}; d.args = b; d.argsOffset = o; d.drawCount = maxN; d.stride = stride; d.count = cbuf; d.countOffset = co; }
            else if (rec()) noteHint(cs_, Draw::IndexedIndirectCount);
            if (skipping()) {
                if (cs_.skipLayer >= 0) { skip = !g.core.skipKeep.load(std::memory_order_relaxed) && skipPipe(cs_.pipe); if (skip) g.core.skippedDraws.fetch_add(1, std::memory_order_relaxed); }
                if (cs_.dskip) { skip = true; g.core.depthSkippedDraws.fetch_add(1, std::memory_order_relaxed); }
                noteFirst(cs_, Draw::IndexedIndirectCount, &keep, &keepLayer);
            }
        }
        storeFirst(keep, keepLayer);
        if (skip) return;
    }
    g.next.CmdDrawIndexedIndirectCount(cb, b, o, cbuf, co, maxN, stride);
}
VKAPI_ATTR void VKAPI_CALL CmdExecuteCommands(VkCommandBuffer cb, uint32_t n, const VkCommandBuffer* sec) {
    if (rec()) {
        std::vector<Draw> add;
        for (uint32_t i = 0; i < n; i++) {
            auto& ss{g.shards[(reinterpret_cast<uintptr_t>(sec[i]) >> 4) % g.shards.size()]};
            std::lock_guard l2{ss.mu};
            auto it{ss.map.find(sec[i])};
            if (it != ss.map.end()) add.insert(add.end(), it->second.draws.begin(), it->second.draws.end());
        }
        auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu};
        CbState& s{sh_.map[cb]};
        for (Draw& d : add) { d.cb = s.seq; d.idx = s.nextIdx++; }   // (where the primary runs them)
        if (!add.empty()) g.core.orderSecDraws.fetch_add(add.size(), std::memory_order_relaxed);
        s.draws.insert(s.draws.end(), std::make_move_iterator(add.begin()), std::make_move_iterator(add.end()));
    }
    if (skipping()) {   // secondaries inside a skipped render pass: their draws are not issued either (their first draws: the layer's candidates)
        int layer{-1};
        bool dskip{false};
        {
            auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu};
            auto it{sh_.map.find(cb)};
            if (it != sh_.map.end()) { layer = it->second.skipLayer; dskip = it->second.dskip; }
        }
        if (dskip) { g.core.depthSkippedDraws.fetch_add(n, std::memory_order_relaxed); return; }
        if (layer >= 0) {
            for (uint32_t i = 0; i < n; i++) {
                Draw f; bool have{false};
                {
                    auto& ss{g.shards[(reinterpret_cast<uintptr_t>(sec[i]) >> 4) % g.shards.size()]}; std::lock_guard l2{ss.mu};
                    auto it{ss.map.find(sec[i])};
                    if (it != ss.map.end() && it->second.haveFirst) { f = it->second.first; have = true; }
                }
                if (have) storeFirst(f, 8);
            }
            g.core.skippedDraws.fetch_add(n, std::memory_order_relaxed);
            if (!g.core.skipKeep.load(std::memory_order_relaxed)) return;
        }
    }
    g.next.CmdExecuteCommands(cb, n, sec);
}

void clearAllCbs() { for (auto& sh : g.shards) { std::lock_guard l{sh.mu}; sh.map.clear(); } }

void moveDraws(VkCommandBuffer cb) {
    std::vector<Draw> draws;
    uint32_t seq{0};
    {
        auto& sh_{g.shards[(reinterpret_cast<uintptr_t>(cb) >> 4) % g.shards.size()]}; std::lock_guard l{sh_.mu};
        auto it{sh_.map.find(cb)};
        if (it == sh_.map.end()) return;
        draws.swap(it->second.draws);
        seq = it->second.seq;
    }
    std::lock_guard lk{g.core.mu};
    g.frameRank.try_emplace(seq, uint32_t(g.frameRank.size()));   // (its submit order, also for draws flushDraws took before)
    g.core.frameDraws.insert(g.core.frameDraws.end(), std::make_move_iterator(draws.begin()), std::make_move_iterator(draws.end()));
}

void setCaptureClass(const std::pair<VkPipeline, uint8_t>* pairs, size_t n) {
    auto m{std::make_shared<std::unordered_map<VkPipeline, uint8_t>>()};
    m->reserve(n);
    for (size_t i = 0; i < n; i++) (*m)[pairs[i].first] = pairs[i].second;
    { std::lock_guard l{g.core.classMu}; g.core.captureClass = std::move(m); }
    g.core.classVersion.fetch_add(1, std::memory_order_release);
}
// a finished frame's draws: the keys of the order the GPU runs them in (Draw::cb becomes its command buffer's submit rank, idx
// stays its place there; command buffers not submitted by now: rank UINT32_MAX, idx their arrival) and Draw::arrival. The
// module sorts a frame by (cb, idx) when it reads the order (sortDraws): road layering, a static plan. Under core.mu
void gpuKeys(std::vector<Draw>& fd) {
    const auto t0{std::chrono::steady_clock::now()};
    bool sorted{true};
    uint64_t unranked{0}, last{0};
    uint32_t runCb{0}, runRank{UINT32_MAX};
    bool haveRun{false};
    for (size_t i = 0; i < fd.size(); i++) {
        Draw& d{fd[i]};
        if (!haveRun || d.cb != runCb) {   // (draws come in runs of one command buffer)
            const auto it{g.frameRank.find(d.cb)};
            runCb = d.cb; runRank = it != g.frameRank.end() ? it->second : UINT32_MAX; haveRun = true;
        }
        d.arrival = uint32_t(i);
        d.cb = runRank;
        if (runRank == UINT32_MAX) { d.idx = uint32_t(i); unranked++; }
        const uint64_t key{uint64_t(d.cb) << 32 | d.idx};
        if (i && key < last) sorted = false;
        last = key;
    }
    g.frameRank.clear();
    g.core.orderFrames.fetch_add(1, std::memory_order_relaxed);
    g.core.orderUnranked.fetch_add(unranked, std::memory_order_relaxed);
    if (!sorted) g.core.orderSorted.fetch_add(1, std::memory_order_relaxed);
    g.core.orderUs.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
}
size_t flushDraws() {
    std::vector<Draw> all;
    for (auto& sh_ : g.shards) {
        std::lock_guard l{sh_.mu};
        for (auto& [cb, st] : sh_.map) {
            if (st.draws.empty()) continue;
            all.insert(all.end(), std::make_move_iterator(st.draws.begin()), std::make_move_iterator(st.draws.end()));
            st.draws.clear();
        }
    }
    if (all.empty()) return 0;
    std::lock_guard lk{g.core.mu};
    g.core.frameDraws.insert(g.core.frameDraws.end(), std::make_move_iterator(all.begin()), std::make_move_iterator(all.end()));
    return all.size();
}

// ---------------------------------------------------------------- module
void hostLog(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    log("rt module: %s", buf);
}

// stage 1: no new command buffer picks up the module's objects; stage 2 (unloadModule, frames later): free them
void drainModule() {
    if (!g.mod || g.unloadAt) return;
    g.modSubmit.store(nullptr);
    g.core.gfxEnable.store(0); g.core.gfxSet6.store(nullptr); g.core.gfxSet5.store(VK_NULL_HANDLE);   // (module code and sets)
    {   // substitutions point into the module: drop them first
        std::lock_guard lk{g.core.mu};
        g.core.subs.clear();
        g.core.anySubs.store(false);
        g.core.captureState.store(0);
    }
    g.core.watchLayout.store(VK_NULL_HANDLE); g.core.watchSet.store(VK_NULL_HANDLE);
    clearSkipTargets(VK_NULL_HANDLE);   // (the game draws its own shadow maps and cube faces again while the module drains)
    g.unloadAt = g.presents + 8;
}

void unloadModule() {
    if (!g.mod) return;
    g.modSubmit.store(nullptr);
    g.core.gfxEnable.store(0); g.core.gfxSet6.store(nullptr); g.core.gfxSet5.store(VK_NULL_HANDLE);   // (module code and sets)
    {
        std::lock_guard lk{g.core.mu};
        g.core.subs.clear();
        g.core.anySubs.store(false);
        g.core.captureState.store(0);
    }
    g.core.watchLayout.store(VK_NULL_HANDLE); g.core.watchSet.store(VK_NULL_HANDLE);
    g.unloadAt = 0;
    g.next.DeviceWaitIdle(g.core.d->device);
    if (g.modShutdown) g.modShutdown(&g.host);
    plat::libClose(g.mod);
    g.mod = nullptr; g.modFrame = nullptr; g.modShutdown = nullptr;
    if (!g.modCopy.empty()) { plat::removeFile(g.modCopy); g.modCopy.clear(); }
    g.deferOn.store(false);
    flushDeferred(true);   // (the device is idle: nothing of Z12RAYS's reads them any more)
    log("rt module unloaded");
}

void loadModule() {
    const int64_t mt{plat::mtime(g.modPath)};
    if (mt < 0) { if (g.modMtime != -1) log("rt module: %s missing", g.modPath.c_str()); g.modMtime = -1; return; }
    if (g.mod || mt == g.modFailedMtime) return;   // (a changed module is drained and unloaded first; a failed one is retried when it changes)
    g.modMtime = mt;
    g.modFailedMtime = mt;   // (until it loads)
    // load a private copy: opening the same path again would return the old image (and on Windows the loaded file could
    // not be replaced)
    const std::string copy{g.host.cacheDir + "/mod-" + std::to_string(plat::processId()) + "-" + std::to_string(mt) + plat::kLibSuffix};
    if (!plat::copyFile(g.modPath, copy)) { log("rt module: copy to %s failed", copy.c_str()); return; }
    g.mod = plat::libOpen(copy);
    if (!g.mod) { log("rt module: %s", plat::libError().c_str()); plat::removeFile(copy); return; }
    auto abi{reinterpret_cast<uint32_t (*)()>(plat::libSym(g.mod, "z12rays_rt_abi"))};
    if (!abi || abi() != kAbi) {
        log("rt module: ABI mismatch (core %u, module %u)", kAbi, abi ? abi() : 0);
        plat::libClose(g.mod); g.mod = nullptr; plat::removeFile(copy); return;
    }
    g.modFrame = reinterpret_cast<PFN_z12raysRtFrame>(plat::libSym(g.mod, "z12rays_rt_frame"));
    g.modShutdown = reinterpret_cast<PFN_z12raysRtShutdown>(plat::libSym(g.mod, "z12rays_rt_shutdown"));
    g.modSubmit.store(reinterpret_cast<PFN_z12raysRtSubmit>(plat::libSym(g.mod, "z12rays_rt_submit")));
    g.deferOn.store(true);
    g.modFailedMtime = 0;
    log("rt module loaded (%s)", copy.c_str());
#ifdef _WIN32
    g.modCopy = copy;           // (locked while loaded: removed at unload)
#else
    plat::removeFile(copy);     // the mapping stays valid
#endif
}

}   // namespace

PFN_vkVoidFunction hook(const char* name) {
    const std::string_view n{name};
#define X(fn) if (n == "vk" #fn) return reinterpret_cast<PFN_vkVoidFunction>(fn);
    X(CreateBuffer) X(DestroyBuffer) X(BindBufferMemory) X(BindBufferMemory2) X(AllocateMemory)
    X(CreateDescriptorSetLayout) X(AllocateDescriptorSets) X(FreeDescriptorSets) X(ResetDescriptorPool) X(DestroyDescriptorPool)
    X(UpdateDescriptorSets) X(CreateDescriptorUpdateTemplate) X(UpdateDescriptorSetWithTemplate)
    X(CreateShaderModule) X(CreateGraphicsPipelines) X(CreateComputePipelines) X(CreatePipelineLayout)
    X(BeginCommandBuffer) X(CmdBindPipeline) X(CmdPushDescriptorSetKHR) X(CmdPushDescriptorSetWithTemplateKHR)
    X(CmdPushConstants) X(CmdBindIndexBuffer) X(CmdBindIndexBuffer2KHR) X(CmdDrawIndexed) X(CmdDrawIndexedIndirect)
    X(CmdDrawIndexedIndirectCount) X(CmdExecuteCommands)
    X(CreateImage) X(DestroyImage) X(CreateImageView) X(DestroyImageView) X(CmdBindVertexBuffers) X(CmdBindVertexBuffers2)
    X(CmdDraw) X(CmdDrawIndirect) X(CmdDrawIndirectCount) X(CmdDispatch) X(CmdDispatchIndirect) X(CmdDispatchBase) X(FreeMemory)
    X(CmdBeginRendering) X(CmdBeginRenderPass) X(CmdBeginRenderPass2) X(CreateFramebuffer) X(DestroyFramebuffer) X(DestroyPipeline)
    X(DestroyRenderPass) X(DestroyDescriptorSetLayout)
#undef X
    if (n == "vkCmdBeginRenderingKHR") return reinterpret_cast<PFN_vkVoidFunction>(CmdBeginRendering);
    if (n == "vkCmdBeginRenderPass2KHR") return reinterpret_cast<PFN_vkVoidFunction>(CmdBeginRenderPass2);
    if (n == "vkCmdBindDescriptorSets") return reinterpret_cast<PFN_vkVoidFunction>(CmdBindDescriptorSetsReal);
    if (n == "vkCmdDrawIndexedIndirectCountKHR") return reinterpret_cast<PFN_vkVoidFunction>(CmdDrawIndexedIndirectCount);
    if (n == "vkCreateDescriptorUpdateTemplateKHR") return reinterpret_cast<PFN_vkVoidFunction>(CreateDescriptorUpdateTemplate);
    if (n == "vkUpdateDescriptorSetWithTemplateKHR") return reinterpret_cast<PFN_vkVoidFunction>(UpdateDescriptorSetWithTemplate);
    if (n == "vkBindBufferMemory2KHR") return reinterpret_cast<PFN_vkVoidFunction>(BindBufferMemory2);
    if (n == "vkCmdBindVertexBuffers2EXT") return reinterpret_cast<PFN_vkVoidFunction>(CmdBindVertexBuffers2);
    if (n == "vkCmdDrawIndirectCountKHR") return reinterpret_cast<PFN_vkVoidFunction>(CmdDrawIndirectCount);
    if (n == "vkCmdDispatchBaseKHR") return reinterpret_cast<PFN_vkVoidFunction>(CmdDispatchBase);
    return nullptr;
}

void deviceCreated(DeviceData* d, VkDevice device, PFN_vkGetDeviceProcAddr gdpa) {
    if (g.core.d) return;
    g.core.d = d;
#define X(fn) g.next.fn = reinterpret_cast<PFN_vk##fn>(gdpa(device, "vk" #fn));
    RT_FUNCS(X)
#undef X
    auto alt = [&](auto& f, const char* name) { if (!f) f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(gdpa(device, name)); };
    alt(g.next.GetBufferDeviceAddress, "vkGetBufferDeviceAddressKHR");
    alt(g.next.CmdDrawIndexedIndirectCount, "vkCmdDrawIndexedIndirectCountKHR");
    alt(g.next.CreateDescriptorUpdateTemplate, "vkCreateDescriptorUpdateTemplateKHR");
    alt(g.next.UpdateDescriptorSetWithTemplate, "vkUpdateDescriptorSetWithTemplateKHR");
    alt(g.next.BindBufferMemory2, "vkBindBufferMemory2KHR");
    alt(g.next.CmdBindVertexBuffers2, "vkCmdBindVertexBuffers2EXT");
    alt(g.next.CmdDrawIndirectCount, "vkCmdDrawIndirectCountKHR");
    alt(g.next.CmdDispatchBase, "vkCmdDispatchBaseKHR");
    alt(g.next.CmdBeginRendering, "vkCmdBeginRenderingKHR");
    alt(g.next.CmdBeginRenderPass2, "vkCmdBeginRenderPass2KHR");
    g.host.cacheDir = plat::cacheDir() + "z12rays-rt";
    g.core.spvDir = g.host.cacheDir + "/spv";
    if (!plat::makeDirs(g.core.spvDir)) log("rt: cannot create %s", g.core.spvDir.c_str());
    g.host.core = &g.core;
    g.host.flushDraws = flushDraws;
    g.host.setCaptureClass = setCaptureClass;
    g.host.setSkipPipes = setSkipPipes;
    g.host.d = d;
    g.host.log = hostLog;
    g.host.configPath = configPath();
    g.host.libDir = plat::dirOf(plat::modulePath(reinterpret_cast<const void*>(&deviceCreated)));
    g.modPath = g.host.libDir + plat::libName("z12rays-rt");
    if (d->rtPrep) {
        createSet6Layout(device);
        if (loadConfig().rtForward) { loadFwdIndex(); if (!g.fwdFs.empty()) loadFwdCache(device); }   // (rt_forward=0 at game start: no replacements, no load cost)
        else log("rt core: forward shaders off (rt_forward=0): forward-lit surfaces keep the game's shadow maps");
    }
    log("rt prepare on device %p: %s (module %s)", static_cast<void*>(device), d->rtPrep ? "acceleration structures + ray queries enabled, device addresses on game buffers, resources tracked"
        : "device lacks the RT extensions: tracking only", g.modPath.c_str());
}

bool tracksDevice(const DeviceData* d) { return g.core.d == nullptr || g.core.d == d; }


void deviceDestroyed(DeviceData* d) {
    if (g.core.d != d) return;
    unloadModule();
    g.deferOn.store(false);
    flushDeferred(true);
    stopFwdWorkers(d->device);   // (replacements still compiling are dropped)
    {   // forward replacements whose game pipeline was never destroyed, their layouts, set 6
        std::lock_guard l{g.core.gfxMu};
        if (g.core.gfxSubs) for (auto& [gp, s] : *g.core.gfxSubs) if (s.pipe) g.next.DestroyPipeline(d->device, s.pipe, nullptr);
        g.core.gfxSubs.reset();
        g.core.gfxVersion.fetch_add(1);
    }
    if (g.fwdCache) {
        if (g.fwdSaver.t.joinable()) g.fwdSaver.t.join();   // (a save in progress finishes before the cache goes)
        if (g.core.gfxCreated.load() != g.fwdSavedAt) saveFwdCache(d->device);
        g.next.DestroyPipelineCache(d->device, g.fwdCache, nullptr);
        g.fwdCache = VK_NULL_HANDLE;
    }
    for (VkPipelineLayout l : g.fwdLayoutsAll) g.next.DestroyPipelineLayout(d->device, l, nullptr);
    g.fwdLayoutsAll.clear(); g.fwdLayouts.clear();
    if (g.core.set6Layout) g.next.DestroyDescriptorSetLayout(d->device, g.core.set6Layout, nullptr);
    if (g.core.emptyLayout) g.next.DestroyDescriptorSetLayout(d->device, g.core.emptyLayout, nullptr);
    g.core.set6Layout = g.core.emptyLayout = VK_NULL_HANDLE;
    {   // what belonged to this device (a game that creates another device starts clean)
        std::lock_guard lk{g.core.mu};
        for (auto& [l, a] : g.deadSetLayouts) g.next.DestroyDescriptorSetLayout(d->device, l, a);
        g.deadSetLayouts.clear();
        g.core.buffers.clear(); g.core.layouts.clear(); g.core.sets.clear(); g.core.templates.clear(); g.core.modules.clear();
        g.core.pipes.clear(); g.core.pipeLayouts.clear(); g.core.images.clear(); g.core.views.clear(); g.core.viewLayout.clear();
        g.core.framebuffers.clear(); g.core.subs.clear();
    }
    g.core.heapLayout.store(VK_NULL_HANDLE);
    clearSkipTargets(VK_NULL_HANDLE);
    g.core.d = nullptr;
}

void onSubmit(DeviceData* d, uint32_t n, const VkSubmitInfo* s) {
    if (d != g.core.d) return;
    if (const int st{g.core.captureState.load()}; st != 2 && st != 4) return;
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t j = 0; j < s[i].commandBufferCount; j++) moveDraws(s[i].pCommandBuffers[j]);
    if (const PFN_z12raysRtSubmit f{g.modSubmit.load(std::memory_order_acquire)})
        for (uint32_t i = 0; i < n; i++) if (s[i].commandBufferCount) f(&g.host, s[i].pCommandBuffers, s[i].commandBufferCount);
}
void onSubmit2(DeviceData* d, uint32_t n, const VkSubmitInfo2* s) {
    if (d != g.core.d) return;
    if (const int st{g.core.captureState.load()}; st != 2 && st != 4) return;
    for (uint32_t i = 0; i < n; i++)
        for (uint32_t j = 0; j < s[i].commandBufferInfoCount; j++) moveDraws(s[i].pCommandBufferInfos[j].commandBuffer);
    if (const PFN_z12raysRtSubmit f{g.modSubmit.load(std::memory_order_acquire)})
        for (uint32_t i = 0; i < n; i++)
            for (uint32_t j = 0; j < s[i].commandBufferInfoCount; j += 16) {
                std::array<VkCommandBuffer, 16> cbs{};
                const uint32_t k{std::min<uint32_t>(16, s[i].commandBufferInfoCount - j)};
                for (uint32_t q = 0; q < k; q++) cbs[q] = s[i].pCommandBufferInfos[j + q].commandBuffer;
                f(&g.host, cbs.data(), k);
            }
}

void onPresent(DeviceData* d) {
    if (d != g.core.d) return;
    g.core.frame++;
    // one-frame capture window: armed -> recording from this present to the next
    const int cs{g.core.captureState.load()};
    if (cs == 4) {   // continuous: hand over the finished frame's draws
        if (!g.core.recording.load()) { clearAllCbs(); g.core.recording.store(true); }
        std::lock_guard lk{g.core.mu};
        gpuKeys(g.core.frameDraws);
        g.core.readyDraws.swap(g.core.frameDraws);
        g.core.frameDraws.clear();
        g.core.readyFrame = g.core.frame;
    } else if (cs == 0 && g.core.recording.load()) {
        g.core.recording.store(false);
        clearAllCbs();
    }
    if (cs == 1) {
        clearAllCbs();
        { std::lock_guard lk{g.core.mu}; g.core.frameDraws.clear(); g.frameRank.clear(); }
        g.core.recording.store(true);
        g.core.captureState.store(2);
    } else if (cs == 2) {
        g.core.recording.store(false);
        clearAllCbs();
        g.core.captureState.store(3);
    }
    ++g.presents;
    flushDeferred(false);
    if (g.fwdCache) {   // forward pipeline cache: saved when new replacements stopped coming for ~5 s
        const uint32_t made{g.core.gfxCreated.load(std::memory_order_relaxed)};
        if (made != g.fwdSeen) { g.fwdSeen = made; g.fwdQuietSince = g.presents; }
        else if (made != g.fwdSavedAt && g.presents - g.fwdQuietSince > 300 && !g.fwdSaver.busy.load()
                 && (g.fwdLastSave == std::chrono::steady_clock::time_point{} || std::chrono::steady_clock::now() - g.fwdLastSave > std::chrono::minutes(5))) {
            g.fwdSavedAt = made; saveFwdCacheAsync(g.core.d->device);
        }
    }
    if (g.unloadAt) {   // draining: the module is off; unload once the frames recorded before are done
        if (g.presents >= g.unloadAt) unloadModule();
        return;
    }
    if (g.presents % 60 == 0) {
        const Config cfg{loadConfig()};
        g.wantModule = cfg.rtModule;
        const int64_t mt{g.mod ? plat::mtime(g.modPath) : -1};
        const bool changed{mt >= 0 && mt != g.modMtime};
        if (!g.wantModule || changed) drainModule();   // a changed module loads after the drain (next check)
        else loadModule();
        if (g.unloadAt) return;
    }
    if (g.mod && g.modFrame) g.modFrame(&g.host);
}

}   // namespace z12rays::rt
