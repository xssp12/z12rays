// spvcheck: create Z12RAYS's compute pipelines on any Vulkan driver, to catch shaders a driver rejects or miscompiles before
// they reach a game. The descriptor set layouts come from each module's own SPIR-V (set/binding decorations and types),
// so the RT kernels, which carry the game's declarations, need no game. Typical use, Mesa's CPU driver (it shares its
// shader front end with RADV and ANV):
//   VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json spvcheck ~/.local/lib/z12rays/z12rays_rt_fog.spv:z12rays_fog_main ...
// Where the driver has VK_KHR_pipeline_executable_properties, each pipeline's statistics follow (registers, local memory:
// a kernel's occupancy and spills; NVIDIA's Local Memory Size carries 2^36 over the bytes, 68719476736 for none).
// Exit status: the number of modules that failed.
#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace {
struct Var { uint32_t set{UINT32_MAX}, binding{UINT32_MAX}, type{}, storage{}; };

bool reflect(const std::vector<uint32_t>& w, std::map<uint32_t, std::map<uint32_t, VkDescriptorSetLayoutBinding>>& sets, uint32_t& pushSize,
             std::string& err) {
    if (w.size() < 5 || w[0] != 0x07230203) { err = "not SPIR-V"; return false; }
    std::map<uint32_t, std::vector<uint32_t>> types;   // id -> instruction words (OpType*)
    std::map<uint32_t, uint64_t> consts;
    std::map<uint32_t, Var> vars;
    std::map<uint32_t, bool> block, bufferBlock;
    std::map<uint32_t, uint32_t> memberMaxEnd;          // struct id -> highest member offset seen (push constant size estimate)
    for (size_t i = 5; i < w.size();) {
        const uint16_t op{uint16_t(w[i] & 0xFFFF)}, len{uint16_t(w[i] >> 16)};
        if (!len || i + len > w.size()) break;
        const uint32_t* a{&w[i + 1]};
        switch (op) {
        case 71:   // OpDecorate
            if (a[1] == 34) vars[a[0]].set = a[2];
            if (a[1] == 33) vars[a[0]].binding = a[2];
            if (a[1] == 2) block[a[0]] = true;
            if (a[1] == 3) bufferBlock[a[0]] = true;
            break;
        case 72:   // OpMemberDecorate
            if (a[2] == 35) memberMaxEnd[a[0]] = std::max(memberMaxEnd[a[0]], a[3] + 16);   // Offset (+16: the member's size, at most a vec4)
            break;
        case 43: if (len >= 4) consts[a[1]] = a[2]; break;   // OpConstant
        case 59: vars[a[1]].type = a[0]; vars[a[1]].storage = a[2]; break;   // OpVariable: result type, id, storage class
        default:
            if ((op >= 19 && op <= 39) || op == 5341) types[a[0]] = std::vector<uint32_t>(w.begin() + i, w.begin() + i + len);
        }
        i += len;
    }
    auto ins = [&](uint32_t id) -> const std::vector<uint32_t>* { auto it{types.find(id)}; return it == types.end() ? nullptr : &it->second; };
    pushSize = 0;
    for (auto& [id, v] : vars) {
        const auto* ptr{ins(v.type)};
        if (!ptr || (ptr->at(0) & 0xFFFF) != 32) continue;   // OpTypePointer
        uint32_t t{ptr->at(3)}, count{1};
        if (v.storage == 9) { pushSize = std::max(pushSize, memberMaxEnd[t]); continue; }   // PushConstant
        if (v.set == UINT32_MAX || v.binding == UINT32_MAX) continue;
        const auto* ti{ins(t)};
        for (int k = 0; k < 4 && ti; k++) {   // arrays
            const uint16_t top{uint16_t(ti->at(0) & 0xFFFF)};
            if (top == 28) { count *= uint32_t(consts[ti->at(3)]); t = ti->at(2); ti = ins(t); }   // OpTypeArray
            else if (top == 29) { count *= 16; t = ti->at(2); ti = ins(t); }                        // OpTypeRuntimeArray
            else break;
        }
        if (!ti) continue;
        VkDescriptorType dt{VK_DESCRIPTOR_TYPE_MAX_ENUM};
        const uint16_t top{uint16_t(ti->at(0) & 0xFFFF)};
        if (top == 25) {   // OpTypeImage: sampled type, dim, depth, arrayed, ms, sampled, format
            const bool buffer{ti->at(3) == 5};
            dt = ti->at(8) == 2 ? (buffer ? VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)
                                : (buffer ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
        } else if (top == 26) dt = VK_DESCRIPTOR_TYPE_SAMPLER;
        else if (top == 27) dt = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        else if (top == 5341) dt = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        else if (top == 30) dt = (v.storage == 12 || bufferBlock[t]) ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        if (dt == VK_DESCRIPTOR_TYPE_MAX_ENUM) continue;
        sets[v.set][v.binding] = { v.binding, dt, count, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    }
    return true;
}
}   // namespace

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: spvcheck file.spv[:entry] ...\n"); return 1; }
    const VkApplicationInfo app{ VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "spvcheck", 1, nullptr, 0, VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app };
    VkInstance inst{};
    if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) { std::fprintf(stderr, "no Vulkan instance\n"); return 1; }
    uint32_t n{0};
    vkEnumeratePhysicalDevices(inst, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n);
    vkEnumeratePhysicalDevices(inst, &n, pds.data());
    if (!n) { std::fprintf(stderr, "no device\n"); return 1; }
    VkPhysicalDevice pd{pds[0]};
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(pd, &props);
    // every feature Z12RAYS's shaders may use, as far as the device has it (as the layer enables them)
    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR pe{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR };
    VkPhysicalDeviceRayQueryFeaturesKHR rq{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR, &pe };
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR, &rq };
    VkPhysicalDeviceVulkan13Features f13{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &as };
    VkPhysicalDeviceVulkan12Features f12{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &f13 };
    VkPhysicalDeviceFeatures2 f2{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f12 };
    vkGetPhysicalDeviceFeatures2(pd, &f2);
    std::printf("device: %s (Vulkan %u.%u), rayQuery %u, int64 %u, int64 buffer atomics %u, non-uniform sampled arrays %u, storage extended formats %u\n",
        props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion), VK_API_VERSION_MINOR(props.apiVersion), rq.rayQuery, f2.features.shaderInt64,
        f12.shaderBufferInt64Atomics, f12.shaderSampledImageArrayNonUniformIndexing, f2.features.shaderStorageImageExtendedFormats);
    const float prio{1.0f};
    const VkDeviceQueueCreateInfo qci{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &prio };
    std::vector<const char*> exts;
    uint32_t en{0};
    vkEnumerateDeviceExtensionProperties(pd, nullptr, &en, nullptr);
    std::vector<VkExtensionProperties> ep(en);
    vkEnumerateDeviceExtensionProperties(pd, nullptr, &en, ep.data());
    bool stats{false};
    for (const char* e : { VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
                           VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME })
        for (auto& p : ep) if (std::strcmp(p.extensionName, e) == 0) { exts.push_back(e); if (std::strcmp(e, VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME) == 0) stats = true; }
    if (!stats) pe.pNext = nullptr, rq.pNext = nullptr;   // (the feature struct only with its extension)
    stats = stats && pe.pipelineExecutableInfo;
    VkDeviceCreateInfo dci{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, 1, &qci, 0, nullptr, uint32_t(exts.size()), exts.data(), nullptr };
    VkDevice dev{};
    if (vkCreateDevice(pd, &dci, nullptr, &dev) != VK_SUCCESS) { std::fprintf(stderr, "device creation failed\n"); return 1; }
    const auto getExecs{stats ? reinterpret_cast<PFN_vkGetPipelineExecutablePropertiesKHR>(vkGetDeviceProcAddr(dev, "vkGetPipelineExecutablePropertiesKHR")) : nullptr};
    const auto getStats{stats ? reinterpret_cast<PFN_vkGetPipelineExecutableStatisticsKHR>(vkGetDeviceProcAddr(dev, "vkGetPipelineExecutableStatisticsKHR")) : nullptr};
    int failed{0};
    for (int i = 1; i < argc; i++) {
        std::string arg{argv[i]}, entry{"main"};
        if (auto c{arg.rfind(':')}; c != std::string::npos && c > 1) { entry = arg.substr(c + 1); arg = arg.substr(0, c); }
        std::ifstream f(arg, std::ios::binary);
        std::vector<char> bytes((std::istreambuf_iterator<char>(f)), {});
        std::vector<uint32_t> w(bytes.size() / 4);
        std::memcpy(w.data(), bytes.data(), w.size() * 4);
        std::map<uint32_t, std::map<uint32_t, VkDescriptorSetLayoutBinding>> sets;
        uint32_t push{0};
        std::string err;
        if (!reflect(w, sets, push, err)) { std::printf("FAIL %s: %s\n", arg.c_str(), err.c_str()); failed++; continue; }
        const uint32_t nsets{sets.empty() ? 0 : sets.rbegin()->first + 1};
        std::vector<VkDescriptorSetLayout> layouts(nsets);
        bool ok{true};
        for (uint32_t s = 0; s < nsets; s++) {
            std::vector<VkDescriptorSetLayoutBinding> b;
            if (sets.count(s)) for (auto& [k, v] : sets[s]) b.push_back(v);
            const VkDescriptorSetLayoutCreateInfo li{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, uint32_t(b.size()), b.data() };
            if (vkCreateDescriptorSetLayout(dev, &li, nullptr, &layouts[s]) != VK_SUCCESS) { std::printf("FAIL %s: set %u layout\n", arg.c_str(), s); ok = false; }
        }
        if (!ok) { failed++; continue; }
        push = std::min(push, props.limits.maxPushConstantsSize);
        const VkPushConstantRange pr{ VK_SHADER_STAGE_COMPUTE_BIT, 0, push };
        const VkPipelineLayoutCreateInfo pli{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, nsets, layouts.data(), push ? 1u : 0u, &pr };
        VkPipelineLayout pl{};
        vkCreatePipelineLayout(dev, &pli, nullptr, &pl);
        const VkShaderModuleCreateInfo mi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, w.size() * 4, w.data() };
        VkShaderModule sm{};
        VkResult r{vkCreateShaderModule(dev, &mi, nullptr, &sm)};
        VkPipeline pipe{};
        if (r == VK_SUCCESS) {
            const VkComputePipelineCreateInfo ci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, getStats ? VkPipelineCreateFlags(VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR) : 0,
                { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, entry.c_str() }, pl };
            r = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &pipe);
        }
        uint32_t nb{0};
        for (auto& [s, m] : sets) nb += uint32_t(m.size());
        std::printf("%s %s:%s (%u sets, %u bindings, %u B push constants): %d\n", r == VK_SUCCESS ? "ok  " : "FAIL", arg.c_str(), entry.c_str(), nsets, nb, push, r);
        if (r != VK_SUCCESS) failed++;
        if (pipe && getExecs && getStats) {   // the driver's own figures for each executable (NVIDIA: registers, shared/local memory)
            const VkPipelineInfoKHR pi{ VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, nullptr, pipe };
            uint32_t ne{0};
            getExecs(dev, &pi, &ne, nullptr);
            for (uint32_t e = 0; e < ne; e++) {
                const VkPipelineExecutableInfoKHR ei{ VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, nullptr, pipe, e };
                uint32_t ns{0};
                getStats(dev, &ei, &ns, nullptr);
                std::vector<VkPipelineExecutableStatisticKHR> st(ns, { VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR });
                getStats(dev, &ei, &ns, st.data());
                std::string line;
                for (const auto& x : st) {
                    char b[160];
                    if (x.format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR) std::snprintf(b, sizeof b, "%s %u", x.name, x.value.b32);
                    else if (x.format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR) std::snprintf(b, sizeof b, "%s %lld", x.name, static_cast<long long>(x.value.i64));
                    else if (x.format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR) std::snprintf(b, sizeof b, "%s %llu", x.name, static_cast<unsigned long long>(x.value.u64));
                    else std::snprintf(b, sizeof b, "%s %.2f", x.name, x.value.f64);
                    line += (line.empty() ? "" : ", ") + std::string(b);
                }
                std::printf("      %s\n", line.c_str());
            }
        }
        if (pipe) vkDestroyPipeline(dev, pipe, nullptr);
        if (sm) vkDestroyShaderModule(dev, sm, nullptr);
        vkDestroyPipelineLayout(dev, pl, nullptr);
        for (auto l : layouts) vkDestroyDescriptorSetLayout(dev, l, nullptr);
    }
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(inst, nullptr);
    return failed;
}
