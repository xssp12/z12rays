// Vulkan layer entry points. In the configured game it enables what the ray tracing needs on the game's device
// (acceleration structures, ray queries, device addresses, and the shader features the kernels declare) and hands the
// device to the RT core (rtcore.hpp), which tracks the game's resources and substitutes its passes; presents also drive
// the frame capture (capture.hpp). Every other process, and every other device, passes straight through.

#include "capture.hpp"
#include "config.hpp"
#include "dispatch.hpp"
#include "platform.hpp"
#include "rtcore.hpp"

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <vector>

using namespace z12rays;

namespace {

std::mutex g_lock;
std::unordered_map<void*, std::unique_ptr<InstanceData>> g_instances;   // by dispatch key
std::unordered_map<VkPhysicalDevice, InstanceData*> g_physdevs;
std::unordered_map<void*, std::unique_ptr<DeviceData>> g_devices;       // by dispatch key

InstanceData* instanceOf(const void* h) {
    std::lock_guard l{g_lock};
    const auto it{g_instances.find(dispatchKey(h))};
    return it == g_instances.end() ? nullptr : it->second.get();
}
DeviceData* deviceOf(const void* h) {
    std::lock_guard l{g_lock};
    const auto it{g_devices.find(dispatchKey(h))};
    return it == g_devices.end() ? nullptr : it->second.get();
}

bool contains(const std::vector<const char*>& list, const char* name) {
    return std::any_of(list.begin(), list.end(), [&](const char* x) { return std::strcmp(x, name) == 0; });
}

/* ---------------------------------------------------------------- instance */

VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks* alloc, VkInstance* instance) {
    auto* chain{const_cast<VkLayerInstanceCreateInfo*>(static_cast<const VkLayerInstanceCreateInfo*>(info->pNext))};
    while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && chain->function == VK_LAYER_LINK_INFO))
        chain = const_cast<VkLayerInstanceCreateInfo*>(static_cast<const VkLayerInstanceCreateInfo*>(chain->pNext));
    if (!chain) return VK_ERROR_INITIALIZATION_FAILED;
    const PFN_vkGetInstanceProcAddr gipa{chain->u.pLayerInfo->pfnNextGetInstanceProcAddr};
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
    const auto create{reinterpret_cast<PFN_vkCreateInstance>(gipa(nullptr, "vkCreateInstance"))};
    const VkResult r{create(info, alloc, instance)};
    if (r != VK_SUCCESS) return r;
    auto data{std::make_unique<InstanceData>()};
    data->instance = *instance;
    data->gipa = gipa;
#define X(n) data->n = reinterpret_cast<PFN_vk##n>(gipa(*instance, "vk" #n));
    Z12RAYS_INSTANCE_FUNCS(X)
#undef X
    data->config = loadConfig();
    data->apiVersion = info->pApplicationInfo ? info->pApplicationInfo->apiVersion : VK_API_VERSION_1_0;
    if (data->config.enabled) log("enabled for %s", data->config.exe.c_str());
    std::lock_guard l{g_lock};
    g_instances[dispatchKey(*instance)] = std::move(data);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL DestroyInstance(VkInstance instance, const VkAllocationCallbacks* alloc) {
    InstanceData* d{instanceOf(instance)};
    if (!d) return;
    const auto destroy{d->DestroyInstance};
    {
        std::lock_guard l{g_lock};
        for (auto it{g_physdevs.begin()}; it != g_physdevs.end();) it = it->second == d ? g_physdevs.erase(it) : std::next(it);
        g_instances.erase(dispatchKey(instance));
    }
    destroy(instance, alloc);
}

// physical devices are recorded with their instance: vkCreateDevice needs to know it
VKAPI_ATTR VkResult VKAPI_CALL EnumeratePhysicalDevices(VkInstance instance, uint32_t* count, VkPhysicalDevice* devs) {
    InstanceData* d{instanceOf(instance)};
    if (!d) return VK_ERROR_INITIALIZATION_FAILED;
    const auto next{reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(d->gipa(instance, "vkEnumeratePhysicalDevices"))};
    const VkResult r{next(instance, count, devs)};
    if (devs && (r == VK_SUCCESS || r == VK_INCOMPLETE)) {
        std::lock_guard l{g_lock};
        for (uint32_t i = 0; i < *count; i++) g_physdevs[devs[i]] = d;
    }
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL EnumeratePhysicalDeviceGroups(VkInstance instance, uint32_t* count, VkPhysicalDeviceGroupProperties* groups) {
    InstanceData* d{instanceOf(instance)};
    if (!d) return VK_ERROR_INITIALIZATION_FAILED;
    auto next{reinterpret_cast<PFN_vkEnumeratePhysicalDeviceGroups>(d->gipa(instance, "vkEnumeratePhysicalDeviceGroups"))};
    if (!next) next = reinterpret_cast<PFN_vkEnumeratePhysicalDeviceGroups>(d->gipa(instance, "vkEnumeratePhysicalDeviceGroupsKHR"));
    if (!next) return VK_ERROR_INITIALIZATION_FAILED;
    const VkResult r{next(instance, count, groups)};
    if (groups && (r == VK_SUCCESS || r == VK_INCOMPLETE)) {
        std::lock_guard l{g_lock};
        for (uint32_t i = 0; i < *count; i++)
            for (uint32_t j = 0; j < groups[i].physicalDeviceCount; j++) g_physdevs[groups[i].physicalDevices[j]] = d;
    }
    return r;
}

/* ---------------------------------------------------------------- device */

bool hasExtension(InstanceData* inst, VkPhysicalDevice pd, const char* name) {
    uint32_t n{0};
    inst->EnumerateDeviceExtensionProperties(pd, nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> exts(n);
    inst->EnumerateDeviceExtensionProperties(pd, nullptr, &n, exts.data());
    return std::any_of(exts.begin(), exts.end(), [&](const VkExtensionProperties& e) { return std::strcmp(e.extensionName, name) == 0; });
}

// The features the ray tracing needs, set in the app's own feature structs where it chained them (a second struct of the same
// type is invalid), otherwise chained from `ours`. Returns the new chain head.
struct RtFeatures {
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, nullptr, VK_TRUE };
    VkPhysicalDeviceRayQueryFeaturesKHR rq{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR, nullptr, VK_TRUE };
    VkPhysicalDeviceBufferDeviceAddressFeatures bda{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES, nullptr, VK_TRUE };
    VkPhysicalDeviceSynchronization2Features sync2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES, nullptr, VK_TRUE };
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES, nullptr, VK_TRUE };
    VkPhysicalDeviceHostQueryResetFeatures hqr{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES, nullptr, VK_TRUE };
    VkPhysicalDeviceShaderAtomicInt64Features a64{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES };
    VkPhysicalDeviceDescriptorIndexingFeatures di{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES };
    VkPhysicalDeviceFeatures core{};
};

// the app's own feature structs as they were before enableRtFeatures set bits in them: put back after vkCreateDevice (the
// retry without ray tracing must see the app's request, and the app must find its structs as it left them)
struct SavedStruct { void* where; std::vector<uint8_t> bytes; };
size_t featureStructSize(VkStructureType t) {
    switch (t) {
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2: return sizeof(VkPhysicalDeviceFeatures2);
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES: return sizeof(VkPhysicalDeviceVulkan12Features);
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES: return sizeof(VkPhysicalDeviceVulkan13Features);
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR: return sizeof(VkPhysicalDeviceAccelerationStructureFeaturesKHR);
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR: return sizeof(VkPhysicalDeviceRayQueryFeaturesKHR);
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES: return sizeof(VkPhysicalDeviceBufferDeviceAddressFeatures);
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES: return sizeof(VkPhysicalDeviceSynchronization2Features);
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES: return sizeof(VkPhysicalDeviceTimelineSemaphoreFeatures);
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES: return sizeof(VkPhysicalDeviceHostQueryResetFeatures);
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES: return sizeof(VkPhysicalDeviceShaderAtomicInt64Features);
    case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES: return sizeof(VkPhysicalDeviceDescriptorIndexingFeatures);
    default: return 0;
    }
}

const void* enableRtFeatures(InstanceData* inst, VkPhysicalDevice pd, VkDeviceCreateInfo& ci, RtFeatures& ours, std::vector<SavedStruct>& saved) {
    void* head{const_cast<void*>(ci.pNext)};
    for (auto* p{static_cast<VkBaseOutStructure*>(head)}; p; p = p->pNext)
        if (const size_t n{featureStructSize(p->sType)}) {
            const auto* b{reinterpret_cast<const uint8_t*>(p)};
            saved.push_back({ p, std::vector<uint8_t>(b, b + n) });
        }
    // what the kernels and the decode shaders declare, where the device has it: 64-bit integers and buffer atomics, non-uniform
    // indexing of sampled-image arrays, storage images in extended formats and without a declared format. NVIDIA runs such
    // shaders regardless; the spec requires the features, and other vendors' compilers may reject them without
    VkPhysicalDeviceVulkan12Features sup12{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceFeatures2 sup{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &sup12 };
    if (inst->GetPhysicalDeviceFeatures2) inst->GetPhysicalDeviceFeatures2(pd, &sup);
    auto widen = [&](VkPhysicalDeviceFeatures& f) {
        f.shaderStorageImageExtendedFormats |= sup.features.shaderStorageImageExtendedFormats;
        f.shaderStorageImageWriteWithoutFormat |= sup.features.shaderStorageImageWriteWithoutFormat;
        f.shaderInt64 |= sup.features.shaderInt64;
        f.samplerAnisotropy |= sup.features.samplerAnisotropy;   // (the RT module's sampler: the kernels' texture footprints are anisotropic)
    };
    bool v12{false}, v13{false}, haveAs{false}, haveRq{false}, haveBda{false}, haveSync2{false}, haveTl{false}, haveHqr{false};
    bool features2{false}, haveA64{false}, haveDi{false};
    for (auto* p{static_cast<VkBaseOutStructure*>(head)}; p; p = p->pNext) {
        switch (p->sType) {
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2:
            widen(reinterpret_cast<VkPhysicalDeviceFeatures2*>(p)->features); features2 = true; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES: {
            auto* f{reinterpret_cast<VkPhysicalDeviceVulkan12Features*>(p)};
            f->bufferDeviceAddress = f->timelineSemaphore = f->hostQueryReset = VK_TRUE;
            f->shaderBufferInt64Atomics |= sup12.shaderBufferInt64Atomics;
            f->shaderSampledImageArrayNonUniformIndexing |= sup12.shaderSampledImageArrayNonUniformIndexing;
            v12 = true; break;
        }
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES:
            reinterpret_cast<VkPhysicalDeviceVulkan13Features*>(p)->synchronization2 = VK_TRUE; v13 = true; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR:
            reinterpret_cast<VkPhysicalDeviceAccelerationStructureFeaturesKHR*>(p)->accelerationStructure = VK_TRUE; haveAs = true; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR:
            reinterpret_cast<VkPhysicalDeviceRayQueryFeaturesKHR*>(p)->rayQuery = VK_TRUE; haveRq = true; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES:
            reinterpret_cast<VkPhysicalDeviceBufferDeviceAddressFeatures*>(p)->bufferDeviceAddress = VK_TRUE; haveBda = true; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES:
            reinterpret_cast<VkPhysicalDeviceSynchronization2Features*>(p)->synchronization2 = VK_TRUE; haveSync2 = true; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES:
            reinterpret_cast<VkPhysicalDeviceTimelineSemaphoreFeatures*>(p)->timelineSemaphore = VK_TRUE; haveTl = true; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES:
            reinterpret_cast<VkPhysicalDeviceHostQueryResetFeatures*>(p)->hostQueryReset = VK_TRUE; haveHqr = true; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES:
            reinterpret_cast<VkPhysicalDeviceShaderAtomicInt64Features*>(p)->shaderBufferInt64Atomics |= sup12.shaderBufferInt64Atomics; haveA64 = true; break;
        case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES:
            reinterpret_cast<VkPhysicalDeviceDescriptorIndexingFeatures*>(p)->shaderSampledImageArrayNonUniformIndexing |= sup12.shaderSampledImageArrayNonUniformIndexing;
            haveDi = true; break;
        default: break;
        }
    }
    auto push = [&](auto& s) { s.pNext = head; head = &s; };
    if (!haveAs) push(ours.as);
    if (!haveRq) push(ours.rq);
    if (!v12) {   // (the 1.2 struct or the individual ones, never both)
        if (!haveBda) push(ours.bda);
        if (!haveTl) push(ours.timeline);
        if (!haveHqr) push(ours.hqr);
        if (!haveA64 && sup12.shaderBufferInt64Atomics) { ours.a64.shaderBufferInt64Atomics = VK_TRUE; push(ours.a64); }
        if (!haveDi && sup12.shaderSampledImageArrayNonUniformIndexing) { ours.di.shaderSampledImageArrayNonUniformIndexing = VK_TRUE; push(ours.di); }
    }
    if (!v13 && !haveSync2) push(ours.sync2);
    if (!features2) {
        if (ci.pEnabledFeatures) ours.core = *ci.pEnabledFeatures;
        widen(ours.core);
        ci.pEnabledFeatures = &ours.core;
    }
    return head;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice pd, const VkDeviceCreateInfo* info, const VkAllocationCallbacks* alloc, VkDevice* device) {
    InstanceData* inst;
    {
        std::lock_guard l{g_lock};
        inst = g_physdevs.count(pd) ? g_physdevs[pd] : nullptr;
    }
    auto* chain{const_cast<VkLayerDeviceCreateInfo*>(static_cast<const VkLayerDeviceCreateInfo*>(info->pNext))};
    while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && chain->function == VK_LAYER_LINK_INFO))
        chain = const_cast<VkLayerDeviceCreateInfo*>(static_cast<const VkLayerDeviceCreateInfo*>(chain->pNext));
    if (!chain || !inst) {
        log("device creation on an unknown physical device (%p): refused", static_cast<void*>(pd));
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    const PFN_vkGetInstanceProcAddr gipa{chain->u.pLayerInfo->pfnNextGetInstanceProcAddr};
    const PFN_vkGetDeviceProcAddr gdpa{chain->u.pLayerInfo->pfnNextGetDeviceProcAddr};
    chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;
    PFN_vkSetDeviceLoaderData setLoaderData{};
    for (auto* c{static_cast<const VkLayerDeviceCreateInfo*>(info->pNext)}; c; c = static_cast<const VkLayerDeviceCreateInfo*>(c->pNext))
        if (c->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && c->function == VK_LOADER_DATA_CALLBACK) setLoaderData = c->u.pfnSetDeviceLoaderData;
    const auto createDevice{reinterpret_cast<PFN_vkCreateDevice>(gipa(inst->instance, "vkCreateDevice"))};

    auto data{std::make_unique<DeviceData>()};
    data->physdev = pd;
    data->instance = inst;
    data->gdpa = gdpa;
    data->setLoaderData = setLoaderData;

    // ray tracing: a device of the game that presents and has acceleration structures and ray queries (NVIDIA RTX, AMD RDNA2+,
    // Intel Arc)
    std::vector<const char*> exts(info->ppEnabledExtensionNames, info->ppEnabledExtensionNames + info->enabledExtensionCount);
    bool rt{inst->config.enabled && inst->config.rtPrepare && setLoaderData && contains(exts, VK_KHR_SWAPCHAIN_EXTENSION_NAME)};
    if (rt && inst->apiVersion < VK_API_VERSION_1_2) { log("the game asked for Vulkan below 1.2: no ray tracing"); rt = false; }   // (the features are chained as 1.2 core)
    for (const char* e : { VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME })
        if (rt && !hasExtension(inst, pd, e)) { log("device lacks %s: no ray tracing", e); rt = false; }
    VkDeviceCreateInfo ci{*info};
    RtFeatures feats;
    std::vector<SavedStruct> saved;
    auto restore = [&] { for (auto& sv : saved) std::memcpy(sv.where, sv.bytes.data(), sv.bytes.size()); saved.clear(); };
    // the module's compute queue: one more queue in an async-compute family (compute without graphics), else in any compute
    // family with a queue left (the game may have taken every queue of one family)
    std::vector<VkDeviceQueueCreateInfo> queues(info->pQueueCreateInfos, info->pQueueCreateInfos + info->queueCreateInfoCount);
    std::vector<std::vector<float>> prios;
    prios.reserve(queues.size() + 1);
    if (rt) {
        uint32_t nf{0};
        inst->GetPhysicalDeviceQueueFamilyProperties(pd, &nf, nullptr);
        std::vector<VkQueueFamilyProperties> fams(nf);
        inst->GetPhysicalDeviceQueueFamilyProperties(pd, &nf, fams.data());
        auto addQueue = [&](uint32_t family) -> bool {
            for (auto& q : queues)
                if (q.queueFamilyIndex == family) {
                    if (q.queueCount >= fams[family].queueCount) return false;
                    data->computeIndex = q.queueCount;
                    prios.emplace_back(q.pQueuePriorities, q.pQueuePriorities + q.queueCount);
                    prios.back().push_back(1.0F);
                    q.queueCount++;
                    q.pQueuePriorities = prios.back().data();
                    return true;
                }
            prios.emplace_back(1, 1.0F);
            queues.push_back({ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, family, 1, prios.back().data() });
            data->computeIndex = 0;
            return true;
        };
        for (int pass = 0; pass < 2 && data->computeFamily == UINT32_MAX; pass++)
            for (uint32_t i = 0; i < nf && data->computeFamily == UINT32_MAX; i++)
                if ((fams[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && (pass == 1 || !(fams[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) && addQueue(i))
                    data->computeFamily = i;
        if (data->computeFamily == UINT32_MAX) { log("no free compute queue: no ray tracing"); rt = false; }
    }
    if (rt) {
        for (const char* e : { VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME })
            if (!contains(exts, e)) exts.push_back(e);
        for (const char* e : { VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME })   // (the module's barriers)
            if (hasExtension(inst, pd, e) && !contains(exts, e)) exts.push_back(e);
        ci.pNext = enableRtFeatures(inst, pd, ci, feats, saved);
        ci.enabledExtensionCount = static_cast<uint32_t>(exts.size());
        ci.ppEnabledExtensionNames = exts.data();
        ci.queueCreateInfoCount = static_cast<uint32_t>(queues.size());
        ci.pQueueCreateInfos = queues.data();
    }
    VkResult r{createDevice(pd, &ci, alloc, device)};
    restore();
    if (r != VK_SUCCESS && rt) {
        log("device creation with ray tracing failed (%d); retrying without", r);
        rt = false;
        r = createDevice(pd, info, alloc, device);
    }
    if (r != VK_SUCCESS) return r;
    data->device = *device;
#define X(n) data->n = reinterpret_cast<PFN_vk##n>(gdpa(*device, "vk" #n));
    Z12RAYS_DEVICE_FUNCS(X)
#undef X
    if (!data->CmdPipelineBarrier2KHR) data->CmdPipelineBarrier2KHR = reinterpret_cast<PFN_vkCmdPipelineBarrier2KHR>(gdpa(*device, "vkCmdPipelineBarrier2"));
    data->rtPrep = rt;
    if (rt) {
        data->GetDeviceQueue(*device, data->computeFamily, data->computeIndex, &data->computeQueue);
        setLoaderData(*device, data->computeQueue);
        rt::deviceCreated(data.get(), *device, gdpa);
        log("ray tracing ready on device %p (module queue: family %u)", static_cast<void*>(*device), data->computeFamily);
    }
    std::lock_guard l{g_lock};
    g_devices[dispatchKey(*device)] = std::move(data);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL DestroyDevice(VkDevice device, const VkAllocationCallbacks* alloc) {
    DeviceData* d{deviceOf(device)};
    if (!d) return;
    const auto destroy{d->DestroyDevice};
    capture::deviceDestroyed(d);
    rt::deviceDestroyed(d);
    {
        std::lock_guard l{g_lock};
        g_devices.erase(dispatchKey(device));
    }
    destroy(device, alloc);
}

// the game's queues with their families (the frame capture records its copy on the presenting queue)
VKAPI_ATTR void VKAPI_CALL GetDeviceQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* queue) {
    DeviceData* d{deviceOf(device)};
    d->GetDeviceQueue(device, family, index, queue);
    std::lock_guard l{g_lock};
    d->queueFamilies[*queue] = family;
}

VKAPI_ATTR void VKAPI_CALL GetDeviceQueue2(VkDevice device, const VkDeviceQueueInfo2* qi, VkQueue* queue) {
    DeviceData* d{deviceOf(device)};
    const auto next{reinterpret_cast<PFN_vkGetDeviceQueue2>(d->gdpa(device, "vkGetDeviceQueue2"))};
    next(device, qi, queue);
    std::lock_guard l{g_lock};
    d->queueFamilies[*queue] = qi->queueFamilyIndex;
}

VKAPI_ATTR VkResult VKAPI_CALL CreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR* info, const VkAllocationCallbacks* alloc,
                                                  VkSwapchainKHR* swapchain) {
    DeviceData* d{deviceOf(device)};
    const VkSwapchainCreateInfoKHR ci{capture::adjust(d, *info)};
    VkResult r{d->CreateSwapchainKHR(device, &ci, alloc, swapchain)};
    if (r == VK_SUCCESS) capture::swapchainCreated(d, *swapchain, ci);
    else if (ci.imageUsage != info->imageUsage) {   // (the added transfer use refused: the game's own request)
        r = d->CreateSwapchainKHR(device, info, alloc, swapchain);
        if (r == VK_SUCCESS) capture::swapchainCreated(d, *swapchain, *info);
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL DestroySwapchainKHR(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* alloc) {
    DeviceData* d{deviceOf(device)};
    capture::swapchainDestroyed(d, swapchain);
    d->DestroySwapchainKHR(device, swapchain, alloc);
}

VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit(VkQueue queue, uint32_t n, const VkSubmitInfo* submits, VkFence fence) {
    DeviceData* d{deviceOf(queue)};
    rt::onSubmit(d, n, submits);
    return d->QueueSubmit(queue, n, submits, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit2(VkQueue queue, uint32_t n, const VkSubmitInfo2* submits, VkFence fence) {
    DeviceData* d{deviceOf(queue)};
    rt::onSubmit2(d, n, submits);
    return (d->QueueSubmit2 ? d->QueueSubmit2 : d->QueueSubmit2KHR)(queue, n, submits, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR* info) {
    DeviceData* d{deviceOf(queue)};
    rt::onPresent(d);
    uint32_t family{0};
    {
        std::lock_guard l{g_lock};
        if (const auto it{d->queueFamilies.find(queue)}; it != d->queueFamilies.end()) family = it->second;
    }
    return capture::present(d, queue, family, info);
}

/* ---------------------------------------------------------------- proc addr */

PFN_vkVoidFunction instanceHook(std::string_view n) {
#define H(name, fn) if (n == name) return reinterpret_cast<PFN_vkVoidFunction>(fn);
    H("vkCreateInstance", CreateInstance) H("vkDestroyInstance", DestroyInstance) H("vkEnumeratePhysicalDevices", EnumeratePhysicalDevices)
    H("vkEnumeratePhysicalDeviceGroups", EnumeratePhysicalDeviceGroups) H("vkEnumeratePhysicalDeviceGroupsKHR", EnumeratePhysicalDeviceGroups)
    H("vkCreateDevice", CreateDevice)
#undef H
    return nullptr;
}

// the device functions hooked on the game's ray-traced device (the RT core's come first)
PFN_vkVoidFunction deviceHook(std::string_view n) {
#define H(name, fn) if (n == name) return reinterpret_cast<PFN_vkVoidFunction>(fn);
    H("vkDestroyDevice", DestroyDevice) H("vkGetDeviceQueue", GetDeviceQueue) H("vkGetDeviceQueue2", GetDeviceQueue2)
    H("vkCreateSwapchainKHR", CreateSwapchainKHR) H("vkDestroySwapchainKHR", DestroySwapchainKHR) H("vkQueuePresentKHR", QueuePresentKHR)
    H("vkQueueSubmit", QueueSubmit) H("vkQueueSubmit2", QueueSubmit2) H("vkQueueSubmit2KHR", QueueSubmit2)
#undef H
    return nullptr;
}

}   // namespace

extern "C" {

Z12RAYS_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL Z12RAYS_GetDeviceProcAddr(VkDevice device, const char* name);

Z12RAYS_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL Z12RAYS_GetInstanceProcAddr(VkInstance instance, const char* name) {
    const std::string_view n{name};
    if (const auto f{instanceHook(n)}) return f;
    if (n == "vkGetInstanceProcAddr") return reinterpret_cast<PFN_vkVoidFunction>(Z12RAYS_GetInstanceProcAddr);
    if (n == "vkGetDeviceProcAddr") return reinterpret_cast<PFN_vkVoidFunction>(Z12RAYS_GetDeviceProcAddr);
    if (!instance) return nullptr;
    InstanceData* d{instanceOf(instance)};
    if (!d) return nullptr;
    // (device functions asked for through the instance get the next layer's: the hooks are handed out per device, by
    // vkGetDeviceProcAddr, only for the device the RT core tracks)
    return d->gipa(instance, name);
}

Z12RAYS_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL Z12RAYS_GetDeviceProcAddr(VkDevice device, const char* name) {
    const std::string_view n{name};
    if (n == "vkGetDeviceProcAddr") return reinterpret_cast<PFN_vkVoidFunction>(Z12RAYS_GetDeviceProcAddr);
    DeviceData* d{deviceOf(device)};
    if (!d) return nullptr;
    // only the device the RT core tracks gets hooks (other devices of the process pass straight through); vkDestroyDevice is
    // hooked on every device so its state goes with it
    if (d->rtPrep && rt::tracksDevice(d)) {
        if (const auto f{rt::hook(name)}) return f;
        if (const auto f{deviceHook(n)}) return f;
    }
    if (n == "vkDestroyDevice") return reinterpret_cast<PFN_vkVoidFunction>(DestroyDevice);
    return d->gdpa(device, name);
}

Z12RAYS_EXPORT VKAPI_ATTR VkResult VKAPI_CALL Z12RAYS_NegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface* v) {
    if (v->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) return VK_ERROR_INITIALIZATION_FAILED;
    if (v->loaderLayerInterfaceVersion > 2) v->loaderLayerInterfaceVersion = 2;
    v->pfnGetInstanceProcAddr = Z12RAYS_GetInstanceProcAddr;
    v->pfnGetDeviceProcAddr = Z12RAYS_GetDeviceProcAddr;
    v->pfnGetPhysicalDeviceProcAddr = nullptr;
    return VK_SUCCESS;
}

}   // extern "C"
