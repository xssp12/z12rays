// Layer state: per-instance and per-device dispatch tables (the functions of the next layer or the driver).
#pragma once

#include "config.hpp"

#include <vulkan/vk_layer.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace z12rays {

#define Z12RAYS_INSTANCE_FUNCS(X) \
    X(DestroyInstance) X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties) \
    X(GetPhysicalDeviceProperties) X(EnumerateDeviceExtensionProperties) X(GetPhysicalDeviceFeatures2) \
    X(GetPhysicalDeviceFormatProperties) X(GetPhysicalDeviceSurfaceCapabilitiesKHR)

// what the layer itself calls (presents, submits, frame capture) and what the RT module calls through DeviceData
#define Z12RAYS_DEVICE_FUNCS(X) \
    X(DestroyDevice) X(GetDeviceQueue) X(CreateSwapchainKHR) X(DestroySwapchainKHR) X(GetSwapchainImagesKHR) \
    X(QueuePresentKHR) X(QueueSubmit) X(QueueSubmit2) X(QueueSubmit2KHR) X(DeviceWaitIdle) \
    X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindImageMemory) \
    X(CreateImageView) X(DestroyImageView) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(BindBufferMemory) \
    X(MapMemory) X(UnmapMemory) X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) \
    X(EndCommandBuffer) X(CmdPipelineBarrier) X(CmdPipelineBarrier2KHR) X(CmdCopyImageToBuffer) X(CmdDispatch) \
    X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdFillBuffer) X(CmdClearColorImage) \
    X(CreateShaderModule) X(DestroyShaderModule) X(CreateComputePipelines) X(DestroyPipeline) X(CreateDescriptorSetLayout) \
    X(DestroyDescriptorSetLayout) X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateDescriptorPool) \
    X(DestroyDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CreateSampler) X(DestroySampler) \
    X(CreateSemaphore) X(DestroySemaphore) X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences) \
    X(CreateQueryPool) X(DestroyQueryPool) X(ResetQueryPool) X(GetQueryPoolResults)

struct InstanceData {
    VkInstance instance{};
    PFN_vkGetInstanceProcAddr gipa{};
#define X(n) PFN_vk##n n{};
    Z12RAYS_INSTANCE_FUNCS(X)
#undef X
    Config config;
    uint32_t apiVersion{};   // what the app asked for at vkCreateInstance
};

struct DeviceData {
    VkDevice device{};
    VkPhysicalDevice physdev{};
    InstanceData* instance{};
    PFN_vkGetDeviceProcAddr gdpa{};
    PFN_vkSetDeviceLoaderData setLoaderData{};
#define X(n) PFN_vk##n n{};
    Z12RAYS_DEVICE_FUNCS(X)
#undef X
    bool rtPrep{false};   // the RT extensions and features were enabled: the RT core tracks this device
    // a queue of the layer's own for the RT module's work outside the game's frame (scene decode, BVH builds, set-up):
    // async compute where the device has it
    uint32_t computeFamily{UINT32_MAX}, computeIndex{0};
    VkQueue computeQueue{};
    std::mutex submitMutex;   // (computeQueue: the module submits from the present thread, the layer's workers never do; kept for safety)
    std::unordered_map<VkQueue, uint32_t> queueFamilies;   // the game's queues (under the layer's lock)
};

/// The loader's dispatch key of a dispatchable handle (instance, physical device, device, queue, command buffer).
inline void* dispatchKey(const void* handle) { return *static_cast<void* const*>(handle); }

}   // namespace z12rays
