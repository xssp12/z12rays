#include "capture.hpp"

#include "platform.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace z12rays::capture {

namespace {

constexpr uint32_t kMaxFrames{64};
constexpr uint64_t kConfigPoll{30};   // presents between looks at the config file's time stamp

struct Swapchain {
    VkFormat format{};
    VkExtent2D extent{};
    std::vector<VkImage> images;
    bool copyable{false};   // created with transfer-source use
};

struct Frame {
    VkBuffer buf{};
    VkDeviceMemory mem{};
    void* map{};
    VkCommandBuffer cb{};
    VkSemaphore done{};
    VkFence fence{};
};

// a capture in progress: one host-visible buffer per frame, filled by a copy recorded on the presenting queue
struct Run {
    DeviceData* d{};
    VkSwapchainKHR sc{};
    VkFormat format{};
    VkExtent2D extent{};
    VkDeviceSize bytes{};
    VkCommandPool pool{};
    std::vector<Frame> frames;
    uint32_t next{0};
};

std::mutex g_mu;
std::unordered_map<VkSwapchainKHR, Swapchain> g_swapchains;
std::unique_ptr<Run> g_run;
uint64_t g_presents{0};
int64_t g_configTime{-1};
uint32_t g_lastValue{0};
bool g_seeded{false};

uint32_t bytesPerPixel(VkFormat f) {
    switch (f) {
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        return 4;
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        return 8;
    default:
        return 0;
    }
}

uint32_t memoryType(DeviceData* d, uint32_t bits) {
    VkPhysicalDeviceMemoryProperties mp{};
    d->instance->GetPhysicalDeviceMemoryProperties(d->physdev, &mp);
    const VkMemoryPropertyFlags want[2]{ VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT };
    for (const VkMemoryPropertyFlags w : want)
        for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
            if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & w) == w) return i;
    return UINT32_MAX;
}

void freeRun(Run& r) {
    DeviceData* d{r.d};
    std::vector<VkFence> fences;   // (the submitted frames' copies; the others were never submitted, their fences never signal)
    for (uint32_t i = 0; i < r.next && i < r.frames.size(); i++) fences.push_back(r.frames[i].fence);
    if (!fences.empty() && d->WaitForFences(d->device, uint32_t(fences.size()), fences.data(), VK_TRUE, 5'000'000'000ull) != VK_SUCCESS) {
        log("capture: copies not finished after 5 s; their buffers are left allocated");
        r.frames.clear(); r.pool = VK_NULL_HANDLE;   // (leaked rather than freed under the GPU)
        return;
    }
    for (Frame& f : r.frames) {
        if (f.map) d->UnmapMemory(d->device, f.mem);
        if (f.buf) d->DestroyBuffer(d->device, f.buf, nullptr);
        if (f.mem) d->FreeMemory(d->device, f.mem, nullptr);
        if (f.done) d->DestroySemaphore(d->device, f.done, nullptr);
        if (f.fence) d->DestroyFence(d->device, f.fence, nullptr);
    }
    if (r.pool) d->DestroyCommandPool(d->device, r.pool, nullptr);
    r.frames.clear();
    r.pool = VK_NULL_HANDLE;
}

std::unique_ptr<Run> startRun(DeviceData* d, VkSwapchainKHR sc, const Swapchain& s, uint32_t family, uint32_t n) {
    const uint32_t bpp{bytesPerPixel(s.format)};
    if (!s.copyable || !bpp) {
        log("capture: swapchain format %d not capturable (or no transfer-source use)", int(s.format));
        return nullptr;
    }
    auto r{std::make_unique<Run>()};
    r->d = d; r->sc = sc; r->format = s.format; r->extent = s.extent;
    r->bytes = VkDeviceSize(s.extent.width) * s.extent.height * bpp;
    const VkCommandPoolCreateInfo pci{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, family };
    bool ok{d->CreateCommandPool(d->device, &pci, nullptr, &r->pool) == VK_SUCCESS};
    r->frames.resize(n);
    for (Frame& f : r->frames) {
        if (!ok) break;
        const VkBufferCreateInfo bci{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, r->bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE };
        ok = d->CreateBuffer(d->device, &bci, nullptr, &f.buf) == VK_SUCCESS;
        VkMemoryRequirements mr{};
        if (ok) d->GetBufferMemoryRequirements(d->device, f.buf, &mr);
        const uint32_t type{ok ? memoryType(d, mr.memoryTypeBits) : UINT32_MAX};
        const VkMemoryAllocateInfo mai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, type };
        ok = ok && type != UINT32_MAX && d->AllocateMemory(d->device, &mai, nullptr, &f.mem) == VK_SUCCESS;
        ok = ok && d->BindBufferMemory(d->device, f.buf, f.mem, 0) == VK_SUCCESS;
        ok = ok && d->MapMemory(d->device, f.mem, 0, VK_WHOLE_SIZE, 0, &f.map) == VK_SUCCESS;
        const VkCommandBufferAllocateInfo cai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, r->pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
        ok = ok && d->AllocateCommandBuffers(d->device, &cai, &f.cb) == VK_SUCCESS;
        if (ok) d->setLoaderData(d->device, f.cb);
        const VkSemaphoreCreateInfo sci{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        ok = ok && d->CreateSemaphore(d->device, &sci, nullptr, &f.done) == VK_SUCCESS;
        const VkFenceCreateInfo fci{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        ok = ok && d->CreateFence(d->device, &fci, nullptr, &f.fence) == VK_SUCCESS;
    }
    if (!ok) {
        log("capture: could not allocate %u frames of %llu bytes", n, static_cast<unsigned long long>(r->bytes));
        freeRun(*r);
        return nullptr;
    }
    log("capture: recording %u frames (%ux%u, format %d)", n, s.extent.width, s.extent.height, int(s.format));
    return r;
}

// the finished run's pixels to disk, off the present path
void writeRun(Run& r) {
    std::vector<std::vector<uint8_t>> pixels;
    pixels.reserve(r.frames.size());
    for (const Frame& f : r.frames) {
        const auto* p{static_cast<const uint8_t*>(f.map)};
        pixels.emplace_back(p, p + r.bytes);
    }
    const auto now{std::chrono::system_clock::now()};
    const std::time_t t{std::chrono::system_clock::to_time_t(now)};
    char stamp[32]{};
    if (const std::tm* tm{std::localtime(&t)}) std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", tm);
    const long ms{long(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000)};
    char name[48];
    std::snprintf(name, sizeof name, "%s-%03ld", stamp, ms);
    const std::string dir{plat::cacheDir() + "z12rays-capture/" + name};
    const VkExtent2D ext{r.extent};
    const VkFormat fmt{r.format};
    std::thread([dir, ext, fmt, pixels = std::move(pixels)] {
        if (!plat::makeDirs(dir)) { log("capture: cannot create %s", dir.c_str()); return; }
        for (size_t i = 0; i < pixels.size(); i++)
            if (std::FILE* f{plat::fopen(dir + "/" + std::to_string(i) + ".raw", "wb")}) {
                std::fwrite(pixels[i].data(), 1, pixels[i].size(), f);
                std::fclose(f);
            }
        if (std::FILE* f{plat::fopen(dir + "/info.txt", "w")}) {
            std::fprintf(f, "width %u\nheight %u\nformat %d\nframes %zu\n", ext.width, ext.height, int(fmt), pixels.size());
            std::fclose(f);
        }
        log("capture written: %s", dir.c_str());
    }).detach();
}

// a change of capture=N in the config (N > 0) starts a run; the value at the first present is the baseline
uint32_t requested(DeviceData* d) {
    if (!g_seeded) { g_seeded = true; g_lastValue = d->instance->config.capture; g_configTime = plat::mtime(configPath()); return 0; }
    if (g_presents % kConfigPoll) return 0;
    const int64_t t{plat::mtime(configPath())};
    if (t == g_configTime) return 0;
    g_configTime = t;
    const uint32_t v{loadConfig().capture};
    if (v == g_lastValue) return 0;
    g_lastValue = v;
    return std::min(v, kMaxFrames);
}

}   // namespace

VkSwapchainCreateInfoKHR adjust(DeviceData* d, const VkSwapchainCreateInfoKHR& info) {
    VkSwapchainCreateInfoKHR ci{info};
    VkSurfaceCapabilitiesKHR caps{};
    if (d->instance->GetPhysicalDeviceSurfaceCapabilitiesKHR
        && d->instance->GetPhysicalDeviceSurfaceCapabilitiesKHR(d->physdev, info.surface, &caps) == VK_SUCCESS
        && (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))
        ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    return ci;
}

void swapchainCreated(DeviceData* d, VkSwapchainKHR sc, const VkSwapchainCreateInfoKHR& info) {
    Swapchain s;
    s.format = info.imageFormat;
    s.extent = info.imageExtent;
    s.copyable = (info.imageUsage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    uint32_t n{0};
    d->GetSwapchainImagesKHR(d->device, sc, &n, nullptr);
    s.images.resize(n);
    d->GetSwapchainImagesKHR(d->device, sc, &n, s.images.data());
    std::lock_guard l{g_mu};
    g_swapchains[sc] = std::move(s);
}

void swapchainDestroyed(DeviceData*, VkSwapchainKHR sc) {
    std::lock_guard l{g_mu};
    g_swapchains.erase(sc);
    if (g_run && g_run->sc == sc) { freeRun(*g_run); g_run.reset(); }
}

void deviceDestroyed(DeviceData* d) {
    std::lock_guard l{g_mu};
    if (g_run && g_run->d == d) { freeRun(*g_run); g_run.reset(); }
}

VkResult present(DeviceData* d, VkQueue queue, uint32_t family, const VkPresentInfoKHR* info) {
    std::unique_lock l{g_mu};
    g_presents++;
    const uint32_t want{requested(d)};
    if (want && !g_run && info->swapchainCount == 1) {
        const auto it{g_swapchains.find(info->pSwapchains[0])};
        if (it != g_swapchains.end()) g_run = startRun(d, info->pSwapchains[0], it->second, family, want);
    }
    if (!g_run || g_run->d != d || info->swapchainCount != 1 || info->pSwapchains[0] != g_run->sc) {
        l.unlock();
        return d->QueuePresentKHR(queue, info);
    }
    const auto sit{g_swapchains.find(g_run->sc)};
    const uint32_t index{info->pImageIndices[0]};
    if (sit == g_swapchains.end() || index >= sit->second.images.size()) {
        l.unlock();
        return d->QueuePresentKHR(queue, info);
    }
    Run& r{*g_run};
    Frame& f{r.frames[r.next]};
    const VkImage img{sit->second.images[index]};
    const VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    d->BeginCommandBuffer(f.cb, &bi);
    VkImageMemoryBarrier b{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    d->CmdPipelineBarrier(f.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    const VkBufferImageCopy region{ 0, 0, 0, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { 0, 0, 0 }, { r.extent.width, r.extent.height, 1 } };
    d->CmdCopyImageToBuffer(f.cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, f.buf, 1, &region);
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; b.dstAccessMask = 0;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    d->CmdPipelineBarrier(f.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    d->EndCommandBuffer(f.cb);
    const std::vector<VkPipelineStageFlags> stages(info->waitSemaphoreCount, VK_PIPELINE_STAGE_TRANSFER_BIT);
    const VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, info->waitSemaphoreCount, info->pWaitSemaphores, stages.data(), 1, &f.cb, 1, &f.done };
    VkPresentInfoKHR pi{*info};
    if (d->QueueSubmit(queue, 1, &si, f.fence) == VK_SUCCESS) {   // the present waits for the copy instead of the game's semaphores
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &f.done;
        r.next++;
    } else {
        log("capture: copy submit failed; capture stopped");
        freeRun(r);
        g_run.reset();
        l.unlock();
        return d->QueuePresentKHR(queue, info);
    }
    const VkResult res{d->QueuePresentKHR(queue, &pi)};
    if (r.next == r.frames.size()) {
        std::vector<VkFence> fences;
        for (const Frame& fr : r.frames) fences.push_back(fr.fence);
        d->WaitForFences(d->device, uint32_t(fences.size()), fences.data(), VK_TRUE, 5'000'000'000ull);
        writeRun(r);
        freeRun(r);
        g_run.reset();
    }
    return res;
}

}   // namespace z12rays::capture
