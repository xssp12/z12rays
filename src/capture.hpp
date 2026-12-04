// Frame capture (capture=N in the config, live): the next N presented images are copied on the presenting queue and
// written as raw pixels to ~/.cache/z12rays-capture/<time>/<i>.raw with an info.txt (width, height, Vulkan format). For bug
// reports and image comparisons: the copy is exactly what the game presents (10-bit PQ in HDR10, 8-bit in SDR).
#pragma once

#include "dispatch.hpp"

namespace z12rays::capture {

/// The swapchain create info with transfer-source use added when the surface allows it (needed to copy its images).
VkSwapchainCreateInfoKHR adjust(DeviceData* d, const VkSwapchainCreateInfoKHR& info);
void swapchainCreated(DeviceData* d, VkSwapchainKHR sc, const VkSwapchainCreateInfoKHR& info);
void swapchainDestroyed(DeviceData* d, VkSwapchainKHR sc);
void deviceDestroyed(DeviceData* d);

/// Presents (capturing first if a capture is running or was just requested).
VkResult present(DeviceData* d, VkQueue queue, uint32_t family, const VkPresentInfoKHR* info);

}   // namespace z12rays::capture
