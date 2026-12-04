// Per-frame work: a slot's constants and descriptor sets, the scene build recorded in the game's frame, the black box,
// and reflectFrame (every present).
#include "rt_internal.hpp"
#include "platform.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

using namespace z12rays::rt;

namespace z12rays::rtmod {

constexpr float kRebuildMove{1.0f / 3.0f}; // the camera moving this fraction of the static scene's radius replans it (well inside the radius)
constexpr float kLightRange{300.0f};                    // metres: lights whose sphere is farther from the camera are left out

// the light selection (pass 5) runs this frame: what the frame constants publish and what records it must agree
static bool selectionRuns() {
    return !(g.rtSkip & 4u) && r.lightsEnabled && r.cullFrame + 1 >= r.frameNo && r.cullLightAddr && r.cullLightBytes >= 160 && r.passAddr
        && r.eyeOff != UINT32_MAX && r.lightCount.b;
}

void writeSlotConstants(Host* h, Slot& s) {
    // TLAS instances: the static scene's pieces (custom index = the piece's first triangle, binding-table offset 0), then the
    // dynamic BLAS (custom index 0, offset 1), then the road layer (static: its half of the static scene's triangles): kernels
    // take static/dynamic from the offset and add the custom index to the primitive index (Z12RAYS_HIT_INST / Z12RAYS_HIT_PRIM)
    VkAccelerationStructureInstanceKHR in[kChunks + 2]{};
    const VkDeviceAddress dynRef{asAddress(h, s.dynBlas)};
    for (uint32_t i = 0; i <= kChunks + 1; i++) {
        in[i].transform.matrix[0][0] = in[i].transform.matrix[1][1] = in[i].transform.matrix[2][2] = 1.0f;
        in[i].mask = 0;
        in[i].flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        in[i].accelerationStructureReference = dynRef;   // (a valid reference while masked out)
    }
    // opacity per instance: shadow rays (no opacity flag of their own) test only the see-through pieces' triangles (alpha-tested,
    // glass, decals, terrain, vehicles); the opaque pieces' hits end them in hardware. Closest-hit rays force opaque anyway
    for (uint32_t i = 0; i <= kChunks + 1; i++) in[i].flags |= VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR;
    for (uint32_t i = 0; i < r.stat.chunks; i++)
        if (r.stat.blas[i].as) {
            in[i].mask = 0xFF; in[i].instanceCustomIndex = r.stat.chunkFirst[i]; in[i].accelerationStructureReference = asAddress(h, r.stat.blas[i]);
            if (i < r.stat.opaqueChunks) in[i].flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR | VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR;
        }
    in[kChunks].instanceShaderBindingTableRecordOffset = 1;
    if (s.dynTriCount) in[kChunks].mask = 0xFF;
    roadInstance(h, in[kChunks + 1]);
    std::memcpy(s.instances.p, in, sizeof in);
    // frame constants
    std::vector<uint8_t> fc(1024, 0);   // (frame constants: offsets up to 1020; the frame buffer is 4096 B)
    auto put64 = [&](uint32_t off, uint64_t v) { std::memcpy(&fc[off], &v, 8); };
    auto put32 = [&](uint32_t off, uint32_t v) { std::memcpy(&fc[off], &v, 4); };
    auto putF4 = [&](uint32_t off, float a, float b, float c2, float d2) { const float v[4]{ a, b, c2, d2 }; std::memcpy(&fc[off], v, 16); };
    for (size_t i = 0; i < 16 && i < r.pages.size(); i++) put64(uint32_t(i * 8), r.pages[i]);
    put64(128, bufAddress(h, r.cbvTable));
    put64(136, r.instAddr);
    put64(144, r.passFrame == r.frameNo ? r.passAddr : 0);   // (the game's per-frame constant buffers: only this frame's)
    put32(540, r.w2sOff);
    put32(588, std::min<uint32_t>(r.frameNo - r.statSwapFrame, 1000000u));   // frames since the static scene changed
    put32(592, g.reflSmooth);   // reflection hits: the light cache between cells
    put32(596, g.giMissSky);    // bounce hits the cache misses: their own sky ray
    put32(600, g.giYoung);      // young spots: more rays, wider filter
    put32(604, g.giCutKeep);    // history kept across camera cuts (validated)
    std::memcpy(&fc[608], &g.giSeedAge, 4);   // a cache seed's weight in frames
    put32(612, g.giDynFast);    // bounce light near moving cars: 4-frame window
    put32(616, g.lampGrate);    // gratings next to a lamp let it through   // worldToScreenPos0 in the pass constants (the screen passes check which view is theirs)
    put32(620, g.giDynSky);     // hits on cars: their own sky rays
    put32(624, g.skyFresh);     // no history, no cache cell of its size: coarser cells, then rays
    std::memcpy(&fc[628], &g.locMinD, 4);   // ray hits no nearer a local light than this
    put32(632, g.specAa);       // geometric specular AA on reflection rays
    put32(636, g.reflSunCache); // reflection hits: cached sun visibility
    put32(640, g.aniso);        // ray hits' texture footprint: the longest-to-shortest axis ratio at most
    for (uint32_t i = 0; i < 4; i++) put64(544 + i * 8, r.passFrame == r.frameNo && i < r.passCandN ? r.passCands[i] : 0);
    put32(576, r.passFrame == r.frameNo ? r.passCandN : 0u);
    put64(336, r.passFrame == r.frameNo ? r.sunDataAddr : 0);   // the forward light buffer (the kernel checks the sun's record)
    put32(344, r.sunIdOff);
    put32(348, uint32_t(std::min<uint64_t>(r.sunDataBytes, 0xFFFFFFFFu)));
    put32(152, r.shOff);
    put32(156, r.pssmOff);
    putF4(160, 1.0f / 3.14159265f, 1.0f / 3.14159265f, 1.0f / 3.14159265f, 0);   // the deferred composite's diffColor / pi: sun (its light-buffer colour
    putF4(176, 1.0f / 3.14159265f, 1.0f / 3.14159265f, 1.0f / 3.14159265f, 0);   // x exposure) and sky (ambientSH9, already exposed) as the game lights them
    putF4(192, 0.32f * r.terScale, 0.29f * r.terScale, 0.24f * r.terScale, 0);   // terrain albedo (until terrain materials), scaled to the game's
    putF4(208, 0.25f, 0.25f, 0.25f, 0);   // classic-path albedo
    put32(224, r.mode);
    put32(228, kSampleCap);
    put32(232, (r.stat.chunks && r.stat.blas[0].as ? 1u : 0u) | (s.dynTriCount ? 2u : 0u));
    const float maxT{2000.0f};
    std::memcpy(&fc[236], &maxT, 4);
    put32(240, r.instCap);
    put32(244, r.sunDirOff);
    put32(248, r.sunRadOff);
    for (uint32_t i = 0; i < 4; i++) put32(252 + i * 4, r.emisOff[i]);
    put32(268, r.texCount ? r.texCount : 1);   // lastFrameExposure, emissiveFallbackIntensity, -ExposureStrength, -ExposureStartEV
    const bool lightsOn{r.cullLightAddr && !r.cullPipes.empty() && r.lightsEnabled && r.cullFrame + 1 >= r.frameNo};
    put64(272, lightsOn ? r.cullLightAddr : 0);   // the game's clustered light list
    put64(280, lightsOn && selectionRuns() ? bufAddress(h, s.lights) : 0);   // this frame's selection from it (pass 5: only when it runs; a
                                                                             // slot's older selection could index a list since shrunk)
    uint32_t cookieMask{0};
    for (uint32_t i = 0; i < 8; i++) if (r.cookieViews[i] && s.texVersion == r.texVersion) cookieMask |= 1u << i;
    put32(288, cookieMask);   // cookies bound in this slot's set (slots kCookieSlot + i)
    put32(292, g.debugFlags | r.panelDebug);   // rt_debug_flags (kernel experiments), with the in-game debugger panel's view
    put32(296, r.eyeOff);       // eyePosWorld, cameraRemainder in the pass constants (the AO kernel's camera position)
    put32(300, r.remOff);
    std::memcpy(&fc[304], &r.aoRadius, 4);
    put32(308, r.aoRays);
    put32(312, g.aoAlpha);   // rt_ao_alpha (0 opaque, 1 closest-hit steps, 2 one traversal)
    put32(316, g.perPixel);   // reflections: 2 a ray per pixel (not one per glossy quad), 1 near-mirrors only, 0 the game's copies
    std::memcpy(&fc[320], &g.mirrorAlpha, 4);
    put32(324, (r.giOn ? 1u : 0u) | ((r.frameNo & 1u) << 1));   // bounce light on, the image written this frame
    std::memcpy(&fc[328], &g.giStrength, 4);
    std::memcpy(&fc[332], &g.giRange, 4);
    put32(352, g.giRays);   // bounce rays per quarter-resolution pixel
    const bool cloudOn{r.cloudView && s.texVersion == r.texVersion && r.cloudExtOff != UINT32_MAX && r.cloudBiasOff != UINT32_MAX};
    put32(356, cloudOn ? r.cloudExtOff : UINT32_MAX);   // cloud shadow cookie: half extent, snap bias offsets in the pass constants
    put32(360, r.cloudBiasOff);
    put32(372, r.sunOn ? g.sunShadow : 0u);   // ray-traced sun shadows
    put32(380, r.ready ? g.localShadows : 0u);   // ray-traced local-light shadows
    put32(384, g.localRays);
    put32(388, g.skyVis);   // long-range sky visibility in the AO term (0 off, 1 4 x 4 Gaussian, 2 2 x 2 bilinear)
    put32(392, g.emisGi ? 1u : 0u);   // emissive surfaces as light sources in the bounce light
    put32(400, g.giHalf ? 2u : 4u);   // bounce light resolution divisor
    { const float cut{r.sssrInfo[8] > 0 ? r.sssrInfo[8] : 0.16f}; std::memcpy(&fc[396], &cut, 4); }   // the SSSR roughness cut-off (GGX alpha, read back from the kernel)
    std::memcpy(&fc[376], &g.sunCone, 4);
    put32(404, g.rtFog);
    put32(408, g.rtCache && r.cache.b && r.cacheCleared ? 1u : 0u);   // world light cache   // ray-traced fog lighting (0 off, 1 on, 2 debug)
    put32(412, r.fwdOn ? g.rtTranslucent : 0u);   // ray-traced shadows on forward-lit surfaces (0: the shaders take the game's shadow maps)
    put32(416, g.fwdRays);                       // their sun rays per pixel
    put32(420, g.fwdLocal);                      // their local-light shadow rays per pixel at most (the game's forward lights cast none)
    put32(424, r.giOn && r.shadeAfterUp > 4 * r.shadeBeforeUp ? g.own : 0u);   // own lighting (the upsample runs before cluster_shade)
    put32(428, UINT32_MAX);                                                        // (set at the cluster_shade dispatch: the final AO slot)
    put32(432, r.fwdOn ? g.mirrors : 0u);   // ray-traced car mirrors (in the forward replacement shaders)
    std::memcpy(&fc[436], &g.meterSigma, 4);   // exposure metering: mask sigma (image heights) and floor weight
    std::memcpy(&fc[440], &g.meterFloor, 4);
    put32(464, r.fwdOn && g.glass ? 1u | (g.glassShare ? 2u : 0u) | (g.glassLit ? 4u : 0u) | (g.glassAb ? 8u : 0u) | (g.glassCheap << 4) : 0u);   // ray-traced reflections on smooth forward glass (in the forward replacement shaders)
    put32(468, g.mesopic);   // night vision (rods) in the tone mapping
    put32(476, g.giVel && r.velView && s.velBound == r.velView && r.frameNo - r.velFrame < 4 ? 1u : 0u);   // the velocity view bound and live (bounce light history)
    {   uint32_t u; std::memcpy(&u, &r.giShare, 4); put32(480, u); }
    put32(488, g.giSunCache);   // rt_gi_sun_cache
    put32(492, g.aoMode);   // rt_ao_mode
    put32(484, g.aoScreen);   // rt_ao_screen: AO's screen lane (0 off, 1 on, 2 debug)   // the share of bounce light texels that trace rays this frame (reflectFrame)
    put32(472, g.mirrorQ);   // mirror quality bits (ray cone from the mirror's curvature, shadow picks, smooth light cache)
    put32(444, g.tonemap);   // tone mapping: 1 the game's local exposure settings, 2 Z12RAYS's local adaptation (below)
    std::memcpy(&fc[448], &g.tmShadow, 4);
    std::memcpy(&fc[452], &g.tmHigh, 4);
    std::memcpy(&fc[456], &g.tmDetail, 4);
    std::memcpy(&fc[460], &g.tmBlur, 4);
    std::memcpy(&fc[496], &g.tmHue, 4);   // saturated highlights keep their colour
    put32(500, g.tmProbe);
    {   const float en[4]{ g.expNight / 100.0f, g.expNightLo, g.expNightHi, g.expProtect / 100.0f };   // global exposure: night bias (EV), its luminance range (log2 cd/m^2), protection fade
        std::memcpy(&fc[512], en, sizeof en); }
    put32(528, g.foliageSss);   // leaf translucency on ray hits
    std::memcpy(&fc[532], &g.foliageOpen, 4);   // foliage: share of the long-range sky occlusion taken back
    std::memcpy(&fc[580], &g.sunDim, 4);       // no sun rays for a sun this dim (moonlight)
    std::memcpy(&fc[584], &g.sunTerrain, 4);   // far terrain casts no ray-traced sun shadow
    std::memcpy(&fc[504], &g.tmRed, 4);   // red signal lights at a real signal red
    put32(368, r.frameNo);   // Z12RAYS's frame counter (the bounce light's sample sequence: the game's GTAO noise index repeats)
    put32(364, s.litBound && s.texVersion == r.texVersion && r.litFrame != UINT32_MAX && r.frameNo - r.litFrame < 3 && g.giLit ? 1u : 0u);   // bounce light: lit-pixel lookups
    std::memcpy(s.frame.p, fc.data(), fc.size());
}

// the black box: on a request file or an anomaly, the last ~20 s of per-frame rows as CSV, the module's switches and the
// request's own text (what the user saw) into <cache>/../z12rays-debug/<local time>/
void teleMaybeDump(Host* h) {
    const auto now{std::chrono::steady_clock::now()};
    if (now - r.telePoll < std::chrono::milliseconds(250)) return;
    r.telePoll = now;
    const std::string base{h->cacheDir + "/../z12rays-debug"};
    // the in-game panel's files, in the game's user folder (game_user_dir, written by the installer; else Steam's default)
    std::string user{configString(h, "game_user_dir", z12rays::plat::defaultGameUserDir())};
    if (!user.empty() && user.back() != '/' && user.back() != '\\') user += '/';
    auto fresh = [&](const std::string& f) { return z12rays::plat::mtime(f) >= g.startNs; };   // (written this session: a file from an earlier game is stale)
    std::string note;
    bool requested{false};
    for (const std::string& req : { base + "/request", user + "z12rays_debug_request.txt" }) {
        if (FILE* q{z12rays::plat::fopen(req.c_str(), "rb")}) {
            char buf[512]{}; const size_t n{std::fread(buf, 1, sizeof buf - 1, q)}; std::fclose(q); note.assign(buf, n);
            std::remove(req.c_str());
            requested = true;
        }
    }
    if (!user.empty()) {
        const bool panel{fresh(user + "z12rays_debug_view.txt")};   // (the panel's extension writes it when it loads)
        if (!panel) r.panelDebug = 0;
        else if (FILE* q{z12rays::plat::fopen((user + "z12rays_debug_view.txt").c_str(), "rb")}) {   // the panel's debug view (bits, or 0)
            char buf[32]{}; const size_t n{std::fread(buf, 1, sizeof buf - 1, q)}; std::fclose(q);
            if (n > 0) r.panelDebug = uint32_t(z12rays::plat::parseUnsigned(buf));   // (empty: read while the menu's heartbeat rewrites it, keep the last)
        }
        {   // the in-game ray tracing switch (Z12RAYS panel checkbox / Ctrl+Alt+R): "0" the game's screen-space effects, else RT
            bool ss{false};
            if (FILE* q{fresh(user + "z12rays_rt_mode.txt") ? z12rays::plat::fopen((user + "z12rays_rt_mode.txt").c_str(), "rb") : nullptr}) { char buf[8]{}; std::fread(buf, 1, sizeof buf - 1, q); std::fclose(q); ss = buf[0] == '0'; }
            if (ss != r.ssMode) { r.ssMode = ss; h->log("reflections: in-game switch: %s", ss ? "screen space (the game's passes)" : "ray tracing"); }
        }
        if (panel && !r.tele.empty()) {   // live status for the panel, once it is loaded (written to a temp name, then renamed: never half a file)
            const R::Tele& t{r.tele[(r.teleNext + R::kTeleRows - 1) % R::kTeleRows < r.tele.size() ? (r.teleNext + R::kTeleRows - 1) % R::kTeleRows : r.tele.size() - 1]};
            const std::string live{user + "z12rays_live.json"}, tmp{live + ".tmp"};
            std::string lastDump;   // (a Windows path's backslashes escaped: unescaped they made the file invalid JSON for the menu)
            jsonStr(lastDump, r.teleLastDir);
            if (FILE* o{z12rays::plat::fopen(tmp.c_str(), "wb")}) {
                std::fprintf(o, "{\"frame\":%u,\"exposure\":%.6g,\"sky_sh_dc\":%.4g,\"sun_traced\":%u,\"sun_blocked\":%u,\"px_vehicle_tri_gt24m\":%u,\"px_tri_gt300m\":%u,"
                    "\"longest_vehicle_blocker_m\":%.2f,\"longest_world_blocker_m\":%.2f,\"vehicle_blocker_t\":%.2f,\"world_blocker_t\":%.2f,\"dyn_tris\":%u,\"dyn_jobs\":%u,"
                    "\"tex_version\":%u,\"bindless_moves\":%u,\"rows\":%zu,\"last_dump\":%s,\"panel_debug\":%u,\"rt_on\":%u,\"frame_ms\":%.2f,"
                    "\"gpu\":{\"decode\":%.2f,\"blas\":%.2f,\"tlas\":%.2f,\"reflect\":%.2f,\"ao\":%.2f,\"sun\":%.2f,\"shade\":%.2f},\"static_tris\":%u}",
                    t.frame, t.exposure, t.skyDc, t.traced, t.blocked, t.bigDyn, t.sky, t.edgeDyn, t.edgeSta, t.tDyn, t.tSta, t.dynTris, t.dynJobs, t.texVersion, t.bindlessMoves,
                    r.tele.size(), lastDump.c_str(), r.panelDebug, r.ssMode ? 0u : 1u, g.liveFrameMs,
                    r.liveGpu[0], r.liveGpu[1], r.liveGpu[2], r.liveGpu[3], r.liveGpu[4], r.liveGpu[5], r.liveGpu[6], r.stat.count);
                std::fclose(o);
                z12rays::plat::renameFile(tmp, live);   // (Windows: std::rename does not replace an existing file)
            }
        }
        if (panel) {   // the settings for the in-game menu (every key with its default, z12rays.conf's values, the menu's), when they change
            std::string cj{configJson()};
            if (cj != r.liveConfig) {
                const std::string out{user + "z12rays_config.json"}, tmp{out + ".tmp"};
                if (FILE* o{z12rays::plat::fopen(tmp.c_str(), "wb")}) {
                    std::fwrite(cj.data(), 1, cj.size(), o);
                    std::fclose(o);
                    if (z12rays::plat::renameFile(tmp, out)) r.liveConfig = std::move(cj);
                }
            }
        }
    }
    const bool anomaly{!r.teleReason.empty() && now - r.teleLastDump > std::chrono::seconds(30)};
    if (!requested && !anomaly) { if (!r.teleReason.empty() && !anomaly) r.teleReason.clear(); return; }
    r.teleLastDump = now;
    const std::time_t tt{std::time(nullptr)};
    char stamp[32]; std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", std::localtime(&tt));
    const std::string dir{base + "/" + stamp};
    z12rays::plat::makeDirs(dir);
    if (FILE* o{z12rays::plat::fopen((dir + "/telemetry.csv").c_str(), "wb")}) {
        std::fprintf(o, "ms,frame,exposure,sky_sh_dc,sun_traced,sun_blocked,px_behind_vehicle_tri_gt24m,px_behind_tri_gt300m,longest_vehicle_blocker_m,longest_world_blocker_m,vehicle_blocker_t,world_blocker_t,dyn_tris,dyn_jobs,tex_version,bindless_moves,adopted,sun_share,sun_far\n");
        const size_t n{r.tele.size()};
        for (size_t i = 0; i < n; i++) {
            const R::Tele& t{r.tele[n == R::kTeleRows ? (r.teleNext + i) % n : i]};   // (oldest first)
            std::fprintf(o, "%.1f,%u,%.6g,%.4g,%u,%u,%u,%u,%.2f,%.2f,%.2f,%.2f,%u,%u,%u,%u,%u,%.3f,%.3f\n", t.ms, t.frame, t.exposure, t.skyDc, t.traced, t.blocked, t.bigDyn, t.sky,
                t.edgeDyn, t.edgeSta, t.tDyn, t.tSta, t.dynTris, t.dynJobs, t.texVersion, t.bindlessMoves, t.adopted, t.sunShare, t.sunFar);
        }
        std::fclose(o);
    }
    if (FILE* o{z12rays::plat::fopen((dir + "/reason.txt").c_str(), "wb")}) {
        std::fprintf(o, "%s\n%s\n", requested ? "requested" : r.teleReason.c_str(), note.c_str());
        std::fclose(o);
    }
    h->log("debug: black box written to %s (%s, %zu frames)", dir.c_str(), requested ? "requested" : r.teleReason.c_str(), r.tele.size());
    if (!requested) z12rays::plat::pruneDumps(base, 20);   // (the automatic ones: the newest 20 kept; a requested dump is never removed)
    r.teleLastDir = dir;
    r.teleReason.clear();
}

static void prepareSlot(Host* h, Slot& s) {
    DeviceData& d{*h->d};
    solveCalibration(h, s);   // its frame was kSlots frames ago
    if (r.qp && s.prepared && s.dynTriCount) {
        uint64_t t[2 * kQueries]{};   // (value, availability) pairs
        const uint32_t q0{uint32_t(&s - r.slots.data()) * kQueries};
        const VkResult qr{d.GetQueryPoolResults(d.device, r.qp, q0, kQueries, sizeof t, t, 16, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT)};
        auto have = [&](int i) { return t[2 * i + 1] != 0; };
        auto ms = [&](int a, int b) { return double(t[2 * b] - t[2 * a]) * r.tsPeriod / 1e6; };
        if ((qr == VK_SUCCESS || qr == VK_NOT_READY) && have(0) && have(1) && have(2) && have(3) && have(4) && have(5)) {
            r.gpuSeg[0] += ms(0, 1); r.gpuSeg[1] += ms(1, 2); r.gpuSeg[2] += ms(2, 3); r.gpuSeg[3] += ms(4, 5);
            r.gpuN++;
        }
        if ((qr == VK_SUCCESS || qr == VK_NOT_READY) && have(6) && have(7)) { r.aoMs += ms(6, 7); r.aoN++; }
        if ((qr == VK_SUCCESS || qr == VK_NOT_READY) && have(8) && have(9)) { r.sunMs += ms(8, 9); r.sunN++; }
        if ((qr == VK_SUCCESS || qr == VK_NOT_READY) && have(10) && have(11)) { r.shadeMs += ms(10, 11); r.shadeN++; }
    }
    if (r.cubeQp && r.cubeOn) {   // the reflection capture fill of this slot's frame (kSlots frames ago)
        uint64_t t2[4]{};
        const VkResult qr{d.GetQueryPoolResults(d.device, r.cubeQp, uint32_t(&s - r.slots.data()) * 2, 2, sizeof t2, t2, 16, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT)};
        if ((qr == VK_SUCCESS || qr == VK_NOT_READY) && t2[1] && t2[3] && t2[2] > t2[0]) { r.cubeMs += double(t2[2] - t2[0]) * r.tsPeriod / 1e6; r.cubeMsN++; }
    }
    static_cast<uint32_t*>(s.samples.p)[0] = 0;
    static_cast<uint32_t*>(s.samples.p)[3] = 0;
    // positions this slot probed kSlots frames ago: the camera, then every dynamic candidate (movement tracking)
    if (s.prepared && s.built) {
        const float* gp{static_cast<const float*>(s.gather.p)};
        if (std::isfinite(gp[0]) && std::abs(gp[0]) < 1e6) { r.eye = { gp[0], gp[1], gp[2] }; r.haveEye = true; }
        {   // over it, the camera of the view the AO pass matched to the screen (the lit view's, solveCalibration read it from this
            // slot): the copy above is the most-drawn view's, which in a free camera away from the car was another view's
            float lc[3]; std::memcpy(lc, &r.litViewDbg[24], 12);
            if (r.litViewDbg[20] != 0 && r.frameNo - r.litViewDbg[20] <= kSlots + 4 && std::isfinite(lc[0]) && std::isfinite(lc[1]) && std::isfinite(lc[2])
                && std::abs(lc[0]) < 1e6 && std::abs(lc[1]) < 1e6 && (lc[0] != 0 || lc[1] != 0 || lc[2] != 0)) { r.eye = { lc[0], lc[1], lc[2] }; r.haveEye = true; }
        }
        static uint32_t dbgN{0};
        if (g.debugJobs && dbgN < 6 && s.probeHashes.size() > 2000) {
            dbgN++;
            std::string o;
            for (size_t i : { size_t(0), size_t(500), size_t(1000), size_t(1500), size_t(1999) }) {
                const float* p{gp + (i + 1) * 4};
                char b[96]; snprintf(b, sizeof b, " [%zu %016llx: %.2f %.2f %.2f %.0f]", i, (unsigned long long)s.probeHashes[i], p[0], p[1], p[2], p[3]); o += b;
            }
            h->log("probe f%u eye %.2f %.2f %.2f%s", r.frameNo, gp[0], gp[1], gp[2], o.c_str());
        }
        for (size_t i = 0; i < s.probeHashes.size(); i++) {
            const float* p{gp + (i + 1) * 4};
            if (p[3] != 1.0f || !std::isfinite(p[0]) || std::abs(p[0]) > 1e6) continue;
            const std::array<float, 3> np{ p[0], p[1], p[2] };
            auto [it, fresh] {r.track.emplace(s.probeHashes[i], R::Track{ np, r.frameNo, r.frameNo, r.frameNo })};
            it->second.lastSeen = r.frameNo;
            if (!fresh) {
                const float dx{np[0] - it->second.pos[0]}, dy{np[1] - it->second.pos[1]}, dz{np[2] - it->second.pos[2]};
                if (dx * dx + dy * dy + dz * dz > 0.02f * 0.02f) {
                    // it moves again: back to dynamic (out of the live scene, or the planned one at its go-live), and it waits longer
                    // before it is baked again (something that moves now and then must not rebuild the static scene every few seconds)
                    const bool firstSinceSnap{it->second.lastMoved <= r.snapFrame && r.snapProps.count(s.probeHashes[i]) > 0};
                    const bool baked{r.propsInScene.erase(s.probeHashes[i]) > 0};
                    if (baked || firstSinceSnap) {
                        r.staticDirty = true;
                        it->second.stillNeed = std::min(it->second.stillNeed * 4, kStillFrames << 8);
                    }
                    it->second.lastMoved = r.frameNo;
                    it->second.pos = np;
                    r.missedProps.erase(s.probeHashes[i]);
                    if (r.haveEye) {   // moving, away from the player's car: traffic
                        const float ex{np[0] - r.eye[0]}, ey{np[1] - r.eye[1]}, ez{np[2] - r.eye[2]};
                        if (ex * ex + ey * ey + ez * ez > kPropNear * kPropNear) r.trafficFrame = r.frameNo;
                    }
                }
            }
        }
    }
    s.selected = false;
    s.recorded = false;
    writeSlotConstants(h, s);
    // descriptors (this slot's previous frame is done: kSlots frames back)
    writeDecodeSet(h, s.decodeSet, s.jobs, s.frame /* pages: unused by CPU bindless jobs? no: */, s.counter, s.dynTris, s.dynRecs, r.heightViews);
    writeDecodeSet(h, s.probeSet, s.probeJobs, s.frame, s.counter, s.gather, s.dynRecs, r.heightViews);
    writeDecodeSet(h, s.lightSet, s.probeJobs, s.frame, s.counter, s.lights, s.dynRecs, r.heightViews);
    {   // the decode pages binding must hold the arena page table: reuse the frame buffer's first 128 bytes (same layout)
        VkDescriptorBufferInfo pb{ s.frame.b, 0, 128 };
        VkWriteDescriptorSet w{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.decodeSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &pb, nullptr };
        d.UpdateDescriptorSets(d.device, 1, &w, 0, nullptr);
    }
    VkWriteDescriptorSetAccelerationStructureKHR wa{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR, nullptr, 1, &s.tlas.as };
    const Buf& st{r.stat.tris.b ? r.stat.tris : s.dynTris};
    const Buf& sr{r.stat.recs.b ? r.stat.recs : s.dynRecs};
    VkDescriptorImageInfo smp{ r.sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    VkDescriptorBufferInfo b[6]{ { sr.b, 0, VK_WHOLE_SIZE }, { s.dynRecs.b, 0, VK_WHOLE_SIZE }, { st.b, 0, VK_WHOLE_SIZE },
        { s.dynTris.b, 0, VK_WHOLE_SIZE }, { s.frame.b, 0, VK_WHOLE_SIZE }, { s.samples.b, 0, VK_WHOLE_SIZE } };
    VkWriteDescriptorSet w[8]{ { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, &wa, s.set6, 0, 0, 1, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, nullptr, nullptr, nullptr },
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.set6, 1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLER, &smp, nullptr, nullptr } };
    for (uint32_t i = 0; i < 6; i++) w[2 + i] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.set6, 2 + i, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &b[i], nullptr };
    d.UpdateDescriptorSets(d.device, 8, w, 0, nullptr);
    if (r.cache.b) {   // the world light cache (one buffer for all slots)
        const VkDescriptorBufferInfo cbi{ r.cache.b, 0, VK_WHOLE_SIZE };
        const VkWriteDescriptorSet cw{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.set6, 13, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &cbi, nullptr };
        d.UpdateDescriptorSets(d.device, 1, &cw, 0, nullptr);
    }
    {   // the game may destroy views (texture streaming): never leave a destroyed one in the kernel's array
        bool changed{false};
        std::lock_guard lk{h->core->mu};
        // (classic textures: the game destroys views as it streams textures and writes new ones into the material's sets: a slot
        // whose view went takes the one its set holds now, of the same format; one with none yet is tried again twice a second.
        // Left empty, the slot read the first texture of the array: a random texture all over that material in the mirrors)
        std::unordered_map<VkImage, VkImageView> byImage;   // (built when first needed: a live 2D view of each image)
        bool byImageBuilt{false};
        MatIndex matIdx;
        for (size_t i = 1; i < r.texViews.size(); i++) {
            VkImageView& v{r.texViews[i]};
            const bool gone{v && !h->core->views.count(v)};
            if (!gone && (v || r.frameNo % 30 != 0)) continue;
            if (i >= r.texSrcs.size()) r.texSrcs.resize(i + 1);
            TexSrc& src{r.texSrcs[i]};
            const VkFormat fmt{i < r.texFmts.size() ? r.texFmts[i] : VK_FORMAT_UNDEFINED};
            const VkDescriptorSet set0{src.set};
            VkImageView nv{relinkView(*h->core, src, fmt, &matIdx)};
            if (nv && src.set != set0) r.texWhy[5]++;   // (from the material's new set)
            if (!nv) {   // why not (status line), then another live view of the same image (streaming may view it anew)
                const auto si{src.set ? h->core->sets.find(src.set) : h->core->sets.end()};
                const auto ki{si != h->core->sets.end() ? si->second.imgs.find(src.key) : decltype(si->second.imgs.end()){}};
                const int why{!src.set ? 0 : si == h->core->sets.end() ? 1 : ki == si->second.imgs.end() ? 2 : !h->core->views.count(ki->second) ? 3 : 4};
                if (gone) r.texWhy[why]++;
                const VkImage img{i < r.texImgs.size() ? r.texImgs[i] : VK_NULL_HANDLE};
                if (img) {
                    if (!byImageBuilt) {
                        for (const auto& [vw, vi] : h->core->views) if (vi.type == VK_IMAGE_VIEW_TYPE_2D) byImage.emplace(vi.image, vw);
                        byImageBuilt = true;
                    }
                    if (auto bi{byImage.find(img)}; bi != byImage.end() && h->core->views.at(bi->second).format == fmt) nv = bi->second;
                }
            }
            if (gone) r.texLost++;
            if (nv) r.texRelinked++;
            if (gone || nv) {
                // the remap entries that use the slot: to slot 0 (none: the material's factors, z12rays_rt_common classicTex) while
                // it has no view, back once it has one (the road layer's halves: rewritten by its next build)
                const bool wasEmpty{!v};
                v = nv; changed = true;
                uint32_t* rm{static_cast<uint32_t*>(r.remapBuf.p)};
                if (rm && i < r.slotUsers.size() && (!nv || wasEmpty)) for (const uint32_t e : r.slotUsers[i]) rm[e] = nv ? uint32_t(i) : 0u;
                if (rm && !nv && r.roadRemapBase != UINT32_MAX) {
                    for (uint32_t e = 0; e < 2 * kRoadRemapSets * 32; e++) if (rm[r.roadRemapBase + e] == i) { rm[r.roadRemapBase + e] = 0; r.roadDirty = true; }
                }
                if (nv && wasEmpty) r.roadDirty = r.roadDirty || !r.road.empty();
            }
        }
        for (VkImageView& v : r.heightViews)
            if (v && !h->core->views.count(v)) { v = VK_NULL_HANDLE; changed = true; }
        if (g_fillView && !h->core->views.count(g_fillView)) { g_fillView = VK_NULL_HANDLE; changed = true; }
        for (VkImageView& v : r.cookieViews)
            if (v && !h->core->views.count(v)) { v = VK_NULL_HANDLE; changed = true; }
        if (r.cloudView && !h->core->views.count(r.cloudView)) { r.cloudView = VK_NULL_HANDLE; changed = true; }
        if (r.litView && !h->core->views.count(r.litView)) { r.litView = VK_NULL_HANDLE; changed = true; }
        if (r.litDepthView && !h->core->views.count(r.litDepthView)) { r.litDepthView = VK_NULL_HANDLE; changed = true; }
        for (VkImageView& v : r.aoViews)
            if (v && !h->core->views.count(v)) { v = VK_NULL_HANDLE; changed = true; }
        if (r.aoCur && !h->core->views.count(r.aoCur)) r.aoCur = VK_NULL_HANDLE;
        if (r.velView && !h->core->views.count(r.velView)) { r.velView = VK_NULL_HANDLE; changed = true; }
        if (changed) r.texVersion++;
    }
    if (s.texVersion != r.texVersion) {   // classic/terrain textures (every slot needs a valid view)
        VkImageView fill{VK_NULL_HANDLE};
        for (VkImageView v : r.texViews) if (v) { fill = v; break; }
        if (!fill) fill = g_fillView;
        if (!fill) for (VkImageView v : r.cookieViews) if (v) { fill = v; break; }
        if (fill) {
            std::vector<VkDescriptorImageInfo> ti(kTexSlots, { VK_NULL_HANDLE, fill, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL });
            for (size_t i = 0; i < r.texViews.size() && i < kCookieSlot - 4; i++) if (r.texViews[i]) ti[i].imageView = r.texViews[i];
            for (uint32_t i = 0; i < 8; i++) if (r.cookieViews[i]) ti[kCookieSlot + i].imageView = r.cookieViews[i];
            if (r.cloudView) ti[kCookieSlot - 1].imageView = r.cloudView;
            for (uint32_t i = 0; i < 2; i++) if (r.aoViews[i]) ti[kCookieSlot - 2 - i].imageView = r.aoViews[i];
            if (r.velView) ti[kCookieSlot - 4].imageView = r.velView;
            VkDescriptorBufferInfo rb{ r.remapBuf.b, 0, VK_WHOLE_SIZE };
            VkDescriptorImageInfo li[2]{ { VK_NULL_HANDLE, r.litView ? r.litView : fill, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
                                         { VK_NULL_HANDLE, r.litDepthView ? r.litDepthView : fill, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } };
            VkWriteDescriptorSet tw[4]{ { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.set6, 8, 0, kTexSlots, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, ti.data(), nullptr, nullptr },
                { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.set6, 9, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &rb, nullptr },
                { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.set6, 11, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &li[0], nullptr, nullptr },
                { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, s.set6, 12, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &li[1], nullptr, nullptr } };
            d.UpdateDescriptorSets(d.device, 4, tw, 0, nullptr);
            s.litBound = r.litView && r.litDepthView;
            for (uint32_t i = 0; i < 2; i++) s.aoBound[i] = r.aoViews[i];
            s.velBound = r.velView;
            s.texVersion = r.texVersion;
        }
    }
    s.prepared = true;
}

// this frame's scene, recorded into the game's command buffer at the first ray-tracing pass of the frame (GTAO's
// main pass, else the SSSR intersection; both in the same command buffer): dynamic selection and decode, light
// selection, dynamic BLAS, TLAS (caller holds g_reflectMu)
void recordFrameBuild(Host* h, VkCommandBuffer cb, Slot& s) {
    DeviceData& d{*h->d};
    s.recorded = true;
    if (r.lastBuiltFrame != r.frameNo) { r.prevBuiltSlot = r.lastBuiltSlot; r.prevBuiltFrame = r.lastBuiltFrame; }
    r.lastBuiltSlot = uint32_t(&s - r.slots.data()); r.lastBuiltFrame = r.frameNo;   // (the reflection capture uses it next frame)
    if (!s.selected) selectDynamic(h, s);
    if (r.passFrame != r.frameNo) r.passMissFrame = r.frameNo;   // (no main pass constants this frame: the shaders fall back to the game's shadow maps)
    if (r.cache.b && !r.cacheCleared && d.CmdFillBuffer) {   // the world light cache starts empty (key 0 = free)
        d.CmdFillBuffer(cb, r.cache.b, 0, VK_WHOLE_SIZE, 0);
        barrier(h, cb, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
        r.cacheCleared = true;
    }
    const uint32_t q0{r.recordSlot * kQueries};
    if (r.qp && r.timing) { r.qreset(cb, r.qp, q0, kQueries); r.ts(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.qp, q0); }   // (bottom of pipe: after the game's earlier work, so the segment is only ours)
    d.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.pipe);
    if (s.probeN) {   // where every candidate is (for the next selections and the still/moving tracking)
        d.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.pl, 0, 1, &s.probeSet, 0, nullptr);
        uint32_t pp[16]{ 4, s.probeN, 4096u, 1u };   // (one thread per job)
        d.CmdPushConstants(cb, g.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 64, pp);
        d.CmdDispatch(cb, (s.probeN + 63) / 64, 1, 1);
    }
    if (selectionRuns()) {
        // local lights: the live count (copied at the culling dispatch) -> the lights nearest the camera
        barrier(h, cb, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
        d.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.pl, 0, 1, &s.lightSet, 0, nullptr);
        const uint64_t ca{bufAddress(h, r.lightCount)};
        uint32_t lp[16]{ 5, uint32_t(std::min<uint64_t>(r.cullLightBytes / 160, 65536)), kMaxLights, 1u,
            uint32_t(r.passAddr), uint32_t(r.passAddr >> 32), uint32_t(r.cullLightAddr), r.eyeOff, uint32_t(r.cullLightAddr >> 32),
            uint32_t(ca), uint32_t(ca >> 32), 0, 0, 0, 0, 0 };
        std::memcpy(&lp[15], &kLightRange, 4);
        d.CmdPushConstants(cb, g.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 64, lp);
        d.CmdDispatch(cb, 1, 1, 1);
        r.lightPasses++;
    }
    barrier(h, cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT);
    if (r.camBuf && r.eyeOff != UINT32_MAX && r.passFrame == r.frameNo) {   // (this frame's constants, from a live buffer)
        bool live{false};
        { std::lock_guard lk{h->core->mu}; auto bi{h->core->buffers.find(r.camBuf)}; live = bi != h->core->buffers.end() && r.camOff + r.eyeOff + 12 <= bi->second.size; }
        if (live) { const VkBufferCopy cc{ r.camOff + r.eyeOff, 0, 12 }; r.copy(cb, r.camBuf, s.gather.b, 1, &cc); }
    }
    s.built = true;
    if (r.lightDumpState == 1 && r.lightAddr) {   // debug dump of the light list as the GPU has it here
        VkBuffer lb{}; VkDeviceSize lo{0};
        {
            std::lock_guard lk{h->core->mu};
            for (auto& [b, bi] : h->core->buffers)
                if (bi.addr && r.lightAddr >= bi.addr && r.lightAddr < bi.addr + bi.size) { lb = b; lo = r.lightAddr - bi.addr; break; }
        }
        const VkDeviceSize n{std::min<VkDeviceSize>(r.lightBytes, 1u << 20)};
        if (lb && makeBuf(h, r.lightDump, n, 0, false, true)) {
            barrier(h, cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            const VkBufferCopy cc{ lo, 0, n };
            r.copy(cb, lb, r.lightDump.b, 1, &cc);
            r.lightDumpState = 2; r.lightDumpFrame = r.frameNo;
        }
    }
    if (s.dynTriCount) {
        if (!s.keep.empty() && s.keepFrom < r.slots.size()) {   // kept objects' triangles and records from the last frame's slot
            const Slot& ps{r.slots[s.keepFrom]};
            barrier(h, cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            r.copy(cb, ps.dynTris.b, s.dynTris.b, uint32_t(s.keep.size()), s.keep.data());
            r.copy(cb, ps.dynRecs.b, s.dynRecs.b, uint32_t(s.keep.size()), s.keep.data());
            barrier(h, cb, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
        }
        r.fill(cb, s.counter.b, 0, 64, 0);
        barrier(h, cb, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
        d.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.pl, 0, 1, &s.decodeSet, 0, nullptr);
        uint32_t pc[16]{ 3, kDynCap, 4096u, 1u };
        d.CmdPushConstants(cb, g.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 64, pc);
        d.CmdDispatch(cb, s.dynJobs, 1, 1);
        if (r.qp && r.timing) r.ts(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.qp, q0 + 1);
        barrier(h, cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR);
        recordBuild(h, cb, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, triGeometry(h, s.dynTris, s.dynTriCount), s.dynTriCount,
            VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR | VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR, s.dynBlas, s.scratch, s.update);
        (s.update ? r.nRefit : r.nBuild)++;
        barrier(h, cb, VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
            VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR);
        if (r.qp && r.timing) r.ts(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.qp, q0 + 2);
    }
    recordBuild(h, cb, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, instGeometry(h, s.instances), kChunks + 2,
        VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR, s.tlas, s.scratch);
    barrier(h, cb, VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,   // (+ the forward shaders later in the frame)
        VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_SHADER_READ_BIT);
    if (r.qp && r.timing) r.ts(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, r.qp, q0 + 3);
}

// every present (game thread)
void reflectFrame(Host* h, bool enabled, uint32_t mode, float staticPeriodS) {
    {   // the share of bounce light texels that trace rays: rt_gi_rate samples per texel per second at the rendered frame rate
        // (an average of the frame intervals), at least a quarter; 1 at or below that rate
        const auto now{std::chrono::steady_clock::now()};
        if (r.giLastT.time_since_epoch().count() != 0) {
            const double dt{std::chrono::duration<double>(now - r.giLastT).count()};
            if (dt > 1e-4 && dt < 0.5) r.giDt = r.giDt > 0 ? r.giDt * 0.95 + dt * 0.05 : dt;
        }
        r.giLastT = now;
        const float fps{r.giDt > 0 ? float(1.0 / r.giDt) : 0.0f};
        r.giShare = g.giRate == 0 || fps <= float(g.giRate) ? 1.0f : std::clamp(float(g.giRate) / fps, 0.25f, 1.0f);
    }
    Core& c{*h->core};
    const auto tf0{std::chrono::steady_clock::now()};
    reflectInitFinish(h, false);   // (the pipelines built in the background: r.init from here on)
    if (!enabled) {   // switched off live: stop now, free 8 frames later (command buffers already recorded still use it)
        if (reflectInitState() == 1) return;   // (still building: stopped once it has finished)
        if (r.init && !r.stopping) { std::lock_guard rl{g_reflectMu}; reflectStop(h); r.stopping = true; r.stopFrames = 0; }
        else if (r.stopping && ++r.stopFrames >= 8) reflectShutdown(h);
        else if (!r.init && (r.failed || c.captureState.load() == 4)) reflectShutdown(h);
        return;
    }
    if (r.stopping) return;   // finish the stop before starting again
    std::unique_lock rl{g_reflectMu};
    if (r.failed) {   // (a failed start, e.g. the game's screen-space reflections off: once the in-game switch (or Z12RAYS's guard in the mod)
                      // turns the ray tracing on after it, start again)
        if (++r.failPoll % 60 != 0) return;
        std::string user{configString(h, "game_user_dir", z12rays::plat::defaultGameUserDir())};
        if (!user.empty() && user.back() != '/' && user.back() != '\\') user += '/';
        const std::string sw{user + "z12rays_rt_mode.txt"};
        char b[4]{};
        if (FILE* q{z12rays::plat::mtime(sw) > r.failedAtNs ? z12rays::plat::fopen(sw.c_str(), "rb") : nullptr}) { std::fread(b, 1, 1, q); std::fclose(q); }
        if (b[0] != '1') return;
        h->log("reflections: the in-game switch turned on after a failed start: starting again");
        r.failed = false; r.failedAtNs = 0;
    }
    if (g.rtSkip & 8u) { if (c.captureState.load() == 4) c.captureState.store(0); }   // (rt_skip 8: no draw capture, experiment)
    else if (c.captureState.load() == 0) c.captureState.store(4);   // continuous capture
    r.mode = mode;
    // the last finished frame's draws -> dynamic jobs every frame, all jobs when a static rebuild is due
    std::vector<Draw> draws;
    {
        std::lock_guard lk{c.mu};
        draws.swap(c.readyDraws);
    }
    const float since{std::chrono::duration<float>(std::chrono::steady_clock::now() - r.lastStatic).count()};
    if (r.ready && r.snapState == 0 && (r.planConfigRadius != g.staticRadius || r.planCull != g.staticCull || r.planCarry != g.staticCarry || (!g.staticProps && !r.propsInScene.empty()))) r.staticDirty = true;   // (rt_static_radius / rt_static_cull / rt_static_carry changed: replan)
    const float dx{r.eye[0] - r.staticEye[0]}, dy{r.eye[1] - r.staticEye[1]}, move{kRebuildMove * (r.planRadius > 0 ? r.planRadius : sceneRadius())};
    const bool due{r.init && r.staticStage == 0 && r.snapState == 0
        && (!r.ready || (r.haveEye && dx * dx + dy * dy > move * move && since > 1.0f) || (r.staticDirty && since > 2.0f)
            || (r.pendingProps > 0 && since > 30.0f) || since > std::max(staticPeriodS, 60.0f))};   // (each rebuild captures a whole frame and
                                                                                                         // rebuilds millions of triangles: rarely)
    // the static plan needs every draw of a frame; otherwise the core records only the draws the per-frame dynamic build
    // needs (capture filter): ask for full capture, plan two frames later with a frame that was recorded whole
    bool planNow{false};
    if (due && !r.fullPending) { r.fullPending = true; r.fullSince = r.frameNo; }
    if (r.fullPending && r.frameNo >= r.fullSince + 2) { planNow = true; r.fullPending = false; }
    c.captureAll.store(!r.init || r.fullPending || !g.captureFilter);
    const bool staticDue{planNow};
    JobSet js;
    std::vector<uint64_t> jsIds;
    bool haveJs{false};
    if (!draws.empty() && (!r.init || staticDue)) {   // (the dynamic jobs are built inside each frame: selectDynamic)
        const auto tb0{std::chrono::steady_clock::now()};
        sortDraws(draws);   // (the road pieces' layering order)
        std::lock_guard lk{c.mu};
        js = buildJobs(c, draws, !staticDue);
        haveJs = true;
        r.staticJobsMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tb0).count();
    }
    if (haveJs) {
        absorbJobSet(h, js, staticDue);
        jsIds = jobIds(js, r.passAddr, nullptr);
        if (!js.pipeClass.empty()) {   // publish the capture classes (pipelines not in it stay recorded until classified)
            for (auto& [p, cl] : js.pipeClass) r.pipeClass[p] = cl;
            if (h->setCaptureClass) {   // (the core allocates the map: this module may be reloaded while threads still hold it)
                const std::vector<std::pair<VkPipeline, uint8_t>> v(r.pipeClass.begin(), r.pipeClass.end());
                h->setCaptureClass(v.data(), v.size());
            }
            // and the sets that hold the left-out colour pipelines' pass constants: the core notes a camera hint at each new
            // binding of them (Draw::camHint). With only the recorded draws naming cameras, a frame without a vehicle or road
            // decal in view (a free camera over a race track) had none: no pass constants for the kernels, the AO fully open
            uint32_t mask{0};
            {   std::lock_guard lk{c.mu};
                for (auto& [p, cl] : js.pipeClass) {
                    if (cl != 2) continue;
                    const auto pi{c.pipes.find(p)};
                    if (pi == c.pipes.end() || !pi->second.vs || !pi->second.fs) continue;
                    const auto vi{g.vs.find(pi->second.vs)};
                    const auto fi{g.fs.find(pi->second.fs)};
                    if (vi != g.vs.end() && vi->second.valid && vi->second.pass.ok() && vi->second.pass.set < 8 && fi != g.fs.end() && !fi->second.empty)
                        mask |= 1u << vi->second.pass.set;
                }
            }
            if (mask && (c.camHintMask.load() & mask) != mask) { c.camHintMask.fetch_or(mask); h->log("camera hints from the draws left out of the capture: pass constants in set(s) mask %#x", c.camHintMask.load()); }
        }
    }
    if (!r.init) {
        if (draws.size() > 2000) r.warmFrames++;   // a level is rendering (not a loading screen)
        if (!r.bindlessSet || r.pages.empty() || r.warmFrames < 300) return;
        if (reflectInitState() == 0) {   // the pipelines are built on a worker; the game's own passes meanwhile (reflectInitFinish)
            h->log("reflections: building the ray-tracing pipelines in the background (the game's own effects until they are ready)");
            rl.unlock();
            reflectInitStart(h);
        }
        return;
    }
    if ((r.frameNo & 31u) == 0) adoptNewPipes(h);   // (pipelines the game rebuilt after a graphics setting changed)
    if (staticDue && haveJs) { const auto tq0{std::chrono::steady_clock::now()}; updateCbvTable(h); planSnapshot(h, js, jsIds);
        r.planMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tq0).count(); }
    else if (!draws.empty()) roadCapture(h, draws);   // (the road surfaces the live scene lacks, from the frames between plans)
    if (r.frameNo % 300 == 0)   // forget objects not probed for a while (they keep their place in the static scene until it moves on)
        for (auto it{r.track.begin()}; it != r.track.end();) {
            if (r.frameNo - it->second.lastSeen > 900 && !r.propsInScene.count(it->first)) it = r.track.erase(it);
            else ++it;
        }
    if (r.lightDumpState == 0 && g.dumpLights) r.lightDumpState = 1;
    r.lightsEnabled = g.localLights;
    r.aoOn = g.rtAo; r.aoRadius = g.aoRadius; r.aoRays = g.aoRays; r.timing = g.rtTiming;
    if (r.lightDumpState == 2 && r.frameNo > r.lightDumpFrame + kSlots + 2) {
        if (FILE* f{z12rays::plat::fopen((h->cacheDir + "/lights.bin").c_str(), "wb")}) {
            std::fwrite(r.eye.data(), 4, 3, f);
            std::fwrite(r.lightDump.p, 1, std::min<size_t>(r.lightBytes, 1u << 20), f);
            std::fclose(f);
        }
        h->log("reflections: light list dumped (%llu bytes)", (unsigned long long)r.lightBytes);
        r.lightDumpState = 3;
    }
    if (r.lightDumpState == 3 && !g.dumpLights) r.lightDumpState = 0;
    bool startDecode{false};
    if (r.snapState == 2 && r.snapFlag.p && static_cast<uint32_t*>(r.snapFlag.p)[0] == r.snapTag) { r.snapState = 0; startDecode = true; }
    else if (r.snapState == 1 && r.frameNo - r.snapStateFrame > kPlanFresh) {   // (see beforeSssr: never copied in time, replan with fresh addresses)
        h->log("reflections: static plan dropped: no SSR pass within %u frames of it (its game buffer addresses may be gone)", kPlanFresh);
        StaticScene old; old.snap = r.snapBuf;
        r.retired.push_back({ r.frameNo + 600, old });
        r.snapBuf = {};
        r.snapState = 0;
        r.staticDirty = true;
        r.snapTimeouts++;
    }
    else if (r.snapState != 0 && r.frameNo - r.snapStateFrame > 600) {
        // the snapshot copy rides in the game's SSR pass: with SSR switched off, or a frame the game re-recorded and never
        // submitted, it never lands. Drop the plan (its buffer retired, not freed: a late submission may still write it); the
        // next rebuild plans afresh
        h->log("reflections: static plan dropped: its snapshot %s within 600 frames", r.snapState == 1 ? "was never copied (no SSR pass)" : "copy never completed");
        StaticScene old; old.snap = r.snapBuf;
        r.retired.push_back({ r.frameNo + 600, old });
        r.snapBuf = {};
        r.snapState = 0;
        r.snapTimeouts++;
    }
    {   // (timing: the static build's CPU work runs at the present; any long one is a hitch)
        const int st0{int(r.staticStage)};
        const auto ts0{std::chrono::steady_clock::now()};
        g_sc.n = 0; g_sc.t = ts0;
        staticStep(h, startDecode);
        const double ms{std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ts0).count()};
        if (ms > 5.0) {
            std::string parts;
            for (int i = 0; i < g_sc.n; i++) { char b[64]; std::snprintf(b, sizeof b, " %s %.1f", g_sc.name[i], g_sc.ms[i]); parts += b; }
            h->log("reflections: static build step %d -> %d took %.1f ms on the present (%s)", st0, int(r.staticStage), ms, parts.c_str());
        }
    }
    roadStep(h);
    // retire old static scenes
    for (auto it{r.retired.begin()}; it != r.retired.end();)
        if (it->first <= r.frameNo) { recycleScene(h, it->second, r.spare); it = r.retired.erase(it); } else ++it;
    // next frame's slot
    const uint32_t k{r.frameNo % kSlots};
    const auto tp0{std::chrono::steady_clock::now()};
    prepareSlot(h, r.slots[k]);
    r.prepMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tp0).count();
    r.recordSlot = k;
    if (g.cubeDump != r.cubeDumpSeen) { r.cubeDumpSeen = g.cubeDump; if (g.cubeDump) r.cubeDumpWant = true; }
    if (r.cubeDumpAt && r.frameNo >= r.cubeDumpAt && r.cubeDumpBuf.p) {   // (debug dump written: raw rgba16f per face)
        r.cubeDumpAt = 0;
        const size_t face{size_t(r.cubeSize) * r.cubeSize * 8};
        for (uint32_t l = 0; l < r.cubeLayers; l++) {
            const std::string fn{h->cacheDir + "/cube-" + std::to_string(l) + ".raw"};
            if (FILE* f{z12rays::plat::fopen(fn.c_str(), "wb")}) { std::fwrite(static_cast<const char*>(r.cubeDumpBuf.p) + l * face, 1, face, f); std::fclose(f); }
        }
        h->log("reflections: reflection capture: cube dumped (%u faces %ux%u rgba16f) to %s/cube-*.raw", r.cubeLayers, r.cubeSize, r.cubeSize, h->cacheDir.c_str());
    }
    if (!r.cubeGamePipes.empty() && h->setSkipPipes) {   // reflection capture: only scene geometry is skipped in a face's scene (the sky,
        std::vector<std::pair<VkPipeline, uint64_t>> gp;     // full-screen passes and anything else Z12RAYS cannot draw stay the game's)
        { std::lock_guard lk{c.mu}; if (c.pipesCreated.load() != r.cubeSkipPipesSeen) { r.cubeSkipPipesSeen = c.pipesCreated.load();
            for (auto& [p, pi] : c.pipes) if (pi.bp == VK_PIPELINE_BIND_POINT_GRAPHICS && pi.vs) gp.push_back({ p, pi.vs }); } }
        if (!gp.empty()) {
            std::vector<VkPipeline> skip;
            for (auto& [p, vs] : gp) {
                auto vi{r.cubeVs.find(vs)};
                if (vi == r.cubeVs.end()) {
                    char fn[512];
                    std::snprintf(fn, sizeof fn, "%s/%016llx.spv", c.spvDir.c_str(), static_cast<unsigned long long>(vs));
                    vi = r.cubeVs.emplace(vs, analyse(fn)).first;
                }
                if (vi->second.valid && vi->second.mode != None) skip.push_back(p);
            }
            h->setSkipPipes(skip.data(), skip.size());
            r.cubeSkipPipesN = uint32_t(skip.size());
            h->log("reflections: reflection capture: %u of %zu graphics pipelines draw scene geometry (skipped in face scenes)", r.cubeSkipPipesN, gp.size());
        }
    }
    if (r.cubeSeen && r.cubeSeen != r.cubeImage) {   // reflection capture: a new cube once the old one's frames are done (setupCube takes c.mu)
        if (!r.cubeImage) setupCube(h, r.cubeSeen);
        else if (r.cubeSwitchAt == 0) r.cubeSwitchAt = r.frameNo + kSlots + 2;
        else if (r.frameNo >= r.cubeSwitchAt) { r.cubeSwitchAt = 0; setupCube(h, r.cubeSeen); }
    }
    {
        std::lock_guard lk{c.mu};
        for (VkPipeline p : r.gamePipes) {
            if (!livePipe(c, p, 0)) continue;
            Substitute& sub{c.subs[p]};
            sub.pipe = r.pipe; sub.layout = r.layout; sub.firstExtraSet = 5;
            sub.extraSets = { r.bindlessSet, r.slots[k].set6 };
            sub.before = beforeSssr;
            sub.after = afterSssr;
            sub.atDispatch = atSssrDispatch;
            sub.enabled = r.ready && !r.ssMode && g.rtSssr;   // the game's own pass until the static scene exists (rt_sssr=0: always; the in-game switch off)
        }
        for (size_t gi = 0; gi < r.aoGamePipes.size(); gi++) {   // ray-traced AO in place of GTAO's main pass (the frame's scene is built at its bind)
            if (!livePipe(c, r.aoGamePipes[gi], 1)) continue;
            Substitute& sub{c.subs[r.aoGamePipes[gi]]};
            sub.pipe = r.aoPipes[gi]; sub.layout = r.aoLayouts[gi]; sub.firstExtraSet = 5;
            sub.extraSets = { r.bindlessSet, r.slots[k].set6 };
            sub.before = beforeAo; sub.after = afterAo; sub.atDispatch = nullptr;
            sub.enabled = r.ready && !r.ssMode && r.aoOn && r.aoPipes[gi] != VK_NULL_HANDLE;
        }
        for (size_t ri = 0; ri < r.resolveGamePipes.size(); ri++) {   // the temporal resolve with short history on near-mirror pixels
            if (!livePipe(c, r.resolveGamePipes[ri], 2)) continue;
            Substitute& sub{c.subs[r.resolveGamePipes[ri]]};
            VkPipelineLayout gl{};
            if (auto pi{c.pipes.find(r.resolveGamePipes[ri])}; pi != c.pipes.end()) gl = pi->second.layout;
            sub.pipe = r.resolvePipes[ri]; sub.layout = gl; sub.firstExtraSet = 0; sub.extraSets.clear();
            sub.before = nullptr; sub.after = nullptr; sub.atDispatch = nullptr;
            sub.enabled = r.ready && !r.ssMode && g.rtSssr && g.sharpTemporal && r.resolvePipes[ri] != VK_NULL_HANDLE;
        }
        const bool giOn{r.ready && !r.ssMode && r.aoOn && g.rtGi && r.giReady && std::any_of(r.aoPipes.begin(), r.aoPipes.end(), [](VkPipeline p) { return p != VK_NULL_HANDLE; })};
        r.giOn = giOn;
        for (size_t si3 = 0; si3 < r.shadeGamePipes.size(); si3++) {   // cluster_shade + the bounce light into the diffuse light info
            if (!livePipe(c, r.shadeGamePipes[si3], 3)) continue;
            Substitute& sub{c.subs[r.shadeGamePipes[si3]]};
            sub.pipe = r.shadePipes[si3]; sub.layout = r.shadeLayouts[si3]; sub.firstExtraSet = 5;
            sub.extraSets = { r.bindlessSet, r.slots[k].set6 };
            sub.before = beforeShade; sub.after = afterShade; sub.atDispatch = atShadeDispatch;
            sub.enabled = (giOn || (r.ready && !r.ssMode && g.localShadows != 0)) && r.shadePipes[si3] != VK_NULL_HANDLE;
        }
        r.sunOn = r.ready && !r.ssMode && g.sunShadow != 0;   // (off: the game draws its shadow maps again: their skip needs sunOn)
        {   // reflection capture: the cube the prefilter reads (a new one is taken once the old one's frames are done); the core skips
            // its raster faces while Z12RAYS fills them (rt_cube 2: they are drawn, and Z12RAYS's rays are checked against them)
            const bool fmtOk{(r.cubeFormat == VK_FORMAT_R16G16B16A16_SFLOAT && r.cubePipeRgba16f) || (r.cubeFormat == VK_FORMAT_B10G11R11_UFLOAT_PACK32 && r.cubePipeR11g11b10f)};
            r.cubeOn = r.ready && !r.ssMode && g.rtCube != 0 && r.cubeImage && r.cubeView && r.cubeStorage && fmtOk && r.cubeSwitchAt == 0 && r.cubeSeen == r.cubeImage;
            c.skipKeep.store(g.rtCube == 2 || g.rtCube == 3);
            c.trackImage.store(r.cubeOn ? r.cubeImage : VK_NULL_HANDLE);
            c.skipImage.store(r.cubeOn ? r.faceImage : VK_NULL_HANDLE);
        }
        for (size_t su = 0; su < r.sunGamePipes.size(); su++) {   // ray-traced sun shadows in place of the cascade mask
            if (!r.sunOn) { c.subs.erase(r.sunGamePipes[su]); continue; }   // (off: the game's pass untouched, no callbacks)
            if (!livePipe(c, r.sunGamePipes[su], 4)) continue;
            Substitute& sub{c.subs[r.sunGamePipes[su]]};
            sub.pipe = r.sunPipes[su]; sub.layout = r.sunLayouts[su]; sub.firstExtraSet = 5;
            sub.extraSets = { r.bindlessSet, r.slots[k].set6 };
            sub.before = beforeSun; sub.after = afterSun; sub.atDispatch = atSunDispatch;
            sub.enabled = r.sunOn && r.sunPipes[su] != VK_NULL_HANDLE;
        }
        r.fogOn = r.ready && !r.ssMode && g.rtFog != 0;
        for (size_t fi = 0; fi < r.fogGamePipes.size(); fi++) {   // ray-traced fog lighting in place of the game's fog pass
            if (!livePipe(c, r.fogGamePipes[fi], 5)) continue;
            Substitute& sub{c.subs[r.fogGamePipes[fi]]};
            sub.pipe = r.fogPipes[fi]; sub.layout = r.fogLayouts[fi]; sub.firstExtraSet = 5;
            sub.extraSets = { r.bindlessSet, r.slots[k].set6 };
            sub.before = beforeFog; sub.after = nullptr; sub.atDispatch = nullptr;
            sub.enabled = r.fogOn && r.fogPipes[fi] != VK_NULL_HANDLE;
        }
        r.meterOn = r.ready && g.meter != 0;
        for (size_t mi = 0; mi < r.meterGamePipes.size(); mi++) {   // fixation-weighted exposure metering in place of the game's histogram
            if (!r.meterOn || !r.meterPipes[mi]) { c.subs.erase(r.meterGamePipes[mi]); continue; }   // (off: the game's pass untouched)
            if (!livePipe(c, r.meterGamePipes[mi], 11)) continue;
            Substitute& sub{c.subs[r.meterGamePipes[mi]]};
            sub.pipe = r.meterPipes[mi]; sub.layout = r.meterLayouts[mi]; sub.firstExtraSet = 5;
            sub.extraSets = { r.bindlessSet, r.slots[k].set6 };
            sub.before = nullptr; sub.after = nullptr; sub.atDispatch = nullptr;
            sub.enabled = true;
        }
        r.expOn = r.ready && g.expNight != 0;
        for (size_t ei = 0; ei < r.expGamePipes.size(); ei++) {   // the global exposure with the night bias
            if (!r.expOn || !r.expPipes[ei]) { c.subs.erase(r.expGamePipes[ei]); continue; }   // (off: the game's pass untouched)
            if (!livePipe(c, r.expGamePipes[ei], 13)) continue;
            Substitute& sub{c.subs[r.expGamePipes[ei]]};
            sub.pipe = r.expPipes[ei]; sub.layout = r.expLayouts[ei]; sub.firstExtraSet = 5;
            sub.extraSets = { r.bindlessSet, r.slots[k].set6 };
            sub.before = nullptr; sub.after = nullptr; sub.atDispatch = nullptr;
            sub.enabled = true;
        }
        r.tmOn = r.ready && g.tonemap != 0;
        for (size_t ti = 0; ti < r.tmGamePipes.size(); ti++) {   // the combine pass with Z12RAYS's local adaptation
            if (!r.tmOn || !r.tmPipes[ti]) { c.subs.erase(r.tmGamePipes[ti]); continue; }   // (off: the game's pass untouched)
            if (!livePipe(c, r.tmGamePipes[ti], 12)) continue;
            Substitute& sub{c.subs[r.tmGamePipes[ti]]};
            sub.pipe = r.tmPipes[ti]; sub.layout = r.tmLayouts[ti]; sub.firstExtraSet = 5;
            sub.extraSets = { r.bindlessSet, r.slots[k].set6 };
            sub.before = nullptr; sub.after = nullptr; sub.atDispatch = nullptr;
            sub.enabled = true;
        }
        {   // ray-traced shadows on forward-lit surfaces: the core's replacement pipelines (their set 5 is the core's heap layout,
            // which must be the bindless layout this module binds there)
            const bool layoutOk{c.set6Layout && r.set6Layout == c.set6Layout && r.bindlessLayout && r.bindlessLayout == c.heapLayout.load()};
            if (!layoutOk && c.gfxCreated.load() && !r.fwdLayoutWarned) {
                r.fwdLayoutWarned = true;
                h->log("reflections: forward shadows off: the core's set 5/6 layouts are not this module's (bindless %s)", r.bindlessLayout == c.heapLayout.load() ? "same" : "differs");
            }
            r.fwdOn = r.ready && !r.ssMode && g.rtTranslucent != 0 && layoutOk && c.gfxCreated.load() != 0;
            c.gfxSet5.store(r.bindlessSet);
            c.gfxSet6.store(fwdSet6);
            c.gfxEnable.store(r.fwdOn ? (g.fwdKinds & 7u) : 0u);
            // the game's sun shadow maps: skipped while no reader is left
            const uint64_t orph{c.gfxOrphanBinds.load()}, kept{c.gfxSkips.load()};
            if (orph != r.lastOrphans) { r.lastOrphans = orph; r.orphanFrame = r.frameNo; }
            if (kept != r.lastKept) { r.lastKept = kept; r.keptFrame = r.frameNo; }
            const bool skip{g.shadowSkip != 0 && r.sunOn && r.fwdOn && g.rtTranslucent == 1 && (g.fwdKinds & 7u) == 7u && r.shadowImg[0]
                && r.frameNo - r.orphanFrame > 120 && r.frameNo - r.keptFrame > 120 && r.frameNo - r.passMissFrame > 120 && r.frameNo > 240
                && r.spotAtlasImg != r.shadowImg[0] && (!r.shadowImg[1] || r.spotAtlasImg != r.shadowImg[1])   // (never the local lights' atlas: lamps beyond the ray budget read it)
                // with traffic about, the game's shadow passes are drawn (rt_shadow_skip 1; 2: skipped always): a car outside the camera's
                // view is drawn there only, and without them it dropped out of the scene, its shadow gone or missing its off-screen
                // parts (57-87 of the selected parts undrawn per frame in traffic; 1-2 with the passes). They cost 0.7-2 ms
                && (g.shadowSkip != 1 || r.frameNo - r.trafficFrame > 900)};
            if (skip != r.shadowSkipOn) { r.shadowSkipOn = skip; r.skipSwitches++; }
            for (size_t i = 0; i < c.depthSkip.size(); i++) c.depthSkip[i].store(skip && i < 2 ? r.shadowImg[i] : VK_NULL_HANDLE);
            if (skip && g.shadowSkip == 3 && r.spotAtlasImg) c.depthSkip[2].store(r.spotAtlasImg);   // (measurement only: the spot atlas too; lamps beyond the ray budget lose their shadows)
            c.depthSkipOn.store(skip);
        }
        for (VkPipeline p : r.cullPipes) {
            if (!livePipe(c, p, 6)) continue;
            Substitute& sub{c.subs[p]};
            sub.pipe = VK_NULL_HANDLE; sub.enabled = false; sub.before = nullptr; sub.after = nullptr;
            sub.atDispatch = atCullDispatch;
        }
        for (VkPipeline p : r.gc.scatterPipes) {   // the game's GPU culling: observed (its registry; the views' constants before a plan)
            if (!livePipe(c, p, 7)) continue;
            Substitute& sub{c.subs[p]};
            sub.pipe = VK_NULL_HANDLE; sub.enabled = false; sub.before = nullptr; sub.after = nullptr;
            sub.atDispatch = atGpuCullScatter;
        }
        for (VkPipeline p : r.gc.finalizePipes) {
            if (!livePipe(c, p, 8)) continue;
            Substitute& sub{c.subs[p]};
            sub.pipe = VK_NULL_HANDLE; sub.enabled = false; sub.before = nullptr; sub.after = nullptr;
            sub.atDispatch = atGpuCullFinalize;
        }
        for (VkPipeline p : r.aoUpPipes) {   // the GTAO upsample: observed (the final AO view; its order against cluster_shade)
            if (!livePipe(c, p, 10)) continue;
            Substitute& sub{c.subs[p]};
            sub.pipe = VK_NULL_HANDLE; sub.enabled = false; sub.before = nullptr; sub.after = nullptr;
            sub.atDispatch = atAoUpDispatch;
        }
        for (VkPipeline p : r.cubeGamePipes) {   // the reflection capture's prefilter: observed (the fill is recorded at its dispatch)
            if (!livePipe(c, p, 9)) continue;
            Substitute& sub{c.subs[p]};
            sub.pipe = VK_NULL_HANDLE; sub.enabled = false; sub.before = nullptr; sub.after = nullptr;
            sub.atDispatch = atCubeDispatch; sub.atDispatchRecords = true;
        }
        c.anySubs.store(true);
    }
    r.frameNo++;
    const auto now{std::chrono::steady_clock::now()};
    r.cpuMs += std::chrono::duration<double, std::milli>(now - tf0).count();
    r.cpuN++;
    if (now - r.lastLog > std::chrono::seconds(5)) {
        // the status lines (rt_status_log=1): the block runs regardless, it also resets the 5 s accumulators
        auto slog = [&](const char* fmt, auto... args) { if (g.statusLog) h->log(fmt, args...); };
        r.lastLog = now;
        if (!r.cubeGamePipes.empty()) {
            std::string chk;
            const double cubeMsAvg{r.cubeMsN ? r.cubeMs / r.cubeMsN : 0.0}; (void)cubeMsAvg;
            if (g.rtCube == 2 && r.cubeStats.p) {   // per face: Z12RAYS's rays against the game's raster texels
                const int32_t* st{static_cast<const int32_t*>(r.cubeStats.p)};
                for (int f = 0; f < 6; f++) {
                    const uint32_t n{uint32_t(st[f * 8])};
                    if (!n) continue;
                    char b[96];
                    std::snprintf(b, sizeof b, " face %d: game/Z12RAYS x%.2f (|log2| %.2f, %.0f%% within 1.41x, %u)", f, std::exp2(double(st[f * 8 + 1]) / 256.0 / n),
                        double(uint32_t(st[f * 8 + 2])) / 256.0 / n, 100.0 * uint32_t(st[f * 8 + 3]) / n, n);
                    chk += b;
                }
                std::memset(r.cubeStats.p, 0, 256);
            }
            if (r.cubeStats.p) {   // (debug: each layer's camera as the fill saw it)
                std::string cams;
                const float* fl{static_cast<const float*>(r.cubeStats.p)};
                for (int l = 0; l < 6; l++) { const float* q{fl + 64 + l * 8}; char b[120];
                    std::snprintf(b, sizeof b, " L%d fwd (%.2f %.2f %.2f) eye (%.1f %.1f %.1f) f%u;", l, q[0], q[1], q[2], q[3], q[4], q[5], reinterpret_cast<const uint32_t*>(q)[6]); cams += b; }
                slog("reflections: reflection capture cameras:%s", cams.c_str());
            }
            slog("reflections: reflection capture %s (GPU %.2f ms per fill): %llu fills, %llu faces (%llu with another face's eye, %llu with last frame's, unfilled %llu, no pass constants %llu, no scene %llu), %llu prefilter dispatches; core: %llu face scenes, %llu copies, %llu draws skipped%s",
                r.cubeOn ? (g.rtCube == 2 ? "checked" : g.rtCube == 3 ? "half (debug)" : "ray traced") : "the game's", r.cubeMsN ? r.cubeMs / r.cubeMsN : 0.0, static_cast<unsigned long long>(r.cubeFills), static_cast<unsigned long long>(r.cubeFaces),
                static_cast<unsigned long long>(r.cubeBorrowed), static_cast<unsigned long long>(r.cubeStoredEye), static_cast<unsigned long long>(r.cubeNoDraw), static_cast<unsigned long long>(r.cubeNoPass), static_cast<unsigned long long>(r.cubeNoScene),
                static_cast<unsigned long long>(r.cubeBinds), static_cast<unsigned long long>(c.skippedPasses.load()), static_cast<unsigned long long>(c.trackedPasses.load()), static_cast<unsigned long long>(c.skippedDraws.load()), chk.c_str());
            r.cubeMs = 0; r.cubeMsN = 0;
        }
        uint64_t subsN{0};
        { std::lock_guard lk{c.mu}; subsN = c.substitutions; }
        slog("reflections: static %u tris, dynamic %u tris (%u jobs), exposure %.4g, sky SH DC %.4g, sun (light buffer) %.4g %.4g %.4g%s, %llu substitutions, mode %u",
            r.stat.count, r.slots[k].dynTriCount, r.slots[k].dynJobs, r.calExposure, r.calShDc, r.sssrInfo[12], r.sssrInfo[13], r.sssrInfo[14],
            r.sssrInfo[15] > 0.5f ? "" : " (not found: fog radiance)", static_cast<unsigned long long>(subsN), r.mode);
        slog("reflections: road layer %s: %u pieces (%u triangles) in the TLAS, %zu in the pool (%zu buffers, generation %u); since the last line %u captured, %u builds (GPU max %.2f avg %.2f ms, decode avg %.2f; %u for a scene gone), %u dropped, %u without a texture slot",
            !g.roadLayer ? "off" : r.roadLive >= 0 ? "live" : "empty", r.roadLivePieces, r.roadLiveTris, r.road.size(), r.roadPools.size(), r.roadGen,
            r.roadCaptured, r.roadBuilds, r.roadMsMax, r.roadMsN ? r.roadMsSum / r.roadMsN : 0.0, r.roadMsN ? r.roadDecMs / r.roadMsN : 0.0, r.roadStale, r.roadDropped, r.roadNoTex);
        {   // (where the pool's pieces are, from their sample points: how many within 50 / 150 m of the camera, the nearest)
            uint32_t n50{0}, n150{0}, known{0}; float best{1e9f}; std::array<float, 3> bp{};
            for (const RoadPiece& rp : r.road) {
                if (!rp.hasPos) continue;
                known++;
                float d{1e9f};
                for (const auto& q : rp.pos) d = std::min(d, std::sqrt((q[0] - r.eye[0]) * (q[0] - r.eye[0]) + (q[1] - r.eye[1]) * (q[1] - r.eye[1])));
                n50 += d < 50; n150 += d < 150;
                if (d < best) { best = d; bp = rp.pos[0]; }
            }
            slog("reflections: road layer pieces: %u of %zu placed, %u within 50 m, %u within 150 m; nearest %.1f m (%.1f %.1f %.1f; camera %.1f %.1f %.1f)",
                known, r.road.size(), n50, n150, best, bp[0], bp[1], bp[2], r.eye[0], r.eye[1], r.eye[2]);
        }
        {   // the frames' draws put in GPU order by the core (Draw::cb/idx), and what that changed in the road layering order
            const std::array<uint64_t, 5> now{ c.orderFrames.load(), c.orderSorted.load(), c.orderUnranked.load(), c.orderSecDraws.load(), c.orderUs.load() };
            std::array<uint64_t, 5> d{};
            for (size_t i = 0; i < 5; i++) d[i] = now[i] - r.ordLast[i];
            r.ordLast = now;
            slog("reflections: draw order: %llu frames (keys %.0f us per frame), %llu of them out of GPU order, %llu draws of command buffers not submitted by the present, %llu secondary draws; %llu sorted (%.0f draws moved, %.0f us each); road captures: %u, %u with another layering order in arrival order (%llu piece pairs the other way round, %llu pieces compared); against the last capture %llu (GPU order) and %llu (arrival order) of %llu pairs the other way round",
                (unsigned long long)d[0], d[0] ? double(d[4]) / double(d[0]) : 0.0, (unsigned long long)d[1], (unsigned long long)d[2], (unsigned long long)d[3],
                (unsigned long long)r.ordSorts, r.ordSorts ? double(r.ordMoved) / double(r.ordSorts) : 0.0, r.ordSorts ? double(r.ordSortUs) / double(r.ordSorts) : 0.0,
                r.roadOrdChecks, r.roadOrdDiffer, (unsigned long long)r.roadOrdPairs, (unsigned long long)r.roadOrdPieces,
                (unsigned long long)r.roadStabGpu, (unsigned long long)r.roadStabArr, (unsigned long long)r.roadStabPairs);
            const uint32_t checks{r.roadOrdChecks};
            const uint64_t wholeFlip{r.roadStabGpu};
            r.roadOrdChecks = r.roadOrdDiffer = 0; r.roadOrdPairs = r.roadOrdPieces = 0; r.ordSorts = r.ordMoved = r.ordSortUs = 0;
            r.roadStabGpu = r.roadStabArr = r.roadStabPairs = 0;
            slog("reflections: road order by view: main pass %llu of %llu pairs the other way round against the last capture; other passes %llu of %llu against the main one; %.1f passes, %.1f pieces only other passes drew, %llu moved between main and other since the last capture; known orders overturned: road captures %llu of %llu (ties %llu, only other passes %llu, main %llu), plans %llu of %llu (%llu only other passes drew kept; stored order against the last plan: %llu of %llu pairs the other way round, %llu between materials); flipped pairs of one material: main %llu, other passes %llu, whole %llu of %llu%s%s",
                (unsigned long long)r.roadMainFlip, (unsigned long long)r.roadMainPairs, (unsigned long long)r.roadCrossFlip, (unsigned long long)r.roadCrossPairs,
                checks ? double(r.roadPassN) / checks : 0.0, checks ? double(r.roadSideOnly) / checks : 0.0, (unsigned long long)r.roadSideChange,
                (unsigned long long)r.roadContra, (unsigned long long)r.roadKnownN, (unsigned long long)r.roadContraTie, (unsigned long long)r.roadContraSide, (unsigned long long)r.roadContraMain,
                (unsigned long long)r.planContra, (unsigned long long)r.planKnownN, (unsigned long long)r.planKeptSide,
                (unsigned long long)r.planFlip, (unsigned long long)r.planFlipPairs, (unsigned long long)r.planFlipDiff,
                (unsigned long long)r.roadMainSame, (unsigned long long)r.roadCrossSame, (unsigned long long)r.roadWholeSame, (unsigned long long)wholeFlip,
                r.roadFlipSample.empty() ? "" : "; flipped: ", r.roadFlipSample.c_str());
            r.roadMainFlip = r.roadMainPairs = r.roadCrossFlip = r.roadCrossPairs = r.roadSideOnly = r.roadSideChange = r.roadPassN = 0;
            r.roadKnownN = r.roadContra = r.planKnownN = r.planContra = 0; r.roadFlipSample.clear();
            r.roadMainSame = r.roadCrossSame = r.roadWholeSame = r.roadContraTie = r.roadContraSide = r.roadContraMain = 0;
            r.planFlip = r.planFlipDiff = r.planFlipPairs = r.planKeptSide = 0;
        }
        r.roadCaptured = r.roadBuilds = r.roadStale = r.roadDropped = r.roadNoTex = 0; r.roadMsMax = r.roadMsSum = r.roadDecMs = 0; r.roadMsN = 0;
        {   size_t none{0};
            for (size_t i = 1; i < r.texViews.size(); i++) none += !r.texViews[i];
            slog("reflections: classic textures: %zu slots, %zu without a view now (the game destroyed it), %u destroyed and %u read again since the last line (%u from the material's new set); not from the set or the image: no source %u, set gone %u, key gone %u, view gone %u, other format %u",
                r.texViews.size(), none, r.texLost, r.texRelinked, r.texWhy[5], r.texWhy[0], r.texWhy[1], r.texWhy[2], r.texWhy[3], r.texWhy[4]);
            r.texLost = 0; r.texRelinked = 0; std::memset(r.texWhy, 0, sizeof r.texWhy); }
        slog("reflections: cloud shadow cookie %s (half extent at %u, snap bias at %u); last-frame scene for the bounce light %s (set %u binding %u, depth binding %u, %u view changes)",
            r.cloudView ? "bound" : "not seen", r.cloudExtOff, r.cloudBiasOff, r.litView ? "bound" : "not seen", r.litBind.set, r.litBind.binding, r.litDepthBind.binding, r.litChanges);
        {   uint32_t lw{0}, lh{0}, lm{0};
            std::unique_lock lk{c.mu};
            if (auto vi{c.views.find(r.litDepthView)}; r.litDepthView && vi != c.views.end()) {
                lm = vi->second.baseMip;
                if (auto ii{c.images.find(vi->second.image)}; ii != c.images.end()) { lw = std::max(ii->second.extent.width >> lm, 1u); lh = std::max(ii->second.extent.height >> lm, 1u); }
            }
            lk.unlock();
            float cam[3]; std::memcpy(cam, &r.litViewDbg[24], 12);
            slog("reflections: last frame's main view (mirror/glass lit lookups, scene debug view, the module's camera): frame %u (now %u, lit history seen at %u), camera %.1f %.1f %.1f (module camera %.1f %.1f %.1f); lit depth %ux%u mip %u; cameras refreshed at the submit %u times",
                r.litViewDbg[20], r.frameNo, r.litFrame, cam[0], cam[1], cam[2], r.eye[0], r.eye[1], r.eye[2], lw, lh, lm, r.camRefreshes);
            r.camRefreshes = 0; }
        slog("reflections: final AO %s (%zu upsample pipeline(s), output set %u binding %u, %u dispatches, %u view changes); cluster_shade after the upsample %u, before %u, same command buffer %u; own lighting %u; velocity input %s (set %u binding %u, %u changes, %ux%u format %d mip %u; final AO %ux%u); light cookies from cluster_shade %u frames (%u changes; binding %u/%u, atlas %u/%u, %zu shade pipelines); bounce light traced share %.2f at %.0f fps",
            r.aoViews[0] && r.aoViews[1] ? "bound (2 views)" : r.aoViews[0] ? "bound (1 view)" : "not seen", r.aoUpPipes.size(), r.aoUpOut.set, r.aoUpOut.binding, r.aoUpN, r.aoFinalChanges, r.shadeAfterUp, r.shadeBeforeUp, r.shadeSameCbAsUp, g.own, r.velView ? (r.frameNo - r.velFrame < 4 ? "bound" : "stale") : (r.aoUpVel.ok() ? "not seen" : "no binding"), r.aoUpVel.set, r.aoUpVel.binding, r.velChanges,
            r.velW, r.velH, r.velFmt, r.velMip, r.aoW, r.aoH, r.cookieFromShade, r.cookieChanges, r.shadeCookieBind[0].set, r.shadeCookieBind[0].binding, r.spotAtlasBind.set, r.spotAtlasBind.binding, r.shadeGamePipes.size(), r.giShare, r.giDt > 0 ? 1.0 / r.giDt : 0.0);
        {   auto q = [](std::vector<float>& v, double f) { if (v.empty()) return 0.0f; const size_t i{size_t(f * (v.size() - 1))}; std::nth_element(v.begin(), v.begin() + i, v.end()); return v[i]; };
            const size_t ns{r.chkSky.size()}, nu{r.chkSun.size()};
            const float s25{q(r.chkSky, 0.25)}, s50{q(r.chkSky, 0.5)}, s75{q(r.chkSky, 0.75)}, u25{q(r.chkSun, 0.25)}, u50{q(r.chkSun, 0.5)}, u75{q(r.chkSun, 0.75)};
            slog("reflections: terrain colour scale %.3f", r.terScale);
            slog("reflections: lit pixel / Z12RAYS's model: sky-lit hits %.2f (%.2f..%.2f, %zu), sunlit hits %.2f (%.2f..%.2f, %zu); bindless set moved %u times (%u with another layout; %llu swapped for the game's current one at our dispatches)",
                s50, s25, s75, ns, u50, u25, u75, nu, r.bindlessMoves, r.bindlessOtherLayout, static_cast<unsigned long long>(h->core->watchSwaps.load()));
            r.chkSky.clear(); r.chkSun.clear();
            }
        if (r.cpuN) slog("reflections CPU per frame: present %.2f ms (slot %.2f, static jobs %.2f, static plan %.2f), in frame %.2f ms (jobs %.2f, ids %.2f, selection %.2f), draws/frame %zu",
            r.cpuMs / r.cpuN, r.prepMs / r.cpuN, r.staticJobsMs / r.cpuN, r.planMs / r.cpuN, (r.buildMs + r.idsMs + r.selMs) / r.cpuN, r.buildMs / r.cpuN,
            r.idsMs / r.cpuN, r.selMs / r.cpuN, draws.size());
        r.cpuMs = r.buildMs = r.prepMs = r.idsMs = r.planMs = r.selMs = r.staticJobsMs = 0; r.cpuN = 0;
        if ((g.aoScreen == 2 || g.aoScreen == 4) && r.aoScrRays) { slog("reflections: AO screen lane: %.1f %% of %llu sampled rays answered on screen, %.1f %% traced in the BVH; %.1f %% of %llu waves had a BVH ray", 100.0 * double(r.aoScrRays - r.aoScrBvh) / double(r.aoScrRays), (unsigned long long)r.aoScrRays, 100.0 * double(r.aoScrBvh) / double(r.aoScrRays), r.aoScrWaves ? 100.0 * double(r.aoScrWavesBvh) / double(r.aoScrWaves) : 0.0, (unsigned long long)r.aoScrWaves); r.aoScrRays = r.aoScrBvh = r.aoScrWaves = r.aoScrWavesBvh = 0; }
        if (r.gpuN) slog("reflections GPU per frame: dynamic decode+probe %.2f ms, dynamic BLAS %.2f ms, TLAS %.2f ms, kernel %.2f ms, AO %.2f ms (%u frames)", r.gpuSeg[0] / r.gpuN,
            r.gpuSeg[1] / r.gpuN, r.gpuSeg[2] / r.gpuN, r.gpuSeg[3] / r.gpuN, r.aoN ? r.aoMs / r.aoN : 0.0, r.aoN);
        if (r.sunN || r.shadeN) slog("reflections GPU per frame: sun shadow mask %.2f ms (%u frames), cluster shade + local shadows + bounce %.2f ms (%u frames)",
            r.sunN ? r.sunMs / r.sunN : 0.0, r.sunN, r.shadeN ? r.shadeMs / r.shadeN : 0.0, r.shadeN);
        for (int i = 0; i < 4; i++) r.liveGpu[i] = r.gpuN ? float(r.gpuSeg[i] / r.gpuN) : 0.0f;   // (the in-game menu's costs)
        r.liveGpu[4] = r.aoN ? float(r.aoMs / r.aoN) : 0.0f;
        r.liveGpu[5] = r.sunN ? float(r.sunMs / r.sunN) : 0.0f;
        r.liveGpu[6] = r.shadeN ? float(r.shadeMs / r.shadeN) : 0.0f;
        r.sunMs = r.shadeMs = 0; r.sunN = r.shadeN = 0;
        r.aoMs = 0; r.aoN = 0;
        {   uint32_t u[8]; std::memcpy(u, r.sssrInfo, 32);
            slog("reflections: SSSR trace %ux%u of %ux%u, samples per quad %u, variance-guided %u, rays %u, max intersections %u, roughness threshold %.3f, temporal stability %.3f, variance threshold %.4f",
                u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], r.sssrInfo[8], r.sssrInfo[9], r.sssrInfo[10]); }
        if ((g.debugFlags & 64u) && ((g.debugFlags >> 12) & 0xFFFFu) && r.stackDbg[0] >= 100 && r.stackDbg[0] <= 108) {   // (no road decal at the first hit: every static surface within 1 m)
            std::string ls;
            for (uint32_t k = 0; k < r.stackDbg[0] - 100; k++) {
                const uint32_t* w{&r.stackDbg[1 + k * 6]};
                float op, al, dt; std::memcpy(&op, &w[1], 4); std::memcpy(&al, &w[2], 4); std::memcpy(&dt, &w[3], 4);
                char b[160]; std::snprintf(b, sizeof b, " | tri %u +%.3f m: opacity %.3f, albedo %.3f, decal %u, kind %u", w[0], dt, op, al, w[4], w[5]); ls += b;
            }
            slog("reflections: scene view probe at %u,%u /256: %u static surfaces (the first no road decal)%s", (g.debugFlags >> 12) & 255u, (g.debugFlags >> 20) & 255u, r.stackDbg[0] - 100, ls.c_str());
        }
        if ((g.debugFlags & 64u) && ((g.debugFlags >> 12) & 0xFFFFu) && r.stackDbg[0] <= 8) {   // (the scene view's stack probe: topmost first)
            std::string ls;
            for (uint32_t k = 0; k < r.stackDbg[0]; k++) {
                const uint32_t* w{&r.stackDbg[1 + k * 6]};
                float op, vis, al[3]; std::memcpy(&op, &w[1], 4); std::memcpy(&vis, &w[2], 4); std::memcpy(al, &w[3], 12);
                uint32_t prim; std::memcpy(&prim, &al[2], 4);
                const uint32_t ord{w[0] & 0x3FFFFFFFu}; const char* nar{(w[0] >> 30) & 1u ? " narrow" : ""};   // (bit 30: the decode's narrow flag)
                char b[176];
                if (((g.debugFlags >> 8) & 15u) == 11u) {   // (the maps at full detail: opacity, colour brightness, the opacity map's size)
                    uint32_t tw, th; std::memcpy(&tw, &al[1], 4); std::memcpy(&th, &al[2], 4);
                    std::snprintf(b, sizeof b, " | order %u%s: opacity map %.3f, colour map %.3f (opacity slot %u %ux%u, colour slot %u)", ord, nar, op, al[0], (w[2] >> 12) & 1023u, tw, th, w[2] >> 22);
                } else if (((g.debugFlags >> 8) & 15u) == 10u) {   // (material data: opacity factor, used maps, opacity / colour map slots, colour factor, flags)
                    uint32_t fl; std::memcpy(&fl, &al[1], 4);
                    std::snprintf(b, sizeof b, " | order %u%s: opacity factor %.3f used %03x opacity slot %u colour slot %u colour factor %.3f layer flags %08x instance colour %08x", ord, nar, op, w[2] & 0xFFFu, (w[2] >> 12) & 1023u, w[2] >> 22, al[0], fl, prim);
                } else {
                    uint16_t h0 = uint16_t(prim & 0xFFFFu), h1 = uint16_t(prim >> 16);
                    auto half2f = [](uint16_t hv) { const uint32_t e = (hv >> 10) & 31u, m = hv & 1023u; float v = e == 0 ? m / 1024.0f / 16384.0f : std::ldexp(1.0f + m / 1024.0f, int(e) - 15); return (hv & 0x8000u) ? -v : v; };
                    std::snprintf(b, sizeof b, " | %.1f cm below: order %u%s coverage %.3f visibility %.2f brightness %.3f fade %.1f..%.1f m", al[1] * 100.0f, ord, nar, op, vis, al[0], prim ? half2f(h1) : 0.0f, prim ? half2f(h0) : 0.0f);
                }
                ls += b;
            }
            slog("reflections: scene view probe at %u,%u /256: %u decal layers%s", (g.debugFlags >> 12) & 255u, (g.debugFlags >> 20) & 255u, r.stackDbg[0], ls.c_str());
        }
        if (g.debugFlags & 32u) slog("reflections: GI probe reference %.4f %.4f %.4f (hits %.0f/256) | history %.4f %.4f %.4f (w %.2f) | out %.4f %.4f %.4f sky vis %.3f | engine sky %.4f %.4f %.4f sun %.3f",
            r.giDbg[0], r.giDbg[1], r.giDbg[2], r.giDbg[3], r.giDbg[4], r.giDbg[5], r.giDbg[6], r.giDbg[7], r.giDbg[8], r.giDbg[9], r.giDbg[10], r.giDbg[11],
            r.giDbg[12], r.giDbg[13], r.giDbg[14], r.giDbg[15]);
        if (g.debugFlags & (1u << 28)) slog("reflections: reflection probe: origin %.2f %.2f %.2f t %.2f | tri %.1f %.1f %.1f / ... / %.1f %.1f %.1f | %s prim %.0f category %.0f | straight up: t %.1f | hit: hole slot %.0f, in a hole %.0f",
            r.aoDbg[0], r.aoDbg[1], r.aoDbg[2], r.aoDbg[3], r.aoDbg[4], r.aoDbg[5], r.aoDbg[6], r.aoDbg[12], r.aoDbg[13], r.aoDbg[14],
            r.aoDbg[7] > 0.5f ? "dynamic" : "static", r.aoDbg[11], r.aoDbg[15], r.aoDbg[8], r.aoDbg[9], r.aoDbg[10]);
        if (g.debugFlags & 32u) slog("reflections: AO probe P %.2f %.2f %.2f ndc %.5f | cam %.2f %.2f %.2f vis %.3f | rel %.2f %.2f %.2f radius %.2f | N %.2f %.2f %.2f noise index %.0f",
            r.aoDbg[0], r.aoDbg[1], r.aoDbg[2], r.aoDbg[3], r.aoDbg[4], r.aoDbg[5], r.aoDbg[6], r.aoDbg[7], r.aoDbg[8], r.aoDbg[9], r.aoDbg[10], r.aoDbg[11],
            r.aoDbg[12], r.aoDbg[13], r.aoDbg[14], r.aoDbg[15]);
        if ((g.debugFlags & 32u) && (g.debugFlags & (1u << 19))) {   // (the camera ray's hit as the shading sees it)
            float fv[6]; std::memcpy(fv, r.hitDbg, sizeof fv);
            slog("reflections: probe hit albedo %.3f %.3f %.3f opacity %.2f kind %u roughness %.2f | record %08x %08x %08x %08x",
                fv[0], fv[1], fv[2], fv[3], r.hitDbg[4], fv[5], r.hitDbg[6], r.hitDbg[7], r.hitDbg[8], r.hitDbg[9]);
            float of; std::memcpy(&of, &r.matDbg[3], 4);
            float ov, u, v; std::memcpy(&ov, &r.matDbg[4], 4); std::memcpy(&u, &r.matDbg[6], 4); std::memcpy(&v, &r.matDbg[7], 4);
            slog("reflections: probe hit material: used %08x, opacity texture %u (slot %u), opacity factor %.3f; opacity map here %.3f (width %u) at uv %.3f %.3f",
                r.matDbg[0], r.matDbg[1], r.matDbg[2], of, ov, r.matDbg[5], u, v);
            if (r.stackDbg[0] > 0 && r.stackDbg[0] <= 8) {   // (a road decal: its stack, topmost first)
                std::string ls;
                for (uint32_t k = 0; k < r.stackDbg[0]; k++) {
                    const uint32_t* w{&r.stackDbg[1 + k * 6]};
                    float op, t, al[3]; std::memcpy(&op, &w[1], 4); std::memcpy(&t, &w[2], 4); std::memcpy(al, &w[3], 12);
                    char b[96]; std::snprintf(b, sizeof b, " | order %u coverage %.2f albedo %.3f %.3f %.3f t %.3f", w[0], op, al[0], al[1], al[2], t); ls += b;
                }
                slog("reflections: probe decal stack: %u layers%s", r.stackDbg[0], ls.c_str());
            }
        }
        r.gpuSeg[0] = r.gpuSeg[1] = r.gpuSeg[2] = r.gpuSeg[3] = 0; r.gpuN = 0;
        uint32_t still{0}, old{0}, seenNow{0}, movedNow{0};
        for (auto& [id, t] : r.track) {
            if (r.frameNo - t.lastSeen < 8) seenNow++;
            if (r.frameNo - t.lastMoved < 8) movedNow++;
            if (r.frameNo - t.firstSeen > kStillFrames) old++;
            if (t.still(r.frameNo)) still++;
        }
        slog("reflections: %zu props in the static scene, %u waiting, %zu tracked (seen now %u, moved now %u, old %u, still %u), %zu candidates, %u view copies dropped; static build: stage %u, snapshot %u, full capture %s, dirty %d, %.0f s since the last",
            r.propsInScene.size(), r.pendingProps, r.track.size(), seenNow, movedNow, old, still, r.dynJobList.size(), r.copies,
            r.staticStage, r.snapState, r.fullPending ? "pending" : "no", r.staticDirty, std::chrono::duration<double>(std::chrono::steady_clock::now() - r.lastStatic).count());
        slog("reflections: dynamic BLAS %u refits, %u builds; %u selections (%u for missing objects, %u for a nearer one), %.1f selected objects not drawn per frame (%.1f drawn under another id, substituted; %.1f kept from the last frame); at selection %.0f draws/frame (%.0f flushed)",
            r.nRefit, r.nBuild, r.selN, r.selMissing, r.selNear, r.selCalls ? double(r.selAbsent) / r.selCalls : 0.0, r.selCalls ? double(r.selSubst) / r.selCalls : 0.0, r.selCalls ? double(r.selKept) / r.selCalls : 0.0, r.selCalls ? double(r.inFrameDraws) / r.selCalls : 0.0, r.selCalls ? double(r.flushed) / r.selCalls : 0.0);
        slog("reflections: light list 0x%llx (culling 0x%llx, %llu B), live count %u, culling dispatches %u (failed %u, other list %u)",
            (unsigned long long)r.lightAddr, (unsigned long long)r.cullLightAddr, (unsigned long long)r.cullLightBytes,
            r.lightCount.p ? static_cast<uint32_t*>(r.lightCount.p)[0] : 0, r.cullSeen, r.cullFail, r.cullMismatch);
        {   const uint32_t* lsel{static_cast<const uint32_t*>(r.slots[(k + kSlots - 1) % kSlots].lights.p)};   // (a finished frame)
            if (lsel) slog("reflections: local lights: %u selected, %u within %.0f m, %u live (%u selection passes); lit pixel / Z12RAYS local term %.3f over %u samples",
                lsel[0], lsel[1], kLightRange, lsel[2], r.lightPasses, r.locAA > 0 ? r.locAB / r.locAA : 0.0, r.locN); }
        if (r.locRatio.size() > 20) {
            auto q = [](std::vector<float> v, double f) { const size_t i{size_t(f * (v.size() - 1))}; std::nth_element(v.begin(), v.begin() + i, v.end()); return v[i]; };
            slog("reflections: local-light ratio quartiles %.3f %.3f %.3f (p10 %.3f p90 %.3f); Z12RAYS term quartiles %.4g %.4g %.4g",
                q(r.locRatio, 0.25), q(r.locRatio, 0.5), q(r.locRatio, 0.75), q(r.locRatio, 0.1), q(r.locRatio, 0.9), q(r.locLum, 0.25), q(r.locLum, 0.5), q(r.locLum, 0.75));
        }
        if (r.locRatio.size() > 200) {   // by the size of Z12RAYS's term: low half, 50-90 %, top 10 %
            std::vector<std::pair<float, float>> v;
            for (size_t i = 0; i < r.locRatio.size(); i++) v.push_back({ r.locLum[i], r.locRatio[i] });
            std::sort(v.begin(), v.end());
            auto med = [&](size_t a, size_t b) { std::vector<float> x; for (size_t i = a; i < b; i++) x.push_back(v[i].second); std::nth_element(x.begin(), x.begin() + x.size() / 2, x.end()); return x[x.size() / 2]; };
            const size_t n{v.size()};
            slog("reflections: local-light ratio median by Z12RAYS term: low half %.3f (<%.3g), 50-90%% %.3f, top 10%% %.3f (>%.3g); cookies bound %d",
                med(0, n / 2), v[n / 2].first, med(n / 2, n * 9 / 10), med(n * 9 / 10, n), v[n * 9 / 10].first,
                int(std::count_if(r.cookieViews.begin(), r.cookieViews.end(), [](VkImageView x) { return x != VK_NULL_HANDLE; })));
        }
        {
            auto med = [](std::vector<float> x) { if (x.empty()) return -1.0f; std::nth_element(x.begin(), x.begin() + x.size() / 2, x.end()); return x[x.size() / 2]; };
            std::string kinds;
            static const char* kn[16]{ "bindless", "classic", "terrain-map", "terrain", "dyn-bindless", "dyn-classic", "dyn-terrain-map", "dyn-terrain",
                "bindless+vc", "classic+vc", "?", "?", "dyn-bindless+vc", "dyn-classic+vc", "?", "?" };
            for (int k = 0; k < 16; k++) if (r.locKind[k].size() > 20) { char b[64]; snprintf(b, sizeof b, " %s %.3f (%zu)", kn[k], med(r.locKind[k]), r.locKind[k].size()); kinds += b; }
            slog("reflections: emission check median %.3f over %zu samples; local by kind:%s", med(r.emisRatio), r.emisRatio.size(), kinds.c_str());
            std::string sk;
            for (int k = 0; k < 16; k++) if (r.chkKind[k].size() > 20) { char b[64]; snprintf(b, sizeof b, " %s %.3f (%zu)", kn[k], med(r.chkKind[k]), r.chkKind[k].size()); sk += b; }
            slog("reflections: sun/sky check (lit pixel / Z12RAYS's model) by kind:%s", sk.c_str());
            for (auto& v : r.chkKind) v.clear();
            for (auto& v : r.locKind) v.clear();
            r.emisRatio.clear();
        }
        r.locRatio.clear(); r.locLum.clear();
        r.locAA = r.locAB = 0; r.locN = 0;
        r.cullSeen = r.cullFail = r.cullMismatch = 0; r.lightPasses = 0;
        if (!r.aoGamePipes.empty()) slog("reflections: GTAO binds %u: before the SSSR pass %u, after %u (same command buffer %u); main pass constants moved %u times, its set changed %u times (%u views in frame)",
            r.aoBinds, r.aoFirst, r.aoSecond, r.aoSameCb, r.passChanges, r.passSetChanges, r.passSetCams);
        r.passSetChanges = 0;
        r.aoBinds = r.aoFirst = r.aoSecond = r.aoSameCb = r.passChanges = 0;
        if ((g.debugFlags & (1u << 16)) && r.tmOn) slog("reflections: combine pass: enabled %.0f bloom %.3f tone map type %.0f local exposure %.0f: middle grey %.3f highlight scale %.3f shadow scale %.3f detail %.3f blurred blend %.3f thresholds %.3f / %.3f (strength %.3f / %.3f) | output mode %.0f paper %.0f peak %.0f nits | centre %.4g cd/m2, cones %.2f, exposure %.4g",
            r.tmDbg[0], r.tmDbg[1], r.tmDbg[2], r.tmDbg[3], r.tmDbg[4], r.tmDbg[5], r.tmDbg[6], r.tmDbg[7], r.tmDbg[8], r.tmDbg[9], r.tmDbg[10], r.tmDbg[14], r.tmDbg[15], r.tmDbg[11], r.tmDbg[12], r.tmDbg[13], r.tmDbg[16], r.tmDbg[17], r.tmDbg[18]);
        if (g.debugFlags & (1u << 16)) slog("reflections: sky light up %.4g %.4g %.4g (B/R %.2f), down %.4g %.4g %.4g, sun %.4g %.4g %.4g (B/R %.2f), sun height %.3f",
            r.skyDbg[0], r.skyDbg[1], r.skyDbg[2], r.skyDbg[2] / std::max(r.skyDbg[0], 1e-9f), r.skyDbg[4], r.skyDbg[5], r.skyDbg[6], r.skyDbg[8], r.skyDbg[9], r.skyDbg[10], r.skyDbg[10] / std::max(r.skyDbg[8], 1e-9f), r.skyDbg[3]);
        if (r.viewFrames) {
            if (r.viewNotFirst || r.viewNone) slog("reflections: view check: %u frames, the most-drawn camera was not the screen's in %u (another matched), none matched in %u (the last good eye used); worst match %.4f NDC",
                r.viewFrames, r.viewNotFirst, r.viewNone, r.viewWorstErr);
            r.viewFrames = r.viewNotFirst = r.viewNone = 0; r.viewWorstErr = 0;
        }
        if ((g.debugFlags & (1u << 16)) && r.expOn) slog("reflections: global exposure: metered scene %.3g cd/m2 (log2 %.2f), night %.2f, bias %+.2f EV, highlight protection %.2f EV (97th percentile %+.2f EV over the mean), target EV %.2f, exposure %.4g",
            std::exp2(r.expDbg[0]), r.expDbg[0], r.expDbg[1], r.expDbg[2], r.expDbg[3], r.expDbg[5], r.expDbg[4], r.expDbg[7]);
        if ((g.debugFlags & (1u << 16)) && r.meterOn) { const float* e{r.expSet}; uint32_t u[5]; std::memcpy(u, e + 8, 20);
            slog("reflections: exposure settings: dt %.4f speed up short %.3f long %.3f, down short %.3f long %.3f | short range %.2f EV (bright %.2f, ref EV %.2f..%.2f) | compensation %.2f EV, target luminance %.4f, EV %.2f..%.2f | %ux%u tiles %ux%u flags %u | histogram %.0f..%.0f%% | dark pixels log2 %.1f..%.1f, log pre-exposure %.3f | highlight protect %.0f%% max lum %.2f strength %.2f max %.2f EV",
                e[0], e[1], e[2], e[15], e[19], e[3], e[20], e[21], e[22], e[4], e[5], e[6], e[7], u[0], u[1], u[2], u[3], u[4], e[13] * 100, e[14] * 100, e[16], e[17], e[18], e[23] * 100, e[24], e[25], e[26]); }
        if ((g.debugFlags & (1u << 16)) && r.tmOn && g.tmProbe) slog("reflections: tone map probe %u,%u of %.0fx%.0f: in %.4g %.4g %.4g -> out %.4g %.4g %.4g",
            g.tmProbe & 0xFFFF, g.tmProbe >> 16, r.tmDbg[23], r.tmDbg[27], r.tmDbg[20], r.tmDbg[21], r.tmDbg[22], r.tmDbg[24], r.tmDbg[25], r.tmDbg[26]);
        if (r.sunRecFrames) {
            auto line = [&](const char* what, const R::SunRec& w) {
                if (w.edge < 0) return std::string(what) + " none";
                char b[384]; int k{std::snprintf(b, sizeof b, "%s longest %.1f m (triangle %u at %.1f m, pixel %u,%u, record %08x %08x %08x %08x)", what, w.edge, w.prim, w.t, w.pix & 0xFFFF, w.pix >> 16, w.rec[0], w.rec[1], w.rec[2], w.rec[3])};
                if (w.edge > 6.0f && k > 0 && k < int(sizeof b))   // (a car has no single triangle this long: where its corners are)
                    std::snprintf(b + k, sizeof b - k, " corners (%.2f %.2f %.2f) (%.2f %.2f %.2f) (%.2f %.2f ..)", w.corners[0], w.corners[1], w.corners[2], w.corners[3], w.corners[4], w.corners[5], w.corners[6], w.corners[7]);
                return std::string(b);
            };
            const double cb{double(std::max<uint64_t>(r.sunRecCls[0] + r.sunRecCls[1] + r.sunRecCls[2] + r.sunRecCls[3], 1))};
            slog("reflections: sun blockers over %u frames: %.1f%% of traced pixels blocked (blocker within 1 m %.0f%%, 1-10 m %.0f%%, 10-100 m %.0f%%, farther %.0f%%), %.2f closest-hit traversals a ray; %llu px behind impossible vehicle triangles, %llu px behind sky-sized ones; %s; %s",
                r.sunRecFrames, r.sunRecTraced ? 100.0 * double(r.sunRecBlocked) / double(r.sunRecTraced) : 0.0,
                100.0 * r.sunRecCls[0] / cb, 100.0 * r.sunRecCls[1] / cb, 100.0 * r.sunRecCls[2] / cb, 100.0 * r.sunRecCls[3] / cb,
                r.sunRecTraced ? double(r.sunRecSteps) / double(r.sunRecTraced) : 0.0,
                (unsigned long long)r.sunRecBigDyn, (unsigned long long)r.sunRecSky,
                line("vehicles", r.sunRecDyn).c_str(), line("world", r.sunRecSta).c_str());
            r.sunRecDyn = {}; r.sunRecSta = {}; r.sunRecBlocked = r.sunRecTraced = r.sunRecBigDyn = r.sunRecSky = r.sunRecSteps = 0; r.sunRecFrames = 0;
            for (auto& c : r.sunRecCls) c = 0;
        }
        if (!r.fogGamePipes.empty()) { slog("reflections: fog %s, fog pass binds %u", r.fogOn ? "ray traced" : "the game's", r.fogBinds); r.fogBinds = 0; }
        if (c.gfxIndexed.load()) {
            static uint64_t lastBinds{0}, lastSkips{0};
            const uint64_t b{c.gfxBinds.load()}, sk{c.gfxSkips.load()};
            slog("reflections: forward shadows %s: %u replacement pipelines (%u failed, %.0f ms to create, %u shaders listed); binds: %llu replaced, %llu kept;"
                " this frame's scene / last frame's / none: materials %u/%u/%u, water %u/%u/%u, particles %u/%u/%u",
                r.fwdOn ? (g.rtTranslucent == 2 ? "ray traced (debug)" : "ray traced") : "the game's", c.gfxCreated.load(), c.gfxFailed.load(), double(c.gfxCreateUs.load()) / 1000.0,
                c.gfxIndexed.load(), static_cast<unsigned long long>(b - lastBinds), static_cast<unsigned long long>(sk - lastSkips),
                r.fwdAfter[0], r.fwdBefore[0], r.fwdNone[0], r.fwdAfter[1], r.fwdBefore[1], r.fwdNone[1], r.fwdAfter[2], r.fwdBefore[2], r.fwdNone[2]);
            lastBinds = b; lastSkips = sk;
            const uint64_t sd{c.depthSkippedDraws.load()}, sp{c.depthSkippedPasses.load()};
            {   // (the maps' sizes, once)
                static VkImage seen[2]{};
                for (int i = 0; i < 2; i++) if (r.shadowImg[i] && r.shadowImg[i] != seen[i]) {
                    seen[i] = r.shadowImg[i];
                    std::lock_guard lk{c.mu};
                    if (auto ii{c.images.find(r.shadowImg[i])}; ii != c.images.end())
                        slog("reflections: sun shadow map %d: %ux%u x%u layers, format %d", i, ii->second.extent.width, ii->second.extent.height, ii->second.layers, int(ii->second.format));
                }
            }
            slog("reflections: sun shadow maps %s (atlas %s, vehicle map %s, spot atlas %s): %llu passes, %llu draws skipped; %llu readers without a replacement bound; frames since: unreplaced reader %u, kept %u, no pass constants %u; %u switches",
                r.shadowSkipOn ? "skipped" : "drawn", r.shadowImg[0] ? "known" : "unknown", r.shadowImg[1] ? "known" : "unknown",
                !r.spotAtlasImg ? "unseen" : (r.spotAtlasImg == r.shadowImg[0] || r.spotAtlasImg == r.shadowImg[1]) ? "THE SAME IMAGE" : "separate",
                static_cast<unsigned long long>(sp - r.lastSkippedPasses), static_cast<unsigned long long>(sd - r.lastSkippedDraws), static_cast<unsigned long long>(c.gfxOrphanBinds.load()),
                r.frameNo - r.orphanFrame, r.frameNo - r.keptFrame, r.frameNo - r.passMissFrame, r.skipSwitches);
            r.lastSkippedDraws = sd; r.lastSkippedPasses = sp;
            for (int k = 0; k < 4; k++) r.fwdAfter[k] = r.fwdBefore[k] = r.fwdNone[k] = 0;
        }
        if (!r.sunGamePipes.empty()) slog("reflections: sun shadows %s, mask binds %u: the frame's first ray-traced pass %u, after the scene build %u",
            r.sunOn ? "ray traced" : "the game's", r.sunBinds, r.sunFirst, r.sunAfterBuild);
        if (!r.shadeGamePipes.empty()) slog("reflections: bounce light %s, cluster_shade binds %u (Z12RAYS's), dispatches seen after the scene build %u, before %u",
            r.giOn ? "on" : "off", r.shadeBinds, r.shadeAfterBuild, r.shadeBeforeBuild);
        r.shadeAfterBuild = r.shadeBeforeBuild = r.shadeSameCbAsAo = 0; r.shadeBinds = 0; r.sunBinds = r.sunFirst = r.sunAfterBuild = 0;
        {
            uint32_t cl{0}, cn{0}, cm{0};
            for (const Job& j : r.staticJobList) if (j.mode == 1) { cl++; if (j.nrmFormat) cn++; if (j.matRef == 0xFFFFFFFFu) cm++; }
            std::string unk;
            for (auto& [f, n] : g.nrmFormats) { char b[32]; snprintf(b, sizeof b, " %d:%u", int(f), n); unk += b; }
            slog("reflections: terrain jobs %u, with a hole map %u", g.terrainJobs, g.terrainHoleJobs);
            slog("reflections: classic jobs %u, with vertex normals %u, without a material %u (%u took it from a later copy)%s%s", cl, cn, cm, g.materialFixes,
                unk.empty() ? "" : "; unreadable normal formats", unk.c_str());
            std::vector<std::pair<uint32_t, uint64_t>> nm;
            for (auto& [fs, n] : g.noMatFs) nm.push_back({ n, fs });
            g.noMatFs.clear();
            std::sort(nm.rbegin(), nm.rend());
            std::string o;
            for (size_t i = 0; i < nm.size() && i < 6; i++) { char b[48]; snprintf(b, sizeof b, " %016llx:%u", (unsigned long long)nm[i].second, nm[i].first); o += b; }
            if (!o.empty()) slog("reflections: classic draws without a material, by fragment shader:%s", o.c_str());
        }
        if (r.cbvRebuilds) slog("reflections: material table rebuilt %u times (a material buffer went away)", r.cbvRebuilds);
        r.inFrameDraws = r.flushed = 0; r.selCalls = 0; r.selAbsent = 0; r.selSubst = 0; r.selKept = 0; r.cbvRebuilds = 0;
        r.nRefit = r.nBuild = r.selN = r.selMissing = r.selNear = 0;
    }
}

}   // namespace z12rays::rtmod
