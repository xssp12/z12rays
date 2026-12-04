// Z12RAYS RT module (libz12rays-rt.so), loaded live by the layer's rt core (src/rtcore.hpp).
// This file: the entry points (z12rays_rt_abi, z12rays_rt_frame, z12rays_rt_shutdown) and the config read once a second.
#include "rt_internal.hpp"
#include "platform.hpp"
#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <unordered_map>

using namespace z12rays::rt;

namespace z12rays::rtmod {

M g;

// the config file's key=value lines, read once per poll (refreshConfig) instead of once per key: spaces around keys and
// values are allowed (as the layer's parser allows), values are numbers (0x.. hexadecimal) or true / false / on / off
static std::unordered_map<std::string, std::string> s_config;
static bool s_configRead{false};
// for the in-game settings menu (mod/lua/ge/extensions/z12raysmenu.lua): every key the module reads with its default (recorded
// as configValue reads it), the values z12rays.conf sets, and the menu's own file in the game's user folder (z12rays_settings.txt:
// rt_* keys only, over z12rays.conf's)
static std::map<std::string, uint32_t> s_defaults;
static std::map<std::string, std::string> s_conf, s_menu;

static std::string trimmed(const std::string& s) {
    const auto a{s.find_first_not_of(" \t\r")};
    if (a == std::string::npos) return {};
    return s.substr(a, s.find_last_not_of(" \t\r") - a + 1);
}

static void refreshConfig(Host* h) {
    s_config.clear();
    std::ifstream f(z12rays::plat::path(h->configPath));
    std::string line;
    while (std::getline(f, line)) {
        line = trimmed(line);
        const auto eq{line.find('=')};
        if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
        s_config[trimmed(line.substr(0, eq))] = trimmed(line.substr(eq + 1));
    }
    s_conf.clear();
    s_conf.insert(s_config.begin(), s_config.end());
    const auto ud{s_config.find("game_user_dir")};
    std::string user{ud == s_config.end() || ud->second.empty() ? z12rays::plat::defaultGameUserDir() : ud->second};
    if (!user.empty() && user.back() != '/' && user.back() != '\\') user += '/';
    if (!user.empty()) {   // the menu's file: whole only when it ends with its "# end" line (the game writes it in place: a read
        std::ifstream m(z12rays::plat::path(user + "z12rays_settings.txt"));   // half way through keeps the last whole one)
        if (!m) { if (!z12rays::plat::exists(user + "z12rays_settings.txt")) s_menu.clear(); }   // (deleted: z12rays.conf alone; else the game has it open: the last whole one)
        else {
            std::map<std::string, std::string> menu;
            bool whole{false};
            while (std::getline(m, line)) {
                line = trimmed(line);
                whole = line == "# end";
                const auto eq{line.find('=')};
                if (line.empty() || line[0] == '#' || eq == std::string::npos) continue;
                const std::string k{trimmed(line.substr(0, eq))};
                if (k.rfind("rt_", 0) != 0) continue;   // (the menu sets the module's switches only: not app=, capture=, the folders)
                menu[k] = trimmed(line.substr(eq + 1));
            }
            if (whole) s_menu = std::move(menu);
        }
        for (const auto& [k, v] : s_menu) s_config[k] = v;
    }
    s_configRead = true;
}

void jsonStr(std::string& o, const std::string& s) {
    o += '"';
    for (const char ch : s) {
        if (ch == '"' || ch == '\\') { o += '\\'; o += ch; }
        else if (uint8_t(ch) >= 0x20) o += ch;
    }
    o += '"';
}
// the settings as the menu shows them: {"defaults": {key: number}, "conf": {key: "text"}, "menu": {key: "text"}}
std::string configJson() {
    std::string o{"{\"defaults\":{"};
    bool first{true};
    for (const auto& [k, v] : s_defaults) {
        if (!first) o += ',';
        first = false;
        jsonStr(o, k);
        o += ':' + std::to_string(k == "rt_exp_night_lo" ? int64_t(int32_t(v)) : int64_t(v));   // (the one signed key)
    }
    for (const auto* part : { &s_conf, &s_menu }) {
        o += part == &s_conf ? "},\"conf\":{" : "},\"menu\":{";
        first = true;
        for (const auto& [k, v] : *part) {
            if (k.rfind("rt_", 0) != 0) continue;
            if (!first) o += ',';
            first = false;
            jsonStr(o, k); o += ':'; jsonStr(o, v);
        }
    }
    return o + "}}";
}

std::string configString(Host* h, const char* key, const std::string& def) {
    if (!s_configRead) refreshConfig(h);
    const auto it{s_config.find(key)};
    return it == s_config.end() || it->second.empty() ? def : it->second;
}

static uint32_t configValue(Host* h, const char* key, uint32_t def = 0) {
    if (!s_configRead) refreshConfig(h);
    s_defaults.try_emplace(key, def);
    const auto it{s_config.find(key)};
    if (it == s_config.end() || it->second.empty()) return def;
    const std::string& v{it->second};
    if (v == "true" || v == "on") return 1;
    if (v == "false" || v == "off") return 0;
    if (v[0] == '-') return 0u - uint32_t(z12rays::plat::parseUnsigned(std::string_view(v).substr(1)));   // (signed keys read it back with int32_t())
    return uint32_t(z12rays::plat::parseUnsigned(v, v.rfind("0x", 0) == 0 ? 16 : 10));
}

}   // namespace z12rays::rtmod

using namespace z12rays::rtmod;

extern "C" Z12RAYS_EXPORT uint32_t z12rays_rt_abi() { return kAbi; }

extern "C" Z12RAYS_EXPORT void z12rays_rt_frame(Host* h) {
    if (!g.init) {
        g.init = true;
        // the game session's start, kept across module reloads in the process environment (which outlives the library): the in-game
        // files written since count. The module's own start lost the switch's "off" at a reload (its file predated the new library)
        if (const char* e{std::getenv("Z12RAYS_RT_SESSION_NS")}; e && *e) {   // (std::from_chars: strtoll compiled against glibc 2.38+
            decltype(g.startNs) v{0};                                       // headers is __isoc23_strtoll, which older systems lack)
            if (std::from_chars(e, e + std::strlen(e), v).ec == std::errc{}) g.startNs = v;
        }
        else {
            g.startNs = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            const std::string v{std::to_string(g.startNs)};
#ifdef _WIN32
            _putenv(("Z12RAYS_RT_SESSION_NS=" + v).c_str());
#else
            setenv("Z12RAYS_RT_SESSION_NS", v.c_str(), 1);
#endif
        }
        if (!initGpu(h)) { h->log("GPU setup failed"); return; }
        h->log("ready (rt_reflect=0 in the config, or Ctrl+Alt+R in game, switches the ray tracing off; Ctrl+Alt+J opens its menu)");
    }
    if (!g.pipe) return;
    Core& c{*h->core};
    const auto now{std::chrono::steady_clock::now()};
    if (now - g.lastRead >= std::chrono::seconds(1)) {
        g.lastRead = now;
        refreshConfig(h);
        const bool fpsWant{configValue(h, "rt_fps") != 0};
        if (fpsWant && !g.fpsOn) { g.fpsFrames = 0; g.fpsStart = now; g.fpsLast = {}; g.fpsMs.clear(); }
        g.fpsOn = fpsWant;
        g.statusLog = configValue(h, "rt_status_log", 0) != 0;   // the module's status lines every 5 s (for debugging)
        g.reflect = configValue(h, "rt_reflect", 1) != 0;   // the master switch: 0 = the game's own passes everywhere
        g.reflectMode = configValue(h, "rt_reflect_mode");
        g.debugJobs = configValue(h, "rt_debug_jobs") != 0;
        g.dumpLights = configValue(h, "rt_dump_lights") != 0;
        g.localLights = configValue(h, "rt_local_lights", 1) != 0;
        g.debugFlags = configValue(h, "rt_debug_flags");
        g.rtAo = configValue(h, "rt_ao", 1) != 0;
        g.rtSssr = configValue(h, "rt_sssr", 1) != 0;
        g.rtTiming = configValue(h, "rt_timing", 1) != 0;
        g.rtSkip = configValue(h, "rt_skip");
        g.captureFilter = configValue(h, "rt_capture_filter", 1) != 0;
        g.aoRadius = float(configValue(h, "rt_ao_radius_cm", 50)) / 100.0f;   // the game's GTAO scale: within 2 m a cabin is enclosed everywhere and its
                                                                               // trim went black (the AO term also occludes the specular); long-range occlusion is rt_sky_vis
        g.aoRays = configValue(h, "rt_ao_rays", 2);   // (2: the game's denoiser smooths them; 4 cost a forest 1-2 ms for no visible change)
        g.aoAlpha = configValue(h, "rt_ao_alpha", 1);   // AO rays look through clear alpha-tested texels (foliage) and glass: 1 closest-hit steps with a material read at each hit (default, fastest measured), 2 one traversal testing each triangle met (A/B: slower), 0 opaque
        g.staticDedupe = configValue(h, "rt_static_dedupe", 1) != 0;
        g.perPixel = std::min<uint32_t>(configValue(h, "rt_reflect_per_pixel", 2), 2u);   // reflections: 2 a ray for every pixel (glossy too: 4x the samples, the short history in Z12RAYS's temporal resolve), 1 near-mirrors only, 0 the game's quad copies
        g.mirrorAlpha = float(configValue(h, "rt_mirror_alpha_x10000", 10)) / 10000.0f;   // GGX alpha (perceptual roughness ~0.03: glass, clear coat, mirrors; rain-wet asphalt keeps its soft, denoised lobe)
        g.sharpTemporal = configValue(h, "rt_sharp_temporal", 1) != 0;
        g.rtGi = configValue(h, "rt_gi", 1) != 0;
        g.giStrength = float(configValue(h, "rt_gi_strength_pct", 100)) / 100.0f;
        g.giRange = float(configValue(h, "rt_gi_range_m", 40));
        g.giRays = std::clamp<uint32_t>(configValue(h, "rt_gi_rays", 1), 1u, 4u);   // (1 a frame: 16-64 frames accumulate; 2 doubled its cost for 20 % less flicker)
        g.giLit = configValue(h, "rt_gi_lit", 1) != 0;   // bounce hits on screen take the game's own last-frame pixel
        g.sunShadow = configValue(h, "rt_sun", 1);   // ray-traced sun shadows (0: the game's cascades; 2: debug view)
        g.sunCone = float(configValue(h, "rt_sun_cone_x100000", 465)) / 100000.0f;
        g.localShadows = configValue(h, "rt_local_shadows", 2);   // ray-traced local-light shadows (2, default: every light; 1: only lights without a shadow map)
        g.skyVis = configValue(h, "rt_sky_vis", 4);   // long-range sky visibility (bounce rays) in the AO term: 2 a 2 x 2 bilinear of the quarter-resolution texels (default: -0.13 ms in a tunnel, noise and image unchanged within repeat variation), 1 the earlier 4 x 4 Gaussian, 0 off
        g.emisGi = configValue(h, "rt_emissive_gi", 1) != 0;   // glowing surfaces without an engine light near them light the scene
        g.rtCube = configValue(h, "rt_cube", 0);   // reflection capture: 0 the game's raster faces (default: mirrors read this cubemap, and the traced faces are
                                                   // blocky at rt_cube_div 4 and grainy at 1); 1 ray traced; 2 check against them, no fill; 3 debug: half of each face
        g.cubeDiv = std::clamp<uint32_t>(configValue(h, "rt_cube_div", 4), 1u, 16u);   // one ray per N x N texels of a face
        g.rtCache = configValue(h, "rt_cache", 1);   // world light cache: hits read the bounce light and sky visibility gathered at visible surfaces
        g.rtFog = configValue(h, "rt_fog", 1);   // fog lit with ray-traced sun visibility + local lights (0 the game's fog; 2, 3 debug; 4 no local lights)
        g.rtTranslucent = configValue(h, "rt_translucent", 1);   // ray-traced sun shadows on forward-lit surfaces: glass, water, particles (0 the game's shadow maps; debug: 2 traced surfaces at half contrast, 3 traced surfaces without the sun)
        g.fwdRays = std::clamp<uint32_t>(configValue(h, "rt_translucent_rays", 1), 1u, 4u);   // their sun rays per pixel (TAA averages the frames)
        g.fwdKinds = configValue(h, "rt_translucent_kinds", 7);   // (debug: bit 0 materials, 1 water, 2 particles)
        g.fwdLocal = std::min<uint32_t>(configValue(h, "rt_translucent_local", 2), 8u);   // local-light shadow rays per forward pixel at most (0: unshadowed, as the game)
        g.own = configValue(h, "rt_own", 1);   // own lighting: the sky light through the bounce rays' open directions, long-range sky occlusion on glossy surfaces too (needs rt_gi)
        g.adoptMask = configValue(h, "rt_adopt_mask", 0x3FFF);   // passes (bits, reflect.inc adoptNewPipes) whose rebuilt game pipelines are adopted (all)
        g.meter = configValue(h, "rt_meter", 1);   // auto-exposure metered around the view centre, as an eye adapts to what it looks at (0: the game's near-flat mask)
        g.meterSigma = float(std::clamp<uint32_t>(configValue(h, "rt_meter_sigma_pct", 20), 2u, 200u)) / 100.0f;   // its Gaussian sigma in image heights
        g.meterFloor = float(std::min<uint32_t>(configValue(h, "rt_meter_floor_pct", 3), 100u)) / 100.0f;   // weight every pixel keeps (a bright periphery still counts)
        g.tonemap = configValue(h, "rt_tonemap", 2);   // the combine pass: 1 the game's local exposure settings, 2 Z12RAYS's local adaptation (0: the game's pass untouched)
        g.tmShadow = float(std::clamp<uint32_t>(configValue(h, "rt_tm_shadow_pct", 90), 10u, 200u)) / 100.0f;   // base contrast below middle grey (the game: 0.9)
        g.tmHigh = float(std::clamp<uint32_t>(configValue(h, "rt_tm_high_pct", 80), 10u, 200u)) / 100.0f;   // base contrast above middle grey (the game: 0.9; 0.5 kept a sunlit street readable from a dark cabin but washed the driver view out)
        g.tmDetail = float(std::clamp<uint32_t>(configValue(h, "rt_tm_detail_pct", 100), 10u, 300u)) / 100.0f;   // detail strength
        g.tmBlur = float(std::min<uint32_t>(configValue(h, "rt_tm_blur_pct", 60), 100u)) / 100.0f;   // bilateral base blended toward the plain blur
        g.tmHue = float(std::min<uint32_t>(configValue(h, "rt_tm_hue_pct", 60), 100u)) / 100.0f;   // saturated lights past the display's peak keep their colour instead of bleaching white (60%: the lamp's shape stays readable; 100% flattens it to one red)
        g.tmRed = float(std::min<uint32_t>(configValue(h, "rt_tm_red_pct", 0), 100u)) / 100.0f;   // red signal lights (tail, brake, traffic) pulled to a signal red: P3 red on HDR10, else Rec.709 red (off: the user prefers the game's own lamp colour, this read as too red)
        g.tmProbe = configValue(h, "rt_tm_probe", 0);   // debug bit 16: this pixel (x + 65536 y) logged before and after the tone curve
        g.expNight = std::min<uint32_t>(configValue(h, "rt_exp_night_cev", 250), 600u);   // night exposure bias, centi-EV (0: the game's global exposure untouched): a display in a lit room needs night opened up
        g.expNightLo = float(int32_t(configValue(h, "rt_exp_night_lo", uint32_t(-4)))) ;   // scene log2 luminance (cd/m^2) of the metered average where the bias is full
        g.expNightHi = float(int32_t(configValue(h, "rt_exp_night_hi", 3u)));             // where it starts (day and dusk above: unchanged)
        g.expProtect = std::min<uint32_t>(configValue(h, "rt_exp_protect_pct", 100), 100u);   // how much of the game's highlight protection fades at full night (lamps bloom instead of dimming the street)
        g.foliageSss = configValue(h, "rt_foliage_sss", 0);   // ray hits on leaves pass the sun through (the game's thin-surface translucency; off: +0.5 ms in a forest for no visible change)
        g.sunDim = float(configValue(h, "rt_sun_dim_milli", 20)) / 1000.0f;   // exposed sun luminance below which no sun rays (moonlight ~0.002; day ~100)
        g.sunTerrain = float(configValue(h, "rt_sun_terrain_m", 100));          // terrain past this along a sun ray casts no ray-traced shadow (0: any distance)
        g.localRays = std::clamp<uint32_t>(configValue(h, "rt_local_rays", 2), 1u, 16u);   // (1 saves ~1 ms at night, with grainier lamp shadows)
        g.reflSmooth = configValue(h, "rt_refl_cache_smooth", 1);   // reflection hits: the world light cache between cells (0: the nearest cell)
        g.giMissSky = configValue(h, "rt_gi_miss_sky", 0);   // bounce hits the light cache misses trace a sky ray (off: one ray a miss was very noisy and dark: a blotchy bridge underside)
        g.giYoung = configValue(h, "rt_gi_young", 1);   // young bounce-light spots (load, teleport, camera cut): 4x / 2x rays and a wider filter
        g.giCutKeep = configValue(h, "rt_gi_cut_keep", 1);   // the bounce light keeps (validated) history across the engine's camera cut
        g.giSeedAge = float(std::clamp<uint32_t>(configValue(h, "rt_gi_seed_age", 2), 1u, 32u));   // frames a light-cache seed counts as
        g.giDynFast = configValue(h, "rt_gi_dyn_fast", 1);   // bounce light near a moving car: a 4-frame window (no smear behind it)
        g.lampGrate = configValue(h, "rt_lamp_grate", 1);   // alpha-tested meshes within 1 m of a lamp do not shadow it (cable trays under tunnel lamps)
        g.giDynSky = configValue(h, "rt_gi_dyn_sky", 1);   // ray hits on cars trace their own sky rays (0: open sky; a blue glow around cars in tunnels)
        g.skyFresh = configValue(h, "rt_sky_fresh", 1);   // a point with no history and no cache cell of its size: a coarser cell, else traced rays (0: open sky; a pale blue glow under a moving car)
        g.specAa = configValue(h, "rt_spec_aa", 0);   // (off: measured worse, the denoiser keeps the G-buffer roughness) reflection rays widen their lobe by the normal's pixel-to-pixel change (sparkle on glossy normal-mapped trim)
        g.locMinD = float(configValue(h, "rt_local_min_cm", 10)) / 100.0f;   // ray hits nearer a local light are lit as at this distance (the afterfire light in a tailpipe: blobs in the chrome tips)
        g.foliageOpen = float(std::min<uint32_t>(configValue(h, "rt_foliage_open_pct", 100), 100u)) / 100.0f;   // share of the long-range sky occlusion leaves get back (a canopy scatters light inside)   // ray hits on leaves pass the sun through (the game's thin-surface translucency)
        g.mesopic = configValue(h, "rt_tm_mesopic", 1);   // night vision: rods take over from the cones below ~3 cd/m^2 (colours fade, bluish grey)
        g.mirrorQ = configValue(h, "rt_mirror_quality", 5);   // car mirrors and glass: 1 ray cone from the mirror's curvature, 2 four local-light shadow picks (no visible gain while driving: off), 4 light cache blended between cells, 8 A/B stripes
        g.aoScreen = configValue(h, "rt_ao_screen", 0);   // AO rays march the depth buffer first, the BVH only where the march leaves the screen or passes behind a foreground object (1; 2: also counts the fallbacks; 3: per 8 x 8 tile from its last fallback, 4: that with the counts). Off by default: measured slower on an RTX 3090 Ti (tunnel 1.86 -> 2.15 ms, forest 3.4 -> 3.75 ms: 40-64 % of warps still trace a BVH ray, so they pay both)
        g.aoMode = configValue(h, "rt_ao_mode", 0);   // short-range AO: 0 ray traced, 1 the game's screen-space horizon search (long-range sky visibility and bounce light stay ray traced)
        g.giSunCache = configValue(h, "rt_gi_sun_cache", 1);   // bounce hits take the sun's visibility from the world light cache (a shadow ray only to refresh it); 0: a shadow ray per hit
        g.giRate = configValue(h, "rt_gi_rate", 60);   // new bounce light samples per texel per second: above this frame rate only a share of the texels trace rays each frame (the rest carry their reprojected history), so the GI's ray cost stops growing with fps (0: every texel every frame)
        g.giVel = configValue(h, "rt_gi_velocity", 1);   // bounce light and sky visibility history follow the game's velocity buffer (moving objects) instead of the same-texel guess (verified: same size as the depth, matches the camera's reprojection on static surfaces to 0.01 px)
        g.mirrors = configValue(h, "rt_mirrors", 1);
        g.glass = configValue(h, "rt_glass", 1);   // smooth forward glass (car and building windows) reflects the ray-traced scene, not the game's cubemap   // car mirrors (materials with a focused cubemap) ray traced in their own shader (forward replacement pipelines)
        g.glassShare = configValue(h, "rt_glass_share", 0) != 0;   // glass: 1 one reflection ray per 2 x 2 pixels, the block's pixel in turn (TAA averages them: 0.2-1.6 ms less, but blocky reflections while driving); 0 every pixel
        g.glassLit = configValue(h, "rt_glass_lit", 0) != 0;   // glass: a reflection ray's hit is the game's own pixel wherever the main view showed it (any surface, not only rough ones)
        g.glassAb = configValue(h, "rt_glass_ab", 0) != 0;   // (A/B: odd 64-px columns of glass trace every pixel, without rt_glass_lit)
        g.aniso = std::clamp<uint32_t>(configValue(h, "rt_aniso", 3), 1u, 16u);   // ray hits' texture footprint: its long axis at most this many times its short one (1: isotropic, blurred at a slant; more: sharper road markings in the mirrors, more grain)
        g.glassCheap = configValue(h, "rt_glass_cheap", 1) & 63u;   // glass reflection hits, cheaper: 1 by day lamps light them only where they see neither sun nor sky (tunnels), 2 the first hit only (no looking through glass and road decal layers), 4 no fog over the reflection, 8 rays end at 100 m, 16 (measurement) hits flat grey, 32 the sun's visibility at static hits from the light cache
        g.shadowSkip = configValue(h, "rt_shadow_skip", 1);   // the game's sun shadow maps are not drawn while every reader is ray traced and no traffic is about (2: even with traffic; 3: measurement only, the spot-light atlas too)
        g.cubeDump = configValue(h, "rt_cube_dump", 0);   // (debug: a change dumps the cube's top mip to ~/.cache/z12rays-rt/cube-*.raw)
        g.staticRadius = float(std::clamp<uint32_t>(configValue(h, "rt_static_radius", 1500), 1000u, 20000u));
        g.staticCull = configValue(h, "rt_static_cull", 1) != 0;
        g.staticChunks = std::clamp<uint32_t>(configValue(h, "rt_static_chunks", 8), 1u, 8u);
        g.staticSort = configValue(h, "rt_static_sort", 1) != 0;
        g.staticCarry = configValue(h, "rt_static_carry", 1) != 0;   // road surfaces of the last static scene the game no longer draws (behind the camera) carried into the next (0: off, A/B)
        g.roadLayer = configValue(h, "rt_road_layer", 1) != 0;   // road surfaces drawn between static plans join the scene in a layer of their own (0: off, A/B)
        g.staticOpaque = std::min<uint32_t>(configValue(h, "rt_static_opaque", 1), 2u);
        g.reflSunCache = configValue(h, "rt_refl_sun_cache", 0);   // reflection hits: the light cache's per-cell sun visibility instead of a shadow ray each
        g.staticProps = configValue(h, "rt_static_props", 1) != 0;
        g.giHalf = configValue(h, "rt_gi_half", 0) != 0;   // bounce light at half resolution (default quarter)   // the sun's angular radius (real: 0.00465 rad)
        const uint32_t period{configValue(h, "rt_static_period")};
        g.staticPeriod = period ? float(period) : 3.0f;
        const uint32_t trig{configValue(h, "rt_capture")};
        if (!g.reflect && g.lastTrigger != UINT32_MAX && trig != g.lastTrigger && trig > 0 && c.captureState.load() == 0) {
            h->log("capturing the next frame");
            c.captureState.store(1);
        }
        g.lastTrigger = trig;
    }
    reflectFrame(h, g.reflect, g.reflectMode, g.staticPeriod);
    if (!g.reflect && c.captureState.load() == 3) {
        process(h);
        c.captureState.store(0);
    }
    {   // frame-time spikes (always): presents more than 50 ms apart, logged every 5 s with the worst and what Z12RAYS did then
        static auto last{now};
        static uint32_t n50{0}, n100{0}; static double worst{0}; static auto lastLog{now};
        const double ms{std::chrono::duration<double, std::milli>(now - last).count()};
        last = now;
        {   static double sum{0}; static uint32_t n{0}; static auto t0{now};   // (the menu's frame time: presents over each second)
            sum += ms; n++;
            if (std::chrono::duration<double>(now - t0).count() >= 1.0) { g.liveFrameMs = float(sum / n); sum = 0; n = 0; t0 = now; }
        }
        if (ms > 50) { n50++; if (ms > 100) n100++; if (ms > worst) worst = ms; }
        if (std::chrono::duration<double>(now - lastLog).count() >= 5.0) {
            if (n50 && g.statusLog) h->log("frame spikes: %u over 50 ms (%u over 100 ms), worst %.0f ms", n50, n100, worst);
            n50 = n100 = 0; worst = 0; lastLog = now;
        }
    }
    if (g.fpsOn) {   // rt_fps=1: presents per second, logged every 5 s
        g.fpsFrames++;
        if (g.fpsLast.time_since_epoch().count()) g.fpsMs.push_back(std::chrono::duration<float, std::milli>(now - g.fpsLast).count());
        g.fpsLast = now;
        const double sec{std::chrono::duration<double>(now - g.fpsStart).count()};
        if (sec >= 5.0) {   // + frame-time median / 95th / 99th percentile / worst (ms): spikes and pacing, not just the average
            std::vector<float>& v{g.fpsMs};
            auto pct = [&](double q) { if (v.empty()) return 0.0f; const size_t i{std::min(v.size() - 1, size_t(q * double(v.size())))}; std::nth_element(v.begin(), v.begin() + i, v.end()); return v[i]; };
            const float p50{pct(0.5)}, p95{pct(0.95)}, p99{pct(0.99)}, mx{v.empty() ? 0.0f : *std::max_element(v.begin(), v.end())};
            h->log("fps %.1f frame ms p50 %.1f p95 %.1f p99 %.1f max %.1f", double(g.fpsFrames) / sec, p50, p95, p99, mx);
            g.fpsFrames = 0; g.fpsStart = now; v.clear();
        }
    }
}

// each queue submit of the game (its thread), the batch's draws already taken: the one with this frame's GTAO pass refreshes the
// frame's cameras from every draw recorded by then (refreshCams). The game records its passes on several threads: the screen's
// G-buffer can be recorded after its GTAO pass, and the cameras chosen there lacked it
extern "C" Z12RAYS_EXPORT void z12rays_rt_submit(Host* h, const VkCommandBuffer* cbs, uint32_t n) {
    std::lock_guard rl{g_reflectMu};
    if (!r.init || !r.lastAoCb || r.lastAoFrame != r.frameNo || r.lastCamRefresh == r.frameNo) return;
    bool has{false};
    for (uint32_t i = 0; i < n && !has; i++) has = cbs[i] == r.lastAoCb;
    if (!has) return;
    Slot& s{r.slots[r.recordSlot]};
    if (s.recorded) refreshCams(h, s);
}

extern "C" Z12RAYS_EXPORT void z12rays_rt_shutdown(Host* h) {
    reflectInitFinish(h, true);   // (an init still building pipelines: its worker runs this library's code; what it built is freed below)
    reflectShutdown(h);
    freeGpu(h);
}
