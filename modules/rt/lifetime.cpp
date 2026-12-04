// Lifetime of the ray-tracing state: init (the game's passes found, Z12RAYS's replacements built), adoption of rebuilt game
// pipelines, the material CBV table, stop and shutdown.
#include "rt_internal.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <thread>

using namespace z12rays::rt;

namespace z12rays::rtmod {

constexpr uint64_t kSssrHash{0xc2b2fb4e06d520a3ULL};   // FFX SSSR intersection (BeamNG 0.40.6)
constexpr uint32_t kGiMaxW{1600}, kGiMaxH{900};          // bounce light images (half resolution of up to 3200 x 1800, quarter of 6400 x 3600)
constexpr uint32_t kCacheEntries{1u << 20};   // world light cache entries (32 B each: 32 MB)

std::mutex g_reflectMu;
R r;

static std::vector<uint32_t> layoutSig(Core& c, VkPipelineLayout l);
static void clearGiImages(Host* h);

// The kernels' pipelines take the driver seconds to create when it has them cached, and minutes on the first start after
// an install or a driver update. reflectInit created them on the present thread holding g_reflectMu, which every hook of
// the game's threads takes: the game froze until they were done. Now reflectInit runs on a worker (reflectInitStart) that
// holds g_reflectMu except while the driver compiles (createComputePipe), so the game keeps rendering with its own passes
// (nothing is substituted before r.init) until reflectFrame sees the worker finished (reflectInitFinish). The worker only
// creates objects and pipelines: it records and submits no GPU work (the bounce light images are cleared by
// reflectInitFinish). The module's queue is an extra queue in the game's compute family; submitted to from the worker while
// the game submitted from its render thread, the game's channel faulted (NVRM Xid 32 and 13, the game hung), twice in two
// starts in AI-driving mode. Every submission stays on the present thread, as before.
static thread_local std::unique_lock<std::mutex>* t_initLock;   // (set on the worker only)
static std::thread* s_initThread;      // (never destroyed: a process that exits during an init must not abort on it)
static std::atomic<int> s_initState{0};
static std::atomic<bool> s_exiting{false};   // (exit() without a device teardown: atexit runs before this library's globals go)

VkResult createComputePipe(Host* h, const VkComputePipelineCreateInfo& ci, VkPipeline* out) {
    DeviceData& d{*h->d};
    std::unique_lock<std::mutex>* lk{t_initLock};
    if (lk) lk->unlock();   // (the init's own state is not touched by anyone else meanwhile: r.init is still false)
    const VkResult res{d.CreateComputePipelines(d.device, VK_NULL_HANDLE, 1, &ci, nullptr, out)};
    if (lk && s_exiting.load()) for (;;) std::this_thread::sleep_for(std::chrono::hours(1));   // (the process is exiting: touch nothing more)
    if (lk) lk->lock();
    return res;
}

int reflectInitState() { return s_initState.load(); }

void reflectInitStart(Host* h) {
    static const bool atExit{std::atexit([] { s_exiting.store(true); }) == 0};
    (void)atExit;
    s_initState.store(1);
    s_initThread = new std::thread([h] {
        std::unique_lock lk{g_reflectMu};
        t_initLock = &lk;
        const auto t0{std::chrono::steady_clock::now()};
        const bool ok{reflectInit(h)};
        t_initLock = nullptr;
        h->log("reflections: pipelines built in the background in %.1f s%s", std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(),
            ok ? "" : " (init failed)");
        lk.unlock();
        s_initState.store(ok ? 2 : 3);
    });
}

// a finished init takes effect (the caller does not hold g_reflectMu): its result, or false while none is finished. wait:
// join a running one first (the module is unloading: the worker's code is in this library)
bool reflectInitFinish(Host* h, bool wait) {
    const int st{wait && s_initThread ? (s_initThread->join(), s_initState.load()) : s_initState.load()};
    if (st < 2) return false;
    if (s_initThread) {
        if (s_initThread->joinable()) s_initThread->join();
        delete s_initThread;
        s_initThread = nullptr;
    }
    s_initState.store(0);
    if (st == 3) {
        reflectShutdown(h); r.failed = true;
        r.failedAtNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        return false;
    }
    std::lock_guard rl{g_reflectMu};
    if (r.giClearPending) clearGiImages(h);
    r.init = true;
    updateCbvTable(h);
    return true;
}

// the bounce light images: to GENERAL, cleared, bound in every slot's set 6 (the present thread; caller holds g_reflectMu)
static void clearGiImages(Host* h) {
    DeviceData& d{*h->d};
    VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    d.BeginCommandBuffer(r.scb, &bi);
    VkImageMemoryBarrier2 ib[2]{};
    for (int i = 0; i < 2; i++)
        ib[i] = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
            r.giImg[i], { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VkDependencyInfo di{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 2, ib };
    d.CmdPipelineBarrier2KHR(r.scb, &di);
    const VkClearColorValue zero{};
    const VkImageSubresourceRange rng{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    for (int i = 0; i < 2; i++) d.CmdClearColorImage(r.scb, r.giImg[i], VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rng);
    barrier(h, r.scb, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
    d.EndCommandBuffer(r.scb);
    VkSubmitInfo si2{ VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &r.scb, 0, nullptr };
    d.ResetFences(d.device, 1, &r.sfence);
    { std::lock_guard l{d.submitMutex}; d.QueueSubmit(d.computeQueue, 1, &si2, r.sfence); }
    d.WaitForFences(d.device, 1, &r.sfence, VK_TRUE, UINT64_MAX);
    d.ResetFences(d.device, 1, &r.sfence);
    VkDescriptorImageInfo gii[2]{ { VK_NULL_HANDLE, r.giView[0], VK_IMAGE_LAYOUT_GENERAL }, { VK_NULL_HANDLE, r.giView[1], VK_IMAGE_LAYOUT_GENERAL } };
    for (Slot& sl : r.slots) {
        VkWriteDescriptorSet gw{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sl.set6, 10, 0, 2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, gii, nullptr, nullptr };
        d.UpdateDescriptorSets(d.device, 1, &gw, 0, nullptr);
    }
    r.giReady = true;
    r.giClearPending = false;
}

bool reflectInit(Host* h) {
    DeviceData& d{*h->d};
    Core& c{*h->core};
    r.fill = reinterpret_cast<PFN_vkCmdFillBuffer>(d.gdpa(d.device, "vkCmdFillBuffer"));
    r.copy = reinterpret_cast<PFN_vkCmdCopyBuffer>(d.gdpa(d.device, "vkCmdCopyBuffer"));
    r.ts = reinterpret_cast<PFN_vkCmdWriteTimestamp>(d.gdpa(d.device, "vkCmdWriteTimestamp"));
    r.qreset = reinterpret_cast<PFN_vkCmdResetQueryPool>(d.gdpa(d.device, "vkCmdResetQueryPool"));
    {
        VkQueryPoolCreateInfo qi{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, kQueries * kSlots };
        d.CreateQueryPool(d.device, &qi, nullptr, &r.qp);
        if (r.qp && d.ResetQueryPool) d.ResetQueryPool(d.device, r.qp, 0, qi.queryCount);   // (never read a query before its first reset)
        VkPhysicalDeviceProperties pp{};
        d.instance->GetPhysicalDeviceProperties(d.physdev, &pp);
        r.tsPeriod = pp.limits.timestampPeriod;
    }
    // the game's SSSR intersection pipeline(s) and their layout
    VkPipelineLayout gameLayout{};
    PipeLayoutInfo gli;
    {
        std::lock_guard lk{c.mu};
        for (auto& [p, pi] : c.pipes)
            if (pi.bp == VK_PIPELINE_BIND_POINT_COMPUTE && pi.cs == kSssrHash) { r.gamePipes.push_back(p); gameLayout = pi.layout; }
        if (gameLayout) { auto it{c.pipeLayouts.find(gameLayout)}; if (it != c.pipeLayouts.end()) gli = it->second; }
    }
    if (r.gamePipes.empty() || gli.sets.empty() || gli.sets.size() > 5) { h->log("reflections: SSSR intersection pipeline not found: enable screen-space reflections in the game's graphics settings (or this game version is not the one supported)"); return false; }
    {   // the clustered light culling pipeline(s): live light count (local lights at hits)
        std::vector<std::pair<VkPipeline, uint64_t>> comp;
        std::string dir;
        {
            std::lock_guard lk{c.mu};
            dir = c.spvDir;
            for (auto& [p, pi] : c.pipes) if (pi.bp == VK_PIPELINE_BIND_POINT_COMPUTE && pi.cs) comp.push_back({ p, pi.cs });
            // (the pipelines looked at here, and the creation count they go with: the ones the game makes while the init runs
            // in the background, a graphics setting changed meanwhile, are left for adoptNewPipes)
            for (auto& [p, pi] : c.pipes) if (pi.bp == VK_PIPELINE_BIND_POINT_COMPUTE) r.classified.insert(p);
            r.pipesSeen = c.pipesCreated.load();
            if (gli.sets.size() > 1)
                if (auto li{c.layouts.find(gli.sets[1])}; li != c.layouts.end())
                    for (const auto& b : li->second) {
                        if (b.binding == kLightBinding && (b.type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)) r.sceneSet1Has |= 1;
                        if (b.binding == 64 && b.type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE && b.count >= 8) r.sceneSet1Has |= 2;
                    }
        }
        std::unordered_map<uint64_t, bool> known;
        std::unordered_map<uint64_t, int> gpuCullKnown;   // (per init: the analysis fills r.gc's bindings)
        for (auto& [p, hs] : comp) {
            auto it{known.find(hs)};
            if (it == known.end()) {
                char fn[512];
                std::snprintf(fn, sizeof fn, "%s/%016llx.spv", dir.c_str(), static_cast<unsigned long long>(hs));
                Bind cb, lb; uint32_t off{UINT32_MAX};
                const bool ok{analyseCull(fn, cb, lb, off)};
                if (ok) { r.cullCb = cb; r.cullLights = lb; r.cullCountOff = off; }
                it = known.emplace(hs, ok).first;
            }
            if (it->second) r.cullPipes.push_back(p);
            {
                char gfn[512];
                std::snprintf(gfn, sizeof gfn, "%s/%016llx.spv", dir.c_str(), static_cast<unsigned long long>(hs));
                auto gk{gpuCullKnown.find(hs)};
                if (gk == gpuCullKnown.end()) gk = gpuCullKnown.emplace(hs, analyseGpuCull(gfn)).first;
                if (gk->second == 1) r.gc.scatterPipes.push_back(p);
                if (gk->second == 2) r.gc.finalizePipes.push_back(p);
            }
            char fn[512];
            std::snprintf(fn, sizeof fn, "%s/%016llx.spv", dir.c_str(), static_cast<unsigned long long>(hs));
            static std::unordered_map<uint64_t, int> aoKnown;
            auto ai{aoKnown.find(hs)};
            if (ai == aoKnown.end()) ai = aoKnown.emplace(hs, analyseAo(fn)).first;
            if (ai->second) { r.aoGamePipes.push_back(p); r.aoGameBent.push_back(uint8_t(ai->second == 2)); }
            static std::unordered_map<uint64_t, bool> shadeKnown;
            auto si2{shadeKnown.find(hs)};
            if (si2 == shadeKnown.end()) si2 = shadeKnown.emplace(hs, analyseShade(fn)).first;
            if (si2->second) r.shadeGamePipes.push_back(p);
            static std::unordered_map<uint64_t, int> sunKnown;
            auto su{sunKnown.find(hs)};
            if (su == sunKnown.end()) su = sunKnown.emplace(hs, analyseSunMask(fn)).first;
            if (su->second) { r.sunGamePipes.push_back(p); r.sunGamePcss.push_back(uint8_t(su->second == 1)); }
            static std::unordered_map<uint64_t, bool> resolveKnown;
            auto ri{resolveKnown.find(hs)};
            if (ri == resolveKnown.end()) ri = resolveKnown.emplace(hs, analyseResolve(fn)).first;
            if (ri->second) r.resolveGamePipes.push_back(p);
            static std::unordered_map<uint64_t, Bind> aoUpKnown;   // (the GTAO upsample: its output binding; !ok: not it)
            auto uk{aoUpKnown.find(hs)};
            if (uk == aoUpKnown.end()) uk = aoUpKnown.emplace(hs, spvBinding(fn, "g_srcHistoryAge").ok() ? spvBinding(fn, "g_outAOTerm") : Bind{}).first;
            if (uk->second.ok()) { r.aoUpPipes.push_back(p); r.aoUpOut = uk->second; if (const Bind vb{spvBinding(fn, "g_srcVelocity")}; vb.ok()) r.aoUpVel = vb; }
            static std::unordered_map<uint64_t, bool> fogKnown;
            auto fk{fogKnown.find(hs)};
            if (fk == fogKnown.end()) fk = fogKnown.emplace(hs, analyseFog(fn)).first;
            if (fk->second) r.fogGamePipes.push_back(p);
            static std::unordered_map<uint64_t, bool> meterKnown;
            auto mk{meterKnown.find(hs)};
            if (mk == meterKnown.end()) mk = meterKnown.emplace(hs, analyseMeter(fn)).first;
            if (mk->second) r.meterGamePipes.push_back(p);
            static std::unordered_map<uint64_t, bool> expKnown;
            auto ek{expKnown.find(hs)};
            if (ek == expKnown.end()) ek = expKnown.emplace(hs, analyseExposure(fn, h->libDir + "z12rays_rt_exposure.spv")).first;
            if (ek->second) r.expGamePipes.push_back(p);
            static std::unordered_set<uint32_t> tmHdrOnly;   // (float constants in Z12RAYS's HDR tone mapping build, not in its SDR build)
            if (tmHdrOnly.empty()) {
                const std::unordered_set<uint32_t> a{spvFloatConstants(spvWords(h->libDir + "z12rays_rt_tonemap_hdr.spv"))}, b{spvFloatConstants(spvWords(h->libDir + "z12rays_rt_tonemap_sdr.spv"))};
                for (uint32_t v : a) if (!b.count(v)) tmHdrOnly.insert(v);
            }
            static std::unordered_map<uint64_t, int> tmKnown;
            auto tk{tmKnown.find(hs)};
            if (tk == tmKnown.end()) tk = tmKnown.emplace(hs, analyseTonemap(fn, tmHdrOnly)).first;
            if (tk->second) { r.tmGamePipes.push_back(p); r.tmGameHdr.push_back(uint8_t(tk->second == 2)); }
            static std::unordered_map<uint64_t, std::pair<bool, Bind>> cubeKnown;
            auto ck{cubeKnown.find(hs)};
            if (ck == cubeKnown.end()) { Bind b; const bool ok{analysePrefilter(fn, b)}; ck = cubeKnown.emplace(hs, std::make_pair(ok, b)).first; }
            if (ck->second.first) { r.cubeGamePipes.push_back(p); r.cubeSrc = ck->second.second; }
        }
        h->log("reflections: %zu light culling pipeline(s) (count at set %u binding %u +%u, lights set %u binding %u); SSSR set 1: lights %s, cookies %s",
            r.cullPipes.size(), r.cullCb.set, r.cullCb.binding, r.cullCountOff, r.cullLights.set, r.cullLights.binding,
            (r.sceneSet1Has & 1) ? "yes" : "no", (r.sceneSet1Has & 2) ? "yes" : "no");
        const R::GpuCull& gc{r.gc};
        h->log("reflections: GPU culling: %zu scatter, %zu finalize pipeline(s); view constants: instances +%u, groups +%u, commands +%u, batches +%u, distance scale +%u, shadow view +%u, camera +%u, pixel size +%u",
            gc.scatterPipes.size(), gc.finalizePipes.size(), gc.offInstances, gc.offGroups, gc.offCmds, gc.offBatches, gc.offDistAdjust, gc.offShadowPass, gc.offCamPos, gc.offPixelSize);
    }
    if (!r.bindlessSet || !r.bindlessLayout) { h->log("reflections: game bindless set not seen yet"); return false; }
    {   // binding the bindless set ourselves passes no dynamic offsets
        std::lock_guard lk{c.mu};
        auto li{c.layouts.find(r.bindlessLayout)};
        if (li != c.layouts.end())
            for (const auto& b : li->second)
                if (b.type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || b.type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC) {
                    h->log("reflections: the bindless set has dynamic descriptors (binding %u): not supported", b.binding); return false; }
    }
    // Z12RAYS kernel
    std::string kpath{h->libDir + "z12rays_rt_intersect.spv"};
    std::ifstream kf(kpath, std::ios::binary);
    const std::vector<char> spv((std::istreambuf_iterator<char>(kf)), {});
    if (spv.size() < 20) { h->log("reflections: kernel %s missing (run tools/build-kernels.py)", kpath.c_str()); return false; }
    VkDescriptorSetLayoutCreateInfo eli{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    d.CreateDescriptorSetLayout(d.device, &eli, nullptr, &r.emptyLayout);
    VkDescriptorSetLayoutBinding b6[14]{ { 0, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
        { 1, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr } };
    for (uint32_t i = 2; i < 8; i++) b6[i] = { i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    b6[8] = { 8, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kTexSlots, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    b6[9] = { 9, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };
    b6[10] = { 10, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };   // bounce light (ping-pong)
    b6[11] = { 11, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };   // the game's last-frame HDR scene
    b6[12] = { 12, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };   // and its depth
    b6[13] = { 13, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr };   // the world light cache (shared by every slot)
    VkDescriptorSetLayoutCreateInfo l6{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 14, b6 };
    if (c.set6Layout) r.set6Layout = c.set6Layout;   // (the core's: its forward replacement pipelines use it too; same bindings, more stages)
    else { d.CreateDescriptorSetLayout(d.device, &l6, nullptr, &r.set6Layout); r.set6Own = true; }
    std::vector<VkDescriptorSetLayout> sets{gli.sets};
    while (sets.size() < 5) sets.push_back(r.emptyLayout);
    sets.push_back(r.bindlessLayout);
    sets.push_back(r.set6Layout);
    VkPipelineLayoutCreateInfo pli{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, uint32_t(sets.size()), sets.data(), uint32_t(gli.push.size()), gli.push.data() };
    if (d.CreatePipelineLayout(d.device, &pli, nullptr, &r.layout) != VK_SUCCESS) { h->log("reflections: pipeline layout failed"); return false; }
    VkShaderModuleCreateInfo mi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, spv.size(), reinterpret_cast<const uint32_t*>(spv.data()) };
    VkShaderModule sm{};
    if (d.CreateShaderModule(d.device, &mi, nullptr, &sm) != VK_SUCCESS) { h->log("reflections: kernel module failed"); return false; }
    VkComputePipelineCreateInfo ci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "z12rays_main" }, r.layout };
    VkPipeline kpipe{};
    const VkResult pr{createComputePipe(h, ci, &kpipe)};   // (into a local: the lock is let go meanwhile)
    r.pipe = kpipe;
    d.DestroyShaderModule(d.device, sm, nullptr);
    if (pr != VK_SUCCESS) { h->log("reflections: kernel pipeline failed (%d)", pr); return false; }
    for (size_t gi = 0; gi < r.aoGamePipes.size(); gi++) {   // ray-traced AO kernels, each on its GTAO pipeline's own layout (+ set 5, set 6)
        PipeLayoutInfo pli;
        {
            std::lock_guard lk{c.mu};
            auto pi{c.pipes.find(r.aoGamePipes[gi])};
            if (pi != c.pipes.end()) if (auto it{c.pipeLayouts.find(pi->second.layout)}; it != c.pipeLayouts.end()) pli = it->second;
        }
        VkPipelineLayout lay{};
        VkPipeline pipe{};
        if (!pli.sets.empty() && pli.sets.size() <= 5) {
            std::vector<VkDescriptorSetLayout> as{pli.sets};
            while (as.size() < 5) as.push_back(r.emptyLayout);
            as.push_back(r.bindlessLayout);
            as.push_back(r.set6Layout);
            VkPipelineLayoutCreateInfo api{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, uint32_t(as.size()), as.data(), uint32_t(pli.push.size()), pli.push.data() };
            const VkResult lr{d.CreatePipelineLayout(d.device, &api, nullptr, &lay)};
            if (lr != VK_SUCCESS) { h->log("reflections: AO pipeline layout failed (%d)", lr); lay = VK_NULL_HANDLE; }
        } else h->log("reflections: GTAO pipeline %zu: %zu game sets (need 1-5)", gi, pli.sets.size());
        if (lay) {
            const bool bent{r.aoGameBent[gi] != 0};
            const std::string ap{h->libDir + (bent ? "z12rays_rt_ao_bent.spv" : "z12rays_rt_ao.spv")};
            std::ifstream af(ap, std::ios::binary);
            const std::vector<char> aspv((std::istreambuf_iterator<char>(af)), {});
            VkShaderModule asm_{};
            VkShaderModuleCreateInfo ami{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, aspv.size(), reinterpret_cast<const uint32_t*>(aspv.data()) };
            if (aspv.size() < 20) h->log("reflections: %s missing", ap.c_str());
            else if (d.CreateShaderModule(d.device, &ami, nullptr, &asm_) == VK_SUCCESS) {
                VkComputePipelineCreateInfo aci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                    { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, asm_, "z12rays_ao_main" }, lay };
                const VkResult cr{createComputePipe(h, aci, &pipe)};
                if (cr != VK_SUCCESS) { h->log("reflections: AO kernel pipeline failed (%d)", cr); pipe = VK_NULL_HANDLE; }
                d.DestroyShaderModule(d.device, asm_, nullptr);
            }
        }
        r.aoLayouts.push_back(lay);
        r.aoPipes.push_back(pipe);
    }
    for (VkPipeline gp : r.resolveGamePipes) {   // Z12RAYS's temporal resolve on the game's own layout (same bindings)
        VkPipelineLayout gl{};
        { std::lock_guard lk{c.mu}; if (auto pi{c.pipes.find(gp)}; pi != c.pipes.end()) gl = pi->second.layout; }
        VkPipeline pipe{};
        const std::string rp{h->libDir + "z12rays_rt_resolve.spv"};
        std::ifstream rf(rp, std::ios::binary);
        const std::vector<char> rspv((std::istreambuf_iterator<char>(rf)), {});
        VkShaderModule rsm{};
        VkShaderModuleCreateInfo rmi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, rspv.size(), reinterpret_cast<const uint32_t*>(rspv.data()) };
        if (gl && rspv.size() >= 20 && d.CreateShaderModule(d.device, &rmi, nullptr, &rsm) == VK_SUCCESS) {
            VkComputePipelineCreateInfo rci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, rsm, "main" }, gl };
            if (createComputePipe(h, rci, &pipe) != VK_SUCCESS) pipe = VK_NULL_HANDLE;
            d.DestroyShaderModule(d.device, rsm, nullptr);
        }
        r.resolvePipes.push_back(pipe);
    }
    if (!r.resolveGamePipes.empty())
        h->log("reflections: %zu SSSR temporal resolve pipeline(s); Z12RAYS's %s", r.resolveGamePipes.size(),
            std::all_of(r.resolvePipes.begin(), r.resolvePipes.end(), [](VkPipeline p) { return p != VK_NULL_HANDLE; }) ? "ready" : "missing");
    if (!r.aoGamePipes.empty()) {
        std::string o;
        for (size_t gi = 0; gi < r.aoGamePipes.size(); gi++) o += std::string(r.aoGameBent[gi] ? " bent " : " visibility ") + (r.aoPipes[gi] ? "ready" : "missing");
        h->log("reflections: %zu GTAO main-pass pipeline(s); RT AO kernels:%s", r.aoGamePipes.size(), o.c_str());
    }
    // anisotropic where the device has it (the layer enables samplerAnisotropy wherever it is supported): the kernels give the
    // ray cone's footprint as two axes (hitSurface), and a road marking seen at a slant in a mirror stays sharp, as the game draws it
    VkPhysicalDeviceFeatures2 pf{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    if (d.instance && d.instance->GetPhysicalDeviceFeatures2) d.instance->GetPhysicalDeviceFeatures2(d.physdev, &pf);
    const VkBool32 aniso{pf.features.samplerAnisotropy};
    VkSamplerCreateInfo si{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, nullptr, 0, VK_FILTER_LINEAR, VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_LINEAR,
        VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_REPEAT, 0, aniso, aniso ? 16.0f : 1.0f, VK_FALSE, VK_COMPARE_OP_ALWAYS, 0, 16 };
    d.CreateSampler(d.device, &si, nullptr, &r.sampler);
    VkDescriptorPoolSize ps[5]{ { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 240 }, { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16 * (3 * kSlots + 2) + (kTexSlots + 2) * kSlots },
        { VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, kSlots }, { VK_DESCRIPTOR_TYPE_SAMPLER, kSlots }, { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2 * kSlots } };
    VkDescriptorPoolCreateInfo dpi{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 4 * kSlots + 2, 5, ps };   // (+ the static decode's set and the road layer's)
    d.CreateDescriptorPool(d.device, &dpi, nullptr, &r.pool);
    for (Slot& s : r.slots) {
        VkDescriptorSetLayout ls[2]{ g.dsl, r.set6Layout };
        VkDescriptorSet out[2];
        VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, r.pool, 2, ls };
        if (d.AllocateDescriptorSets(d.device, &ai, out) != VK_SUCCESS) { h->log("reflections: descriptor sets failed"); return false; }
        s.decodeSet = out[0]; s.set6 = out[1];
        VkDescriptorSetAllocateInfo pai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, r.pool, 1, &g.dsl };
        if (d.AllocateDescriptorSets(d.device, &pai, &s.probeSet) != VK_SUCCESS || !makeBuf(h, s.probeJobs, 4096 * sizeof(Job))) {
            h->log("reflections: probe set failed"); return false; }
        if (d.AllocateDescriptorSets(d.device, &pai, &s.lightSet) != VK_SUCCESS
                || !makeBuf(h, s.lights, 16 + 4 * kMaxLights, VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, false, true)) {
            h->log("reflections: light set failed"); return false; }
        std::memset(s.lights.p, 0, 16);
        bool ok{makeBuf(h, s.jobs, 4096 * sizeof(Job)) && makeBuf(h, s.frame, 4096) && makeBuf(h, s.samples, 16 + kSampleCap * 36 + 1024 * 12 + 1024 + 256, 0, false, true)
            && makeBuf(h, s.counter, 64) && makeBuf(h, s.instances, (kChunks + 2) * sizeof(VkAccelerationStructureInstanceKHR),
                VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT)
            && makeBuf(h, s.dynTris, VkDeviceSize(kDynCap) * 48, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true)
            && makeBuf(h, s.dynRecs, VkDeviceSize(kDynCap) * 48, 0, true) && makeBuf(h, s.gather, (4096 + 1) * 16, 0, false, true)};
        Buf tscratch;
        ok = ok && createAs(h, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, triGeometry(h, s.dynTris, kDynCap), kDynCap,
            VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR, s.dynBlas, s.scratch);
        ok = ok && createAs(h, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, instGeometry(h, s.instances), kChunks + 2,
            VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR, s.tlas, tscratch);
        if (tscratch.size > s.scratch.size) std::swap(tscratch, s.scratch);
        freeBuf(h, tscratch);
        if (!ok) { h->log("reflections: per-frame buffers failed"); return false; }
    }
    VkDescriptorSetAllocateInfo sai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, r.pool, 1, &g.dsl };
    d.AllocateDescriptorSets(d.device, &sai, &r.staticDecodeSet);
    {   // the road layer: its decode set, command buffer and fence on Z12RAYS's queue, its job list, counter, page table and copy flag
        // (none of it: no road layer, the rest runs as before)
        VkCommandBufferAllocateInfo rai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, g.pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
        VkFenceCreateInfo rfi{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        bool rok{d.AllocateDescriptorSets(d.device, &sai, &r.roadDecodeSet) == VK_SUCCESS && d.AllocateCommandBuffers(d.device, &rai, &r.rcb) == VK_SUCCESS};
        if (rok) d.setLoaderData(d.device, r.rcb);
        rok = rok && d.CreateFence(d.device, &rfi, nullptr, &r.rfence) == VK_SUCCESS;
        rok = rok && makeBuf(h, r.roadJobs, VkDeviceSize(kRoadPieces) * sizeof(Job)) && makeBuf(h, r.roadCounter, 128, 0, true)
            && makeBuf(h, r.roadPages, 16 * 8) && makeBuf(h, r.roadFlag, 64, 0, false, true) && makeBuf(h, r.roadPos, VkDeviceSize(kRoadPieces) * 3 * 16, 0, false, true);
        if (rok) { std::memset(r.roadPages.p, 0, 16 * 8); std::memset(r.roadFlag.p, 0, 64); }
        VkQueryPoolCreateInfo rqi{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 3 };   // (its builds' GPU time: start, decoded, built)
        if (rok && d.CreateQueryPool(d.device, &rqi, nullptr, &r.rqp) != VK_SUCCESS) r.rqp = VK_NULL_HANDLE;
        if (r.rqp && d.ResetQueryPool) d.ResetQueryPool(d.device, r.rqp, 0, 3);
        else { if (r.rfence) d.DestroyFence(d.device, r.rfence, nullptr); r.rfence = VK_NULL_HANDLE; h->log("reflections: road layer: no resources (off)"); }
    }
    VkCommandBufferAllocateInfo cai{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, g.pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    if (d.AllocateCommandBuffers(d.device, &cai, &r.scb) != VK_SUCCESS) { r.scb = VK_NULL_HANDLE; h->log("reflections: command buffer failed"); return false; }
    d.setLoaderData(d.device, r.scb);
    VkFenceCreateInfo fci{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    if (d.CreateFence(d.device, &fci, nullptr, &r.sfence) != VK_SUCCESS) { r.sfence = VK_NULL_HANDLE; h->log("reflections: fence failed"); return false; }
    if (!makeBuf(h, r.cbvTable, 8192 * 8) || !makeBuf(h, r.remapBuf, 64 * 1024) || !makeBuf(h, r.staticCounter, 128, 0, false, true)) {
        h->log("reflections: buffers failed (no memory)"); return false; }
    {   // bounce light images (quarter of up to 5120 x 2880 internal), cleared, in GENERAL for storage access
        bool ok{true};
        for (int i = 0; i < 2 && ok; i++) {
            VkImageCreateInfo ici{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R32G32B32A32_SFLOAT, { kGiMaxW, kGiMaxH, 1 }, 1, 1,
                VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr,
                VK_IMAGE_LAYOUT_UNDEFINED };
            ok = d.CreateImage(d.device, &ici, nullptr, &r.giImg[i]) == VK_SUCCESS;
            VkMemoryRequirements mr{};
            if (ok) d.GetImageMemoryRequirements(d.device, r.giImg[i], &mr);
            VkMemoryAllocateInfo mai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, memType(h, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
            ok = ok && mai.memoryTypeIndex != UINT32_MAX && d.AllocateMemory(d.device, &mai, nullptr, &r.giMem[i]) == VK_SUCCESS
                && d.BindImageMemory(d.device, r.giImg[i], r.giMem[i], 0) == VK_SUCCESS;
            VkImageViewCreateInfo vci{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, r.giImg[i], VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R32G32B32A32_SFLOAT, {},
                { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
            ok = ok && d.CreateImageView(d.device, &vci, nullptr, &r.giView[i]) == VK_SUCCESS;
        }
        if (ok && t_initLock) r.giClearPending = true;   // (the init worker records and submits no GPU work: reflectInitFinish clears them)
        else if (ok) clearGiImages(h);
        else h->log("reflections: bounce light images failed");
    }
    for (size_t si3 = 0; si3 < r.shadeGamePipes.size(); si3++) {   // Z12RAYS's cluster_shade (+ bounce light), on the game's layout + sets 5, 6
        PipeLayoutInfo sli;
        {
            std::lock_guard lk{c.mu};
            if (auto pi{c.pipes.find(r.shadeGamePipes[si3])}; pi != c.pipes.end())
                if (auto it{c.pipeLayouts.find(pi->second.layout)}; it != c.pipeLayouts.end()) sli = it->second;
        }
        VkPipelineLayout lay{};
        VkPipeline pipe{};
        if (!sli.sets.empty() && sli.sets.size() <= 5) {
            std::vector<VkDescriptorSetLayout> ss{sli.sets};
            while (ss.size() < 5) ss.push_back(r.emptyLayout);
            ss.push_back(r.bindlessLayout);
            ss.push_back(r.set6Layout);
            VkPipelineLayoutCreateInfo spi{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, uint32_t(ss.size()), ss.data(), uint32_t(sli.push.size()), sli.push.data() };
            if (d.CreatePipelineLayout(d.device, &spi, nullptr, &lay) != VK_SUCCESS) lay = VK_NULL_HANDLE;
        }
        const std::string sp{h->libDir + "z12rays_rt_shade.spv"};
        std::ifstream sf(sp, std::ios::binary);
        const std::vector<char> sspv((std::istreambuf_iterator<char>(sf)), {});
        VkShaderModule ssm{};
        VkShaderModuleCreateInfo smi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sspv.size(), reinterpret_cast<const uint32_t*>(sspv.data()) };
        if (lay && sspv.size() >= 20 && d.CreateShaderModule(d.device, &smi, nullptr, &ssm) == VK_SUCCESS) {
            VkComputePipelineCreateInfo sci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, ssm, "z12rays_shade_main" }, lay };
            if (createComputePipe(h, sci, &pipe) != VK_SUCCESS) pipe = VK_NULL_HANDLE;
            d.DestroyShaderModule(d.device, ssm, nullptr);
        }
        r.shadeLayouts.push_back(lay); r.shadePipes.push_back(pipe);
    }
    if (!r.shadeGamePipes.empty())
        h->log("reflections: bounce light: images %s, %zu cluster_shade pipeline(s), Z12RAYS's %s", r.giReady ? "ready" : r.giClearPending ? "made (cleared when ray tracing starts)" : "missing", r.shadeGamePipes.size(),
            std::all_of(r.shadePipes.begin(), r.shadePipes.end(), [](VkPipeline p) { return p != VK_NULL_HANDLE; }) ? "ready" : "missing");
    for (size_t su = 0; su < r.sunGamePipes.size(); su++) {   // Z12RAYS's ray-traced sun shadow mask, on the game's layout + sets 5, 6
        PipeLayoutInfo sli;
        {
            std::lock_guard lk{c.mu};
            if (auto pi{c.pipes.find(r.sunGamePipes[su])}; pi != c.pipes.end())
                if (auto it{c.pipeLayouts.find(pi->second.layout)}; it != c.pipeLayouts.end()) sli = it->second;
        }
        VkPipelineLayout lay{};
        VkPipeline pipe{};
        if (!sli.sets.empty() && sli.sets.size() <= 5) {
            std::vector<VkDescriptorSetLayout> ss{sli.sets};
            while (ss.size() < 5) ss.push_back(r.emptyLayout);
            ss.push_back(r.bindlessLayout);
            ss.push_back(r.set6Layout);
            VkPipelineLayoutCreateInfo spi{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, uint32_t(ss.size()), ss.data(), uint32_t(sli.push.size()), sli.push.data() };
            if (d.CreatePipelineLayout(d.device, &spi, nullptr, &lay) != VK_SUCCESS) lay = VK_NULL_HANDLE;
        }
        const std::string sp{h->libDir + (r.sunGamePcss[su] ? "z12rays_rt_sunshadow.spv" : "z12rays_rt_sunshadow_np.spv")};
        std::ifstream sf(sp, std::ios::binary);
        const std::vector<char> sspv((std::istreambuf_iterator<char>(sf)), {});
        VkShaderModule ssm{};
        VkShaderModuleCreateInfo smi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sspv.size(), reinterpret_cast<const uint32_t*>(sspv.data()) };
        if (lay && sspv.size() >= 20 && d.CreateShaderModule(d.device, &smi, nullptr, &ssm) == VK_SUCCESS) {
            VkComputePipelineCreateInfo sci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, ssm, "z12rays_sunmask_main" }, lay };
            if (createComputePipe(h, sci, &pipe) != VK_SUCCESS) pipe = VK_NULL_HANDLE;
            d.DestroyShaderModule(d.device, ssm, nullptr);
        }
        r.sunLayouts.push_back(lay); r.sunPipes.push_back(pipe);
    }
    for (VkPipeline sp2 : r.sunGamePipes) {   // where the sun mask binds the shadow maps (their images: atSunDispatch)
        uint64_t cs{0};
        std::string dir;
        { std::lock_guard lk{c.mu}; dir = c.spvDir; if (auto pi{c.pipes.find(sp2)}; pi != c.pipes.end()) cs = pi->second.cs; }
        if (!cs) continue;
        char fn[512];
        std::snprintf(fn, sizeof fn, "%s/%016llx.spv", dir.c_str(), static_cast<unsigned long long>(cs));
        r.sunMapBind = spvBinding(fn, "ShadowMapTex"); r.sunVehBind = spvBinding(fn, "VehicleShadowMapTex");
        if (r.sunMapBind.ok()) break;
    }
    for (VkPipeline sp2 : r.shadeGamePipes) {   // cluster_shade's spot-light shadow atlas (must stay drawn)
        uint64_t cs{0};
        std::string dir;
        { std::lock_guard lk{c.mu}; dir = c.spvDir; if (auto pi{c.pipes.find(sp2)}; pi != c.pipes.end()) cs = pi->second.cs; }
        if (!cs) continue;
        char fn[512];
        std::snprintf(fn, sizeof fn, "%s/%016llx.spv", dir.c_str(), static_cast<unsigned long long>(cs));
        r.spotAtlasBind = spvBinding(fn, "shadowAtlas");
        for (uint32_t i = 0; i < 8; i++) { char nm[16]; std::snprintf(nm, sizeof nm, "cookieTex%u", i); r.shadeCookieBind[i] = spvBinding(fn, nm); }
        if (r.spotAtlasBind.ok()) break;
    }
    h->log("reflections: sun shadows: %zu sun shadow mask pipeline(s), Z12RAYS's %s", r.sunGamePipes.size(),
        std::all_of(r.sunPipes.begin(), r.sunPipes.end(), [](VkPipeline p) { return p != VK_NULL_HANDLE; }) ? "ready" : "missing");
    for (size_t fi = 0; fi < r.fogGamePipes.size(); fi++) {   // Z12RAYS's ray-traced fog lighting, on the game's layout + sets 5, 6
        PipeLayoutInfo fli;
        {
            std::lock_guard lk{c.mu};
            if (auto pi{c.pipes.find(r.fogGamePipes[fi])}; pi != c.pipes.end())
                if (auto it{c.pipeLayouts.find(pi->second.layout)}; it != c.pipeLayouts.end()) fli = it->second;
        }
        VkPipelineLayout lay{};
        VkPipeline pipe{};
        if (!fli.sets.empty() && fli.sets.size() <= 5) {
            std::vector<VkDescriptorSetLayout> fs{fli.sets};
            while (fs.size() < 5) fs.push_back(r.emptyLayout);
            fs.push_back(r.bindlessLayout);
            fs.push_back(r.set6Layout);
            VkPipelineLayoutCreateInfo fpi{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, uint32_t(fs.size()), fs.data(), uint32_t(fli.push.size()), fli.push.data() };
            if (d.CreatePipelineLayout(d.device, &fpi, nullptr, &lay) != VK_SUCCESS) lay = VK_NULL_HANDLE;
        }
        const std::string fp{h->libDir + "z12rays_rt_fog.spv"};
        std::ifstream ff(fp, std::ios::binary);
        const std::vector<char> fspv((std::istreambuf_iterator<char>(ff)), {});
        VkShaderModule fsm{};
        VkShaderModuleCreateInfo fmi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, fspv.size(), reinterpret_cast<const uint32_t*>(fspv.data()) };
        if (lay && fspv.size() >= 20 && d.CreateShaderModule(d.device, &fmi, nullptr, &fsm) == VK_SUCCESS) {
            VkComputePipelineCreateInfo fci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, fsm, "z12rays_fog_main" }, lay };
            if (createComputePipe(h, fci, &pipe) != VK_SUCCESS) pipe = VK_NULL_HANDLE;
            d.DestroyShaderModule(d.device, fsm, nullptr);
        }
        r.fogLayouts.push_back(lay); r.fogPipes.push_back(pipe);
    }
    h->log("reflections: fog: %zu fog pipeline(s), Z12RAYS's %s", r.fogGamePipes.size(),
        !r.fogPipes.empty() && std::all_of(r.fogPipes.begin(), r.fogPipes.end(), [](VkPipeline p) { return p != VK_NULL_HANDLE; }) ? "ready" : "missing");
    for (VkPipeline gp : r.meterGamePipes) {   // Z12RAYS's exposure metering, on the game's layout + sets 5, 6
        auto [lay, pipe] = pipeOnGameLayout(h, gp, "z12rays_rt_meter.spv", "z12rays_meter_main");
        r.meterLayouts.push_back(lay); r.meterPipes.push_back(pipe);
    }
    h->log("reflections: exposure metering: %zu histogram pipeline(s), Z12RAYS's %s", r.meterGamePipes.size(),
        !r.meterPipes.empty() && std::all_of(r.meterPipes.begin(), r.meterPipes.end(), [](VkPipeline p) { return p != VK_NULL_HANDLE; }) ? "ready" : "missing");
    for (VkPipeline gp : r.expGamePipes) {   // Z12RAYS's global exposure (the night bias), on the game's layout + sets 5, 6
        auto [lay, pipe] = pipeOnGameLayout(h, gp, "z12rays_rt_exposure.spv", "z12rays_exposure_main");
        r.expLayouts.push_back(lay); r.expPipes.push_back(pipe);
    }
    h->log("reflections: global exposure: %zu pipeline(s), Z12RAYS's %s", r.expGamePipes.size(),
        !r.expPipes.empty() && std::all_of(r.expPipes.begin(), r.expPipes.end(), [](VkPipeline p) { return p != VK_NULL_HANDLE; }) ? "ready" : "missing");
    for (size_t ti = 0; ti < r.tmGamePipes.size(); ti++) {   // Z12RAYS's tone mapping (the combine pass), on the game's layout + sets 5, 6
        auto [lay, pipe] = pipeOnGameLayout(h, r.tmGamePipes[ti], r.tmGameHdr[ti] ? "z12rays_rt_tonemap_hdr.spv" : "z12rays_rt_tonemap_sdr.spv", "z12rays_tonemap_main");
        r.tmLayouts.push_back(lay); r.tmPipes.push_back(pipe);
    }
    h->log("reflections: tone mapping: %zu combine pipeline(s) (%zu HDR output), Z12RAYS's %s", r.tmGamePipes.size(),
        size_t(std::count(r.tmGameHdr.begin(), r.tmGameHdr.end(), uint8_t(1))),
        !r.tmPipes.empty() && std::all_of(r.tmPipes.begin(), r.tmPipes.end(), [](VkPipeline p) { return p != VK_NULL_HANDLE; }) ? "ready" : "missing");
    if (!r.cubeGamePipes.empty()) {   // ray-traced reflection capture: own layout (sets 0-4 empty, 5 bindless, 6 Z12RAYS, 7 the cube + stats)
        VkDescriptorSetLayoutBinding cb7[2]{ { 0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr },
            { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr } };
        VkDescriptorSetLayoutCreateInfo l7{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, cb7 };
        d.CreateDescriptorSetLayout(d.device, &l7, nullptr, &r.cubeSetLayout);
        VkDescriptorPoolSize cps[2]{ { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1 }, { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 } };
        VkDescriptorPoolCreateInfo cpi{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 2, cps };
        d.CreateDescriptorPool(d.device, &cpi, nullptr, &r.cubePool);
        VkDescriptorSetAllocateInfo cai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, r.cubePool, 1, &r.cubeSetLayout };
        if (d.AllocateDescriptorSets(d.device, &cai, &r.cubeSet) != VK_SUCCESS) r.cubeSet = VK_NULL_HANDLE;
        makeBuf(h, r.cubeStats, 1024, 0, false, true);
        if (r.cubeStats.p) std::memset(r.cubeStats.p, 0, 1024);
        std::vector<VkDescriptorSetLayout> cs{ r.emptyLayout, r.emptyLayout, r.emptyLayout, r.emptyLayout, r.emptyLayout, r.bindlessLayout, r.set6Layout, r.cubeSetLayout };
        const VkPushConstantRange cpr{ VK_SHADER_STAGE_COMPUTE_BIT, 0, 36 };
        VkPipelineLayoutCreateInfo cli{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, uint32_t(cs.size()), cs.data(), 1, &cpr };
        if (d.CreatePipelineLayout(d.device, &cli, nullptr, &r.cubeLayout) != VK_SUCCESS) r.cubeLayout = VK_NULL_HANDLE;
        auto cubePipe = [&](const char* file) -> VkPipeline {
            const std::string cp{h->libDir + "" + file};
            std::ifstream cf(cp, std::ios::binary);
            const std::vector<char> cspv((std::istreambuf_iterator<char>(cf)), {});
            VkShaderModule csm{};
            VkPipeline pp{};
            VkShaderModuleCreateInfo cmi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, cspv.size(), reinterpret_cast<const uint32_t*>(cspv.data()) };
            if (r.cubeLayout && cspv.size() >= 20 && d.CreateShaderModule(d.device, &cmi, nullptr, &csm) == VK_SUCCESS) {
                VkComputePipelineCreateInfo cci{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0,
                    { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, csm, "z12rays_cube_main" }, r.cubeLayout };
                if (createComputePipe(h, cci, &pp) != VK_SUCCESS) pp = VK_NULL_HANDLE;
                d.DestroyShaderModule(d.device, csm, nullptr);
            }
            return pp;
        };
        VkQueryPoolCreateInfo cqi{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 2 * kSlots };
        if (d.CreateQueryPool(d.device, &cqi, nullptr, &r.cubeQp) != VK_SUCCESS) r.cubeQp = VK_NULL_HANDLE;
        if (r.cubeQp && d.ResetQueryPool) d.ResetQueryPool(d.device, r.cubeQp, 0, 2 * kSlots);
        VkQueryPoolCreateInfo sqi{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 2 };
        if (d.CreateQueryPool(d.device, &sqi, nullptr, &r.sqp) != VK_SUCCESS) r.sqp = VK_NULL_HANDLE;
        if (r.sqp && d.ResetQueryPool) d.ResetQueryPool(d.device, r.sqp, 0, 2);
        r.cubePipeRgba16f = cubePipe("z12rays_rt_cube_rgba16f.spv");
        r.cubePipeR11g11b10f = cubePipe("z12rays_rt_cube_r11g11b10f.spv");
    }
    h->log("reflections: reflection capture: %zu cubemap prefilter pipeline(s) (source cube at set %u binding %u), Z12RAYS's %s; %u cube target(s) with storage",
        r.cubeGamePipes.size(), r.cubeSrc.set, r.cubeSrc.binding, r.cubePipeRgba16f && r.cubePipeR11g11b10f && r.cubeSet ? "ready" : "missing",
        c.storageCubes.load());
    if (!makeBuf(h, r.lightCount, 64, VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) || !makeBuf(h, r.gc.views, VkDeviceSize(kCullViews) * 512, 0, true)
            || !makeBuf(h, r.gc.args, 256)) { h->log("reflections: buffers failed (no memory)"); return false; }
    if (!makeBuf(h, r.cache, VkDeviceSize(kCacheEntries) * 32 + 65536 * 4, 0, true)) h->log("reflections: world light cache: no memory");   // (+ a tail: the AO screen lane's per-tile record, 65536 tiles)
    {   // the passes' shader hashes, for pipelines the game creates later
        std::lock_guard lk{c.mu};
        const std::vector<VkPipeline>* lists[]{ &r.gamePipes, &r.aoGamePipes, &r.resolveGamePipes, &r.shadeGamePipes, &r.sunGamePipes, &r.fogGamePipes,
            &r.cullPipes, &r.gc.scatterPipes, &r.gc.finalizePipes, &r.cubeGamePipes, &r.aoUpPipes, &r.meterGamePipes, &r.tmGamePipes, &r.expGamePipes };
        for (uint8_t k = 0; k < std::size(lists); k++)
            for (uint32_t i = 0; i < lists[k]->size(); i++)
                if (auto pi{c.pipes.find((*lists[k])[i])}; pi != c.pipes.end() && pi->second.cs) {
                    r.passMask[pi->second.cs] |= 1u << k;
                    if (r.passRep.try_emplace({ pi->second.cs, k }, i).second) r.passSig[{ pi->second.cs, k }] = layoutSig(c, pi->second.layout);
                }
    }
    h->log("reflections: kernel ready (%zu SSSR pipeline(s), layout %zu game set(s) + bindless set 5 + Z12RAYS set 6)", r.gamePipes.size(), gli.sets.size());
    return true;
}

// how a pipeline layout binds: each set's bindings and the push constant ranges (empty: unknown)
static std::vector<uint32_t> layoutSig(Core& c, VkPipelineLayout l) {
    std::vector<uint32_t> sig;
    auto il{c.pipeLayouts.find(l)};
    if (il == c.pipeLayouts.end()) return sig;
    sig.push_back(uint32_t(il->second.sets.size()));
    for (VkDescriptorSetLayout sl : il->second.sets) {
        auto is{c.layouts.find(sl)};
        if (is == c.layouts.end()) return {};
        sig.push_back(uint32_t(is->second.size()));
        for (const LayoutBinding& b : is->second) { sig.push_back(b.binding); sig.push_back(uint32_t(b.type)); sig.push_back(b.count); }
    }
    for (const VkPushConstantRange& pr : il->second.push) { sig.push_back(pr.stageFlags); sig.push_back(pr.offset); sig.push_back(pr.size); }
    return sig;
}

// compute pipelines the game created since init: one with a known pass's shader joins that pass, with the replacement of the
// pipeline it was found from (same shader, same set layouts: the replacement is compatible). Without this, a graphics setting
// that rebuilds the SSR pass (or AO) left the new pipelines unreplaced: the game's own SSR, and no static rebuilds (their
// snapshot copy rides in Z12RAYS's SSR dispatch). (Caller holds g_reflectMu.)
void adoptNewPipes(Host* h) {
    Core& c{*h->core};
    std::lock_guard lk{c.mu};
    if (c.pipesCreated.load() == r.pipesSeen) return;   // (a count of creations: a settings change that destroys and recreates as many
    r.pipesSeen = c.pipesCreated.load();                //  pipelines in one check's window still counts)
    for (auto& [p, pi] : c.pipes) {
        if (pi.bp != VK_PIPELINE_BIND_POINT_COMPUTE || !r.classified.insert(p).second) continue;
        auto it{r.passMask.find(pi.cs)};
        if (it == r.passMask.end()) continue;
        for (uint8_t pass = 0; pass < 14; pass++) {
        if (!(it->second & (1u << pass)) || !(g.adoptMask & (1u << pass))) continue;
        const uint32_t i{r.passRep[{ pi.cs, pass }]};
        // the replacement was made for the pass's pipeline it is taken from: only for a pipeline that binds the same way
        if (pass <= 5 || pass >= 11) {
            const std::vector<uint32_t>& was{r.passSig[{ pi.cs, pass }]};
            const std::vector<uint32_t> now{layoutSig(c, pi.layout)};
            if (was.empty() || now != was) {
                h->log("reflections: a new game pipeline of pass %u binds differently from the one its replacement was made for (%zu vs %zu words): left to the game",
                    unsigned(pass), now.size(), was.size());
                continue;
            }
        }
        switch (pass) {
        case 0: r.gamePipes.push_back(p); break;
        case 1: r.aoGamePipes.push_back(p); r.aoPipes.push_back(r.aoPipes[i]); r.aoLayouts.push_back(r.aoLayouts[i]); r.aoGameBent.push_back(r.aoGameBent[i]); break;
        case 2: r.resolveGamePipes.push_back(p); r.resolvePipes.push_back(r.resolvePipes[i]); break;
        case 3: r.shadeGamePipes.push_back(p); r.shadePipes.push_back(r.shadePipes[i]); r.shadeLayouts.push_back(r.shadeLayouts[i]); break;
        case 4: r.sunGamePipes.push_back(p); r.sunPipes.push_back(r.sunPipes[i]); r.sunLayouts.push_back(r.sunLayouts[i]); r.sunGamePcss.push_back(r.sunGamePcss[i]); break;
        case 5: r.fogGamePipes.push_back(p); r.fogPipes.push_back(r.fogPipes[i]); r.fogLayouts.push_back(r.fogLayouts[i]); break;
        case 6: r.cullPipes.push_back(p); break;
        case 7: r.gc.scatterPipes.push_back(p); break;
        case 8: r.gc.finalizePipes.push_back(p); break;
        case 9: r.cubeGamePipes.push_back(p); break;
        case 10: r.aoUpPipes.push_back(p); break;
        case 11: r.meterGamePipes.push_back(p); r.meterPipes.push_back(r.meterPipes[i]); r.meterLayouts.push_back(r.meterLayouts[i]); break;
        case 13: r.expGamePipes.push_back(p); r.expPipes.push_back(r.expPipes[i]); r.expLayouts.push_back(r.expLayouts[i]); break;
        case 12: r.tmGamePipes.push_back(p); r.tmPipes.push_back(r.tmPipes[i]); r.tmLayouts.push_back(r.tmLayouts[i]); r.tmGameHdr.push_back(r.tmGameHdr[i]); break;
        }
        r.adopted++;
        h->log("reflections: adopted a new game pipeline into pass %u (from pipeline %u of it), %u so far", unsigned(pass), i, r.adopted);
        }
    }
}

// a pass's game pipeline still exists with that pass's shader (the game destroys pipelines it rebuilds, and the driver may
// reuse a handle): only then does it get a substitution entry, else any stale one goes (caller holds c.mu)
bool livePipe(Core& c, VkPipeline p, uint8_t pass) {
    auto pi{c.pipes.find(p)};
    auto pm{pi != c.pipes.end() ? r.passMask.find(pi->second.cs) : r.passMask.end()};
    if (pm != r.passMask.end() && (pm->second & (1u << pass))) return true;
    c.subs.erase(p);
    return false;
}

// the game's material CBV array (bindless set binding 24) as addresses for the kernel
void updateCbvTable(Host* h) {
    Core& c{*h->core};
    std::vector<uint64_t> t(8192, 0), cpu(8192, 0);
    std::vector<VkBuffer> bufs;
    {
        std::lock_guard lk{c.mu};
        auto si{c.sets.find(r.bindlessSet)};
        if (si != c.sets.end())
            for (uint32_t e = 0; e < 8192; e++) {
                auto it{si->second.bufs.find((24u << 16) | e)};
                if (it == si->second.bufs.end()) continue;
                auto bi{c.buffers.find(it->second.buffer)};
                if (bi == c.buffers.end() || !bi->second.addr) continue;
                t[e] = bi->second.addr + it->second.offset;
                if (std::find(bufs.begin(), bufs.end(), it->second.buffer) == bufs.end()) bufs.push_back(it->second.buffer);
                const VkDeviceSize rng{it->second.range == VK_WHOLE_SIZE ? (bi->second.size > it->second.offset ? bi->second.size - it->second.offset : 0) : it->second.range};
                if (rng >= 80 + 256) cpu[e] = t[e];   // (the decode reads material + layer 0 through the CPU copy)
            }
        if (si != c.sets.end() && r.texCount == 0)
            if (auto li{c.layouts.find(si->second.layout)}; li != c.layouts.end())
                for (const auto& b : li->second) if (b.binding == 73) r.texCount = b.count;
    }
    std::memcpy(r.cbvTable.p, t.data(), t.size() * 8);
    r.cbvCpu = std::move(cpu);
    r.cbvBufs = std::move(bufs);
}

// the material buffers behind the CBV table still exist (call with core->mu held); else the table must be rebuilt
bool cbvTableAlive(Core& c) {
    for (VkBuffer b : r.cbvBufs) if (!c.buffers.count(b)) return false;
    return true;
}

// stage 1: the game's own pass again (no new command buffer gets Z12RAYS's objects)
void reflectStop(Host* h) {
    Core& c{*h->core};
    std::lock_guard lk{c.mu};
    c.captureAll.store(true);   // (no capture filter without the module's dynamic build)
    for (VkPipeline p : r.gamePipes) c.subs.erase(p);
    for (VkPipeline p : r.cullPipes) c.subs.erase(p);
    for (VkPipeline p : r.gc.scatterPipes) c.subs.erase(p);
    for (VkPipeline p : r.gc.finalizePipes) c.subs.erase(p);
    for (VkPipeline p : r.aoGamePipes) c.subs.erase(p);
    for (VkPipeline p : r.resolveGamePipes) c.subs.erase(p);
    for (VkPipeline p : r.shadeGamePipes) c.subs.erase(p);
    for (VkPipeline p : r.sunGamePipes) c.subs.erase(p);
    for (VkPipeline p : r.cubeGamePipes) c.subs.erase(p);
    for (VkPipeline p : r.fogGamePipes) c.subs.erase(p);
    for (VkPipeline p : r.aoUpPipes) c.subs.erase(p);
    for (VkPipeline p : r.meterGamePipes) c.subs.erase(p);
    for (VkPipeline p : r.expGamePipes) c.subs.erase(p);
    for (VkPipeline p : r.tmGamePipes) c.subs.erase(p);
    c.skipImage.store(VK_NULL_HANDLE);   // (the game's raster faces again)
    c.trackImage.store(VK_NULL_HANDLE);
    c.gfxEnable.store(0); c.gfxSet6.store(nullptr); c.gfxSet5.store(VK_NULL_HANDLE);   // (the game's forward pipelines again)
    c.depthSkipOn.store(false); for (auto& x : c.depthSkip) x.store(VK_NULL_HANDLE);   // (and its shadow maps)
    c.anySubs.store(!c.subs.empty());
    if (c.captureState.load() == 4) c.captureState.store(0);
}

// stage 2 (frames after stage 1, or at module unload which drained already): free everything
// each non-null handle once (adopted game pipelines share their pass's replacement pipeline and layout)
template <typename T> static std::unordered_set<T> unique(const std::vector<T>& v) {
    std::unordered_set<T> u(v.begin(), v.end());
    u.erase(T{});
    return u;
}

void reflectShutdown(Host* h) {
    std::lock_guard rl{g_reflectMu};
    reflectStop(h);
    if (!r.init && !r.qp) { r = R{}; return; }   // (nothing made: the query pool is an init's first object; a failed init frees the rest below)
    DeviceData& d{*h->d};
    d.DeviceWaitIdle(d.device);
    for (Slot& s : r.slots) {
        for (Buf* b : { &s.jobs, &s.frame, &s.samples, &s.counter, &s.instances, &s.dynTris, &s.dynRecs, &s.scratch, &s.gather, &s.probeJobs, &s.lights }) freeBuf(h, *b);
        freeAs(h, s.dynBlas); freeAs(h, s.tlas);
    }
    roadFree(h);
    freeScene(h, r.stat); freeScene(h, r.next); freeScene(h, r.spare); freeBuf(h, r.staticScratch); freeBuf(h, r.sortTris); freeBuf(h, r.sortRecs); freeBuf(h, r.sortCells);
    for (auto& [f, sc] : r.retired) freeScene(h, sc);
    for (Buf* b : { &r.staticJobs, &r.staticPages, &r.staticCounter, &r.cbvTable, &r.snapBuf, &r.snapFlag, &r.remapBuf, &r.nextRemap, &r.lightDump, &r.lightCount, &r.dedupe, &r.terrainCov, &r.jobCost,
            &r.gc.outRecords, &r.gc.outCmds, &r.gc.outMeta, &r.gc.outBatchCount, &r.gc.groupWrite, &r.gc.views, &r.gc.args }) freeBuf(h, *b);
    if (r.pipe) d.DestroyPipeline(d.device, r.pipe, nullptr);
    for (VkPipeline p : unique(r.aoPipes)) d.DestroyPipeline(d.device, p, nullptr);
    for (VkPipeline p : unique(r.resolvePipes)) d.DestroyPipeline(d.device, p, nullptr);
    for (VkPipeline p : unique(r.shadePipes)) d.DestroyPipeline(d.device, p, nullptr);
    for (VkPipelineLayout l : unique(r.shadeLayouts)) d.DestroyPipelineLayout(d.device, l, nullptr);
    for (VkPipeline p : unique(r.sunPipes)) d.DestroyPipeline(d.device, p, nullptr);
    for (VkPipeline p : unique(r.fogPipes)) d.DestroyPipeline(d.device, p, nullptr);
    for (VkPipelineLayout l : unique(r.fogLayouts)) d.DestroyPipelineLayout(d.device, l, nullptr);
    for (VkPipeline p : unique(r.meterPipes)) d.DestroyPipeline(d.device, p, nullptr);
    for (VkPipelineLayout l : unique(r.meterLayouts)) d.DestroyPipelineLayout(d.device, l, nullptr);
    for (VkPipeline p : unique(r.expPipes)) d.DestroyPipeline(d.device, p, nullptr);
    for (VkPipelineLayout l : unique(r.expLayouts)) d.DestroyPipelineLayout(d.device, l, nullptr);
    for (VkPipeline p : unique(r.tmPipes)) d.DestroyPipeline(d.device, p, nullptr);
    for (VkPipelineLayout l : unique(r.tmLayouts)) d.DestroyPipelineLayout(d.device, l, nullptr);
    for (VkPipeline p : { r.cubePipeRgba16f, r.cubePipeR11g11b10f }) if (p) d.DestroyPipeline(d.device, p, nullptr);
    if (r.cubeLayout) d.DestroyPipelineLayout(d.device, r.cubeLayout, nullptr);
    if (r.cubeQp) d.DestroyQueryPool(d.device, r.cubeQp, nullptr);
    if (r.sqp) d.DestroyQueryPool(d.device, r.sqp, nullptr);
    if (r.rqp) d.DestroyQueryPool(d.device, r.rqp, nullptr);
    if (r.cubeView) d.DestroyImageView(d.device, r.cubeView, nullptr);
    if (r.cubePool) d.DestroyDescriptorPool(d.device, r.cubePool, nullptr);
    if (r.cubeSetLayout) d.DestroyDescriptorSetLayout(d.device, r.cubeSetLayout, nullptr);
    freeBuf(h, r.cubeStats);
    freeBuf(h, r.cache);
    freeBuf(h, r.cubeDumpBuf);
    for (VkPipelineLayout l : unique(r.sunLayouts)) d.DestroyPipelineLayout(d.device, l, nullptr);
    for (int i = 0; i < 2; i++) {
        if (r.giView[i]) d.DestroyImageView(d.device, r.giView[i], nullptr);
        if (r.giImg[i]) d.DestroyImage(d.device, r.giImg[i], nullptr);
        if (r.giMem[i]) d.FreeMemory(d.device, r.giMem[i], nullptr);
    }
    for (VkPipelineLayout l : unique(r.aoLayouts)) d.DestroyPipelineLayout(d.device, l, nullptr);
    if (r.layout) d.DestroyPipelineLayout(d.device, r.layout, nullptr);
    if (r.set6Layout && r.set6Own) d.DestroyDescriptorSetLayout(d.device, r.set6Layout, nullptr);
    if (r.emptyLayout) d.DestroyDescriptorSetLayout(d.device, r.emptyLayout, nullptr);
    if (r.pool) d.DestroyDescriptorPool(d.device, r.pool, nullptr);
    if (r.sampler) d.DestroySampler(d.device, r.sampler, nullptr);
    if (r.sfence) d.DestroyFence(d.device, r.sfence, nullptr);
    if (r.qp) d.DestroyQueryPool(d.device, r.qp, nullptr);
    r = R{};
}

}   // namespace z12rays::rtmod
