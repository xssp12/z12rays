// Z12RAYS ray tracing, shared by the kernels (reflections, ambient occlusion): Z12RAYS's resources (set 5 = the game's bindless
// material set, set 6 = Z12RAYS), frame constants, hit surfaces with the engine's materials, ray helpers, the engine's
// local lights. Included after the replaced pass's own declarations.
#ifndef Z12RAYS_RT_COMMON_HLSLI
#define Z12RAYS_RT_COMMON_HLSLI
// ---- Z12RAYS resources (set 5 = the game's bindless material set, set 6 = Z12RAYS)
[[vk::binding(73, 5)]] Texture2D z12raysTextures[65536] : register(t0, space5);   // (sized, as the game declares it: an unsized array needs runtimeDescriptorArray, which the game does not enable)
[[vk::binding(0, 6)]] RaytracingAccelerationStructure z12raysScene : register(t0, space6);
[[vk::binding(1, 6)]] SamplerState z12raysSampler : register(s0, space6);
[[vk::binding(2, 6)]] ByteAddressBuffer z12raysTriStatic : register(t1, space6);    // 48 B per triangle (see triangle record)
[[vk::binding(3, 6)]] ByteAddressBuffer z12raysTriDynamic : register(t2, space6);
[[vk::binding(4, 6)]] ByteAddressBuffer z12raysPosStatic : register(t3, space6);    // 48 B per triangle: 3 x (float3 world, packed normal)
[[vk::binding(5, 6)]] ByteAddressBuffer z12raysPosDynamic : register(t4, space6);
[[vk::binding(6, 6)]] ByteAddressBuffer z12raysFrame : register(t5, space6);        // frame constants (offsets below)
[[vk::binding(7, 6)]] RWByteAddressBuffer z12raysSamples : register(u0, space6);   // [0] counter, then 9 floats per sample
[[vk::binding(8, 6)]] Texture2D z12raysTex[4096] : register(t6, space6);          // classic material textures, terrain base colour maps
[[vk::binding(9, 6)]] ByteAddressBuffer z12raysRemap : register(t7, space6);      // per classic job: its 32 material texture slots -> z12raysTex
[[vk::binding(10, 6)]] RWTexture2D<float4> z12raysGI[2] : register(u1, space6);  // bounce light (quarter resolution): irradiance, view distance
[[vk::binding(11, 6)]] Texture2D<float4> z12raysLitScene : register(t11, space6);   // the game's last-frame HDR scene (the SSSR pass's scene history)
[[vk::binding(12, 6)]] Texture2D<float> z12raysLitDepth : register(t12, space6);    // and its depth
[[vk::binding(13, 6)]] RWByteAddressBuffer z12raysCache : register(u3, space6);  // world light cache: 32 B entries (key, frame, bounce irradiance rgb, sky visibility)

// frame constants
#define Z12RAYS_PAGES        0     // uint64 x 16: byte arena page addresses
#define Z12RAYS_CBV_TABLE    128   // uint64: address of 8192 x uint64 (material CBV i -> address)
#define Z12RAYS_INSTANCES    136   // uint64: instancesBuffer address (InstanceData, 144 B)
#define Z12RAYS_PASS         144   // uint64: RenderPassConstBuffer of the main view (a recent frame)
#define Z12RAYS_SH_OFF       152   // uint: offset of ambientSH9 in it
#define Z12RAYS_PSSM_OFF     156   // uint: offset of pssm.worldToLightProj in it
#define Z12RAYS_KS           160   // float4: sun scale (rgb): the deferred composite's 1 / pi
#define Z12RAYS_KA           176   // float4: sky scale (rgb): the deferred composite's 1 / pi
#define Z12RAYS_TERRAIN_COL  192   // float4: albedo for terrain triangles
#define Z12RAYS_ANISO        640   // uint: the texture footprint's long axis at most this many times its short one (rt_aniso; 1: one width, isotropic)
#define Z12RAYS_CLASSIC_COL  208   // float4: albedo for classic-path triangles without a bindless material
#define Z12RAYS_MODE         224   // uint: 0 hybrid, 1 material shading only, 2 albedo only, 3 history only (as SSSR, RT hits)
#define Z12RAYS_SAMPLE_CAP   228   // uint
#define Z12RAYS_VALID        232   // uint: bit 0 static scene, bit 1 dynamic scene
#define Z12RAYS_MAX_T        236   // float: max reflection distance
#define Z12RAYS_INST_CAP     240   // uint: instancesBuffer elements
#define Z12RAYS_SUNDIR_OFF   244   // uint: offset of fogSunDirection in the pass constants (0xFFFFFFFF: use the PSSM axis)
#define Z12RAYS_SUNRAD_OFF   248   // uint: offset of fogSunRadiance
#define Z12RAYS_TEX_COUNT    268   // uint: descriptors in the game's bindless texture array (indices past it are never sampled)
#define Z12RAYS_EMIS_OFF     252   // uint x 4: offsets of lastFrameExposure, emissiveFallbackIntensity, emissiveExposureStrength, emissiveExposureStartEV
#define Z12RAYS_LIGHT_LIST   272   // uint64: the game's clustered light list (ClusterLight, 160 B each); 0 = no local lights
#define Z12RAYS_LIGHT_SEL    280   // uint64: this frame's selection from it: [0] count, [16..] light indices (nearest the camera first)
#define Z12RAYS_COOKIES      288   // uint: bit i = the lights' cookie texture i is bound at z12raysTex[Z12RAYS_COOKIE_SLOT + i]
#define Z12RAYS_COOKIE_SLOT  4088
#define Z12RAYS_VEL_SLOT     4084  // the game's screen velocity (last uv - this uv; camera and moving objects), when Z12RAYS_VEL
#define Z12RAYS_VEL          476   // uint: 1 = Z12RAYS_VEL_SLOT holds this frame's velocity buffer
#define Z12RAYS_AO_SCREEN    484   // uint: rt_ao_screen (AO rays through the depth buffer first: 0 off, 1 on, 2 debug counts)
#define Z12RAYS_AO_MODE      492   // uint: rt_ao_mode (0 ray-traced short-range AO, 1 the game's horizon search for it + Z12RAYS's long range)
#define Z12RAYS_GI_SUN_CACHE 488   // uint: rt_gi_sun_cache (bounce hits take the sun's visibility from the world cache)
#define Z12RAYS_FOLIAGE_OPEN 532   // float: rt_foliage_open_pct: the share of the long-range sky occlusion leaves get back (0 = as solid)
#define Z12RAYS_W2S_OFF      540   // uint: offset of worldToScreenPos0 in the pass constants (0xFFFFFFFF: unknown)
#define Z12RAYS_PASS_CANDS   544   // uint64 x 4: this frame's camera constant buffers, most colour draws first (Z12RAYS_PASS is the first)
#define Z12RAYS_PASS_NCAND   576   // uint: how many
#define Z12RAYS_SUN_DIM      580   // float: rt_sun_dim: below this exposed sun luminance (moonlight) no sun rays: unshadowed (it lights next to nothing)
#define Z12RAYS_REFL_SMOOTH  592   // uint: rt_refl_cache_smooth: reflection hits read the world light cache between cells (1) or the nearest (0)
#define Z12RAYS_GI_MISS_SKY  596   // uint: rt_gi_miss_sky: a bounce hit the light cache misses traces a sky ray (0: counts as open sky)
#define Z12RAYS_GI_YOUNG     600   // uint: rt_gi_young: young bounce-light spots get more rays and a wider filter (0: 2x rays with no history)
#define Z12RAYS_GI_CUT_KEEP  604   // uint: rt_gi_cut_keep: the bounce light keeps its history across the engine's camera cut (validated)
#define Z12RAYS_GI_SEED_AGE  608   // float: rt_gi_seed_age: frames a light-cache seed counts as in a fresh spot's history
#define Z12RAYS_GI_DYN_FAST  612   // uint: rt_gi_dyn_fast: bounce-light spots whose rays meet a moving object average over 4 frames
#define Z12RAYS_LAMP_GRATE   616   // uint: rt_lamp_grate: alpha-tested meshes within 1 m of a lamp do not shadow it
#define Z12RAYS_GI_DYN_SKY   620   // uint: rt_gi_dyn_sky: ray hits on moving geometry (cars) trace their own sky rays; 0: they count as open sky
#define Z12RAYS_SKY_FRESH    624   // uint: rt_sky_fresh: a point with no history and no cache cell of its size takes a coarser cell, else traced rays (0: open sky)
#define Z12RAYS_LOC_MIN_D    628   // float: rt_local_min_cm: ray hits nearer a local light than this (or its emitter radius) are lit as at that distance
#define Z12RAYS_SPEC_AA      632   // uint: rt_spec_aa: reflection rays widen their lobe by the normal's change to the next pixels (geometric specular AA)
#define Z12RAYS_REFL_SUNCACHE 636   // uint: rt_refl_sun_cache: reflection hits on the static world take the light cache's per-cell sun visibility (refreshed 1 frame in 8) instead of a shadow ray each
#define Z12RAYS_SCENE_AGE    588   // uint: frames since the static scene changed (load, teleport, rebuild)
#define Z12RAYS_SUN_TERRAIN  584   // float: rt_sun_terrain_m: terrain farther than this along a sun ray casts no ray-traced shadow (0 = any distance)
#define Z12RAYS_SUN_DIAG_AT() (16u + z12raysFrame.Load(Z12RAYS_SAMPLE_CAP) * 36u + 1024u * 12u + 912u)   // z12raysSamples: the view check's result, then the last good eye
#define Z12RAYS_FOLIAGE_SSS  528   // uint: rt_foliage_sss (1: ray hits on leaves pass the sun through as the game's sun pass does)
#define Z12RAYS_GI_SHARE     480   // float: the share of bounce light texels that trace rays this frame (rt_gi_rate / fps, 0.25..1)
#define Z12RAYS_PER_PIXEL    316   // uint: reflections: trace every pixel the game would copy from its quad ray (2), near-mirror ones (1), or copy them (0)
#define Z12RAYS_MIRROR_ALPHA 320   // float: reflections: GGX alpha below which the exact mirror ray is used
#define Z12RAYS_GI           324   // uint: bounce light: bit 0 on, bit 1 the image written this frame (the other holds last frame's)
#define Z12RAYS_GI_STRENGTH  328   // float: bounce light scale (1 = physical)
#define Z12RAYS_GI_RANGE     332   // float: bounce ray length (m)
#define Z12RAYS_SUN_DATA     336   // uint64: the game's forward light buffer (LightData, 64 B each; the sun at sunLightId); 0 = unknown this frame
#define Z12RAYS_SUN_ID_OFF   344   // uint: offset of sunLightId in the pass constants
#define Z12RAYS_SUN_BYTES    348   // uint: bytes of the light buffer in range
#define Z12RAYS_EYE_OFF      296   // uint: offset of eyePosWorld in the pass constants
#define Z12RAYS_REM_OFF      300   // uint: offset of cameraRemainder (0xFFFFFFFF: none)
#define Z12RAYS_GI_RAYS      352   // uint: bounce rays per quarter-resolution pixel (1..4)
#define Z12RAYS_CLOUD_EXT    356   // uint: offset of pssm.cloudCookieHalfExtentM in the pass constants (0xFFFFFFFF: no cloud shadow cookie bound)
#define Z12RAYS_CLOUD_BIAS   360   // uint: offset of pssm.cloudCookieSnapBias
#define Z12RAYS_CLOUD_SLOT   4087  // z12raysTex slot of the cloud shadow cookie
#define Z12RAYS_FRAME_NO     368   // uint: Z12RAYS's frame counter
#define Z12RAYS_SUN_SHADOW   372   // uint: ray-traced sun shadows (0 the game's cascades, 1 ray traced, 2 debug: traced pixels at half contrast)
#define Z12RAYS_SUN_CONE     376   // float: the sun's angular radius in radians (penumbra half-width per metre of gap)
#define Z12RAYS_LOCAL_SHADOW 380   // uint: ray-traced local-light shadows (0 the game's pass, 1 lights without a shadow map, 2 every light)
#define Z12RAYS_LOCAL_RAYS   384   // uint: local-light shadow rays per pixel at most
#define Z12RAYS_SKY_VIS      388   // uint: 1 = the AO term carries the long-range sky visibility from the bounce rays
#define Z12RAYS_EMIS_GI      392   // uint: 1 = glowing surfaces with no engine light near them light the scene through the bounce rays
#define Z12RAYS_SSSR_CUT     396   // float: the reflection pass's roughness cut-off (GGX alpha; pixels below it get traced reflections)
#define Z12RAYS_GI_DIV       400   // uint: bounce light resolution divisor (4 quarter, 2 half)
#define Z12RAYS_CACHE        408   // uint: world light cache (1 on: the bounce pass writes, hits read bounce light and sky visibility)
#define Z12RAYS_FOG_RT       404   // uint: ray-traced fog lighting (0 the game's fog, 1 shadowed sun + local lights, 2 debug sun visibility, 3 debug local lights, 4 no local lights)
#define Z12RAYS_LIT          364   // uint: 1 = z12raysLitScene / z12raysLitDepth hold the game's last frame (bounce light lit-pixel lookups)
#define Z12RAYS_DEBUG        292   // uint: rt_debug_flags (bit 0 geometric normals, 1 no normal maps, 2 albedo 0.5, 3 no local shadows)
#define Z12RAYS_OWN          424   // uint: own lighting (1: the sky light through the bounce rays' open directions and the long-range sky occlusion
                               // on every surface replace the game's ambient; set only while the game's final AO is bound at Z12RAYS_AOF_SLOT)
#define Z12RAYS_LIT_VIEW_AT() (16u + z12raysFrame.Load(Z12RAYS_SAMPLE_CAP) * 36u + 1024u * 12u + 256u)   // z12raysSamples: last frame's view for the lit
                               // scene (float4x4 prev world-to-screen, rows; float4 current - previous camera; uint frame; +96 float3 its camera), written by the main view's AO pass
#define Z12RAYS_AOF_IDX      428   // uint: which of the two final AO slots holds this frame's (0, 1; else none: no sky change)
#define Z12RAYS_AOF_SLOT     4086  // z12raysTex slots of the game's final AO, minus Z12RAYS_AOF_IDX (the GTAO upsample writes two images in turn)

uint64_t frameAddr(uint off) { return (uint64_t(z12raysFrame.Load(off + 4)) << 32) | z12raysFrame.Load(off); }
// the camera constants of the view the screen passes shade (the most-drawn view is usually it, but a car mirror's or another
// colour view's could win a frame: its eye taken for the screen's moved every reconstructed point by metres, a frame's sun
// shadows, bounce light and cabin lighting off, frames flickering in turn). The first screen pass of the frame (the AO kernel,
// with the game's GTAO matrices) picks the matching one (z12raysPassForView) and stores it at Z12RAYS_VIEW_SEL_AT(); a barrier after
// it makes it visible to the later passes. g_viewPass: a kernel that matched it itself (AO, sun mask) uses its own choice
#define Z12RAYS_VIEW_SEL_AT() (16u + z12raysFrame.Load(Z12RAYS_SAMPLE_CAP) * 36u + 1024u * 12u + 944u)
static uint64_t g_viewPass = 0;
uint64_t z12raysViewPass() {
    if (g_viewPass != 0) return g_viewPass;
    const uint4 v = z12raysSamples.Load4(Z12RAYS_VIEW_SEL_AT());
    if (v.w == 1u && v.z == z12raysFrame.Load(368u)) return (uint64_t(v.y) << 32) | v.x;   // (this frame's choice; 368: Z12RAYS_FRAME_NO)
    return frameAddr(144u);   // (Z12RAYS_PASS)
}
uint rdU(uint64_t a) { return vk::RawBufferLoad<uint>(a, 4); }
float rdF(uint64_t a) { return asfloat(vk::RawBufferLoad<uint>(a, 4)); }
float3 rdF3(uint64_t a) { return float3(rdF(a), rdF(a + 4), rdF(a + 8)); }
float4 rdF4(uint64_t a) { return float4(rdF(a), rdF(a + 4), rdF(a + 8), rdF(a + 12)); }
float4 frameF4(uint off) { return asfloat(z12raysFrame.Load4(off)); }
uint64_t arenaAddr(uint off) {   // 0 when the page doesn't exist (never read through it)
    uint64_t p = frameAddr(Z12RAYS_PAGES + (off >> 28) * 8);
    return p == 0 ? 0 : p + uint64_t(off & 0x0FFFFFFFu);
}

float3 unpackRGBA8(uint p) { return float3(p & 255u, (p >> 8) & 255u, (p >> 16) & 255u) / 255.0; }
float4 unpackRGBA8x4(uint p) { return float4(p & 255u, (p >> 8) & 255u, (p >> 16) & 255u, p >> 24) / 255.0; }
float3 srgbToLinear(float3 c) { return select(c <= 0.04045, c / 12.92, pow((c + 0.055) / 1.055, 2.4)); }
float3 toLinearColorBng(float3 c) { return c * (c * (c * 0.305306011 + 0.682171111) + 0.012522878); }   // hdrEncode toLinearColor

// the engine's emissive exposure (bng.hlsl compressEmissiveExposure, per-pass constants)
struct EmissiveParams { float compressed; float fallback; float exposure; bool valid; };
EmissiveParams emissiveParams() {
    EmissiveParams p; p.compressed = 0; p.fallback = 1; p.exposure = 1; p.valid = false;
    uint64_t pass = z12raysViewPass();
    const uint4 o = z12raysFrame.Load4(Z12RAYS_EMIS_OFF);
    if (pass == 0 || o.x == 0xFFFFFFFFu) return p;
    const float exposure = rdF(pass + o.x);
    if (isfinite(exposure) && exposure > 0) p.exposure = exposure;
    p.fallback = o.y != 0xFFFFFFFFu ? rdF(pass + o.y) : 1;
    const float strength = o.z != 0xFFFFFFFFu ? rdF(pass + o.z) : 0;
    const float startEV = o.w != 0xFFFFFFFFu ? rdF(pass + o.w) : 0;
    const float ev = -log2(max(exposure, 1e-6));
    p.compressed = exposure * exp2(-strength * max(startEV - ev, 0.0));
    p.valid = isfinite(p.compressed) && p.compressed > 0;
    return p;
}

// the ray cone of the hits being shaded (reflection rays: the pixel's footprint, so off-screen reflections get the texture
// detail the camera would see there): its width at the ray's origin and its growth per metre; 0: no cone (the coarse
// distance mip; AO, bounce and shadow rays average many hits)
static float g_coneW0 = 0, g_coneSpread = 0;
// reflections that only TAA averages (car mirrors): shadow picks among the local lights per hit (1..4), and the light cache
// blended between cells (cacheLookupSmooth)
static uint g_locPicks = 1;
static float g_dynSkipT = 0.0;   // (occluded(): hits on moving geometry nearer than this along the ray pass; see z12raysFwdSurfaceVis)
static bool g_locShadowRays = true;   // (false: lamps light a hit unshadowed: the reflection pass at night, where 64 lamps x 2 shadow
                                      // rays at every reflection hit cost ~6 ms; a reflected lamp's shadow is rarely seen)
static bool g_cacheSmooth = false;
// road decals in reflections: the game blends each layer by its coverage (material opacity x texture x the corners' visibility)
// over what lies under it. Cut at a half, a layer whose visibility fades across its triangles left straight-edged patches of
// the pale ground under the road in the mirrors. true: hitSurface gives a road decal's coverage as it is (0..1) to a caller
// that blends the layers (the reflection loops); false: solid where it covers at least half (shadows, AO, the rest)
static bool g_decalBlend = false;
// anisotropic texture footprints (hitSurface's two axes, g_uvAniso) allowed for the hits this pass reads: true everywhere but in
// the screen's reflection pass, which turns them on only for the hits it shades (no lit pixel to reuse). There every hit's
// opacity test paid for them, through foliage up to 12 times a ray: 2.6 ms of 16 in a forest (RTX 3090 Ti, 4K at 0.67)
static bool g_anisoAllowed = true;
static uint g_decalProbe = 0;   // (debug, the scene view's probes in the combine pass: 1 decal visibility ignored, 2 the visibility as the colour,
                                // 3 the UVs' fractions as the colour, 4 the material's own data, 5 its maps at full detail; 0 everywhere else)
float decalOpacity(float a) { return g_decalBlend ? saturate(a) : (a >= 0.5 ? 1.0 : 0.0); }
// a material layer's colour detail map over its colour map, as the game blends it (defaultMat.hlsl blendDetail: added around mid
// grey, x baseColorDetailFactor). Left out, a layer whose colour comes from its detail map (a drag strip's asphalt: map 0.1,
// factor 0.05) was near black in the reflections where the game draws dark grey
float3 colorDetail(float3 map, float3 detail, float factor) { return saturate(map + (detail * 2 - 1) * max(factor, 0)); }

// texture detail of a hit: x a mip level, or where y > 0, the footprint in UV units (the sampler picks each texture's mip
// from it, as rasterisation picks one from screen derivatives). With g_uvAniso, the footprint's two axes instead (hitSurface):
// the long one along the ray's way across the surface, the short one across it, so the sampler filters anisotropically as the
// game's rasterisation does. One width for both (the long one) blurred a road marking seen at a slant into the road: a 20 cm
// yellow line behind the car faded to a pale trace in the mirrors a few metres back, where the game draws it sharp
// (the axes are for the hit's own UVs, footprint g_uvLodY: a map read at scaled UVs, a detail map's uv x its scale, passes its
// footprint scaled as much, and the axes follow it; the base UVs' axes on a detail map 8 times finer read it 3 mips too sharp)
static bool g_uvAniso = false;
static float2 g_uvDx = 0, g_uvDy = 0;
static float g_uvLodY = 1;
float4 texAt(Texture2D tex, float2 uv, float2 lod) {
    if (lod.y > 0 && g_uvAniso) { const float k = lod.y / g_uvLodY; return tex.SampleGrad(z12raysSampler, uv, g_uvDx * k, g_uvDy * k); }
    return lod.y > 0 ? tex.SampleGrad(z12raysSampler, uv, float2(lod.y, 0), float2(0, lod.y)) : tex.SampleLevel(z12raysSampler, uv, lod.x);
}
float4 bindlessSample(uint idx, float2 uv, float2 lod) {
    if (idx >= z12raysFrame.Load(Z12RAYS_TEX_COUNT)) return 1;
    return texAt(z12raysTextures[NonUniformResourceIndex(idx)], uv, lod);
}
float4 z12raysTexSample(uint slot, float2 uv, float2 lod) { return texAt(z12raysTex[NonUniformResourceIndex(min(slot, 4095u))], uv, lod); }
// a material texture: classic jobs through their remap (32 slots from texBase), bindless ones from the game's array
// (classic: slot 0 is none: no view, or one the game destroyed while streaming textures that the module could not read again
// (it points that slot's remap entries here). The map's neutral value then, the layer's factors alone: the array's first slot
// holds some other texture, and that one all over the material was the mirrors' broken textures)
uint classicSlot(uint texBase, uint idx) { return z12raysRemap.Load((texBase + min(idx, 31u)) * 4); }
float4 classicTex(uint slot, float2 uv, float2 lod, float4 none) { return slot == 0 ? none : z12raysTexSample(slot, uv, lod); }
float4 matTex(bool classic, uint texBase, uint idx, float2 uv, float2 lod, float4 none = 1) {
    return classic ? classicTex(classicSlot(texBase, idx), uv, lod, none) : bindlessSample(idx, uv, lod);
}

struct Surface { float3 albedo; float3 emissive; float3 normal; float3 geoNormal; float3 smoothNormal; bool valid; float opacity; float metallic; float roughness; float clearCoat; float coatRoughness; uint kind; float subsurface; };   // kind: 0 bindless, 1 classic, 2 terrain map, 3 terrain/none (+4 dynamic); smoothNormal: the vertex normals' (no normal map: a clear coat lies smooth over it)

// tangent-space normal as the engine decodes it (shadergen.h.hlsl decodeNormal, packing.h.hlsl decodeNormalRG)
float3 decodeNormalRGBng(float2 rg) { float2 n = rg * 2 - 1; float3 v = float3(n, sqrt(saturate(1 - dot(n, n)))); v.y = -v.y; return normalize(v); }
float3 decodeNormalBng(float4 n, uint flags) {
    if (flags & (1u << 17)) return decodeNormalRGBng(n.ag);   // DXT5nm
    if (flags & (1u << 16)) return decodeNormalRGBng(n.gr);   // 3Dc
    if (flags & (1u << 31)) return decodeNormalRGBng(n.ba);   // BC5 in zw (terrain-style)
    if (flags & (1u << 15)) return decodeNormalRGBng(n.rg);   // BC5
    float3 v = normalize(n.xyz * 2 - 1); v.y = -v.y; return v;
}
// world normal from a tangent-space one: tangent frame from the triangle's positions and UVs (dP/du, dP/dv, as the
// mesh tangents are built), Gram-Schmidt against the smooth normal N; N itself when the UVs are degenerate
float3 perturbNormal(float3 N, float3 p0, float3 p1, float3 p2, float2 t0, float2 t1, float2 t2, float3 nts) {
    const float3 e1 = p1 - p0, e2 = p2 - p0;
    const float2 d1 = t1 - t0, d2 = t2 - t0;
    const float det = d1.x * d2.y - d1.y * d2.x;
    if (abs(det) < 1e-12) return N;
    const float r = 1.0 / det;
    float3 T = (e1 * d2.y - e2 * d1.y) * r, B = (e2 * d1.x - e1 * d2.x) * r;
    T -= N * dot(N, T);
    if (dot(T, T) < 1e-12) return N;
    T = normalize(T);
    const float handed = dot(cross(N, T), B) < 0 ? -1.0 : 1.0;
    const float3 Bo = cross(N, T) * handed;
    const float3 n = normalize(T * nts.x + Bo * nts.y + N * nts.z);
    return all(isfinite(n)) ? n : N;
}
// ---- a layered material's layers 1-3 (defaultMat.hlsl processLayers): each blends over the ones below by its own opacity
// (layer 0's factor is 1), attribute by attribute; its maps read either UV set by the layer's flags (the second: dirt, wear and
// moss masks over a tiling base, record [9..11]), its detail maps at that set x detailScale. Layer 0 is the hit's own code.
// Kept lean (the kernels that shade hits sit at their register limit): each attribute blended as soon as it is read, the
// record's colours read again where a layer asks for them; a palette layer takes no instance colour (vehicles, the palette
// users, are never layered here); alpha tests read layer 0's opacity (an overlay over a cut-out's holes barely ever fills them)
struct Z12raysLayerIn {
    uint64_t mat; uint n; bool classic; uint texBase; uint inst; uint rb;   // rb: the triangle record (inst 0: static)
    float2 uvA, uvB; float lodX, lodYA, lodYB;                              // the two UV sets, their footprints (lod.y), the distance mip
};
struct Z12raysLayerAcc { float3 baseColor; float3 emissive; float metallic; float rough; float coat; float coatRough; float3 nts; bool normalMap; };
// the second UV set's footprint axes (as g_uvDx/g_uvDy for the first): swapped in while a map reads that set
static bool g_uv1Aniso = false;
static float2 g_uv1Dx = 0, g_uv1Dy = 0;
static float g_uv1LodY = 1;
float4 z12raysLayerTex(Z12raysLayerIn L, uint idx, bool set1, float2 scale, float4 none) {   // (one fetch whichever set: selects, not branches)
    const bool a0 = g_uvAniso; const float2 dx0 = g_uvDx, dy0 = g_uvDy; const float ly0 = g_uvLodY;
    g_uvAniso = set1 ? g_uv1Aniso : a0; g_uvDx = set1 ? g_uv1Dx : dx0; g_uvDy = set1 ? g_uv1Dy : dy0; g_uvLodY = set1 ? g_uv1LodY : ly0;
    const float4 v = matTex(L.classic, L.texBase, idx, (set1 ? L.uvB : L.uvA) * scale, float2(L.lodX, (set1 ? L.lodYB : L.lodYA) * max(abs(scale.x), abs(scale.y))), none);
    g_uvAniso = a0; g_uvDx = dx0; g_uvDy = dy0; g_uvLodY = ly0;
    return v;
}
uint z12raysLayerRec(Z12raysLayerIn L, uint off) { return L.inst == 0 ? z12raysTriStatic.Load(L.rb + off) : z12raysTriDynamic.Load(L.rb + off); }
float z12raysDetailBlend(float map, float detail, float factor) { return saturate(map + (detail * 2 - 1) * max(factor, 0)); }
Z12raysLayerAcc z12raysBlendLayers(Z12raysLayerAcc a, Z12raysLayerIn L, EmissiveParams ep) {
    [loop] for (uint i = 1; i < L.n; i++) {
        const uint64_t ld = L.mat + 80 + 256 * i;
        const uint lf = rdU(ld + 60), used = rdU(ld + 160);
        const bool pal = (used & (1u << 9)) != 0;
        const float2 ds = float2(rdF(ld + 64), rdF(ld + 68));
        const bool dB = (lf & (1u << 3)) != 0;   // (detailMapUV1: the colour, metallic and roughness detail maps' set)
        // the layer's opacity: its blend factor (opacity x opacity map x opacity detail, x the instance colour's alpha where it asks)
        float f = rdF(ld + 12);
        if (!pal && (lf & (1u << 29))) f *= float(z12raysLayerRec(L, L.classic ? 32 : 20) >> 24) / 255.0;   // instanceOpacity
        if (used & 1u) f *= z12raysLayerTex(L, rdU(ld + 72), (lf & (1u << 6)) != 0, 1, 0).x;               // (a lost map: the layer nowhere)
        if (used & (1u << 15)) f *= z12raysDetailBlend(1, z12raysLayerTex(L, rdU(ld + 132), (lf & (1u << 30)) != 0, ds, 0.5).x, rdF(ld + 152));
        f = saturate(f);
        if (f <= 0) continue;
        const uint r0y = z12raysLayerRec(L, 4);
        const float3 vcol = ((r0y >> 24) & 32u) ? toLinearColorBng(unpackRGBA8(r0y)) : 1;   // (the record's vertex colour, bindless)
        const float3 icol = pal ? 1 : unpackRGBA8(z12raysLayerRec(L, L.classic ? 32 : 20));        // (instance colour 0)
        {
            float3 bc = rdF3(ld) * ((lf & (1u << 20)) ? vcol : 1) * ((lf & (1u << 18)) ? icol : 1);   // vtxColorToBaseColor, instanceBaseColor
            const float3 bm = (used & 4u) ? z12raysLayerTex(L, rdU(ld + 80), (lf & 1u) != 0, 1, float4(0.2, 0.2, 0.2, 1)).rgb : 1;
            const float3 bd = (used & (1u << 7)) ? z12raysLayerTex(L, rdU(ld + 100), dB, ds, 0.5).rgb : 0.5;
            a.baseColor = lerp(a.baseColor, bc * colorDetail(bm, bd, rdF(ld + 136)), f);
        }
        {
            const uint flags2 = rdU(ld + 156);
            float3 em = max(rdF3(ld + 16), 0) * ((lf & (1u << 23)) ? vcol : 1) * ((lf & (1u << 19)) ? icol : 1);   // vtxColorToEmissive, instanceEmissive
            if (flags2 & 1u) em *= ep.fallback;
            if (flags2 & 2u) em /= max(ep.compressed, 1e-6);
            if (used & 64u) em *= z12raysLayerTex(L, rdU(ld + 96), (lf & (1u << 10)) != 0, 1, 1).rgb;
            a.emissive = lerp(a.emissive, em, f);
        }
        a.metallic = lerp(a.metallic, rdF(ld + 32) * z12raysDetailBlend((used & 8u) ? z12raysLayerTex(L, rdU(ld + 84), (lf & (1u << 12)) != 0, 1, 0).x : 1,
                                                         (used & (1u << 12)) ? z12raysLayerTex(L, rdU(ld + 120), dB, ds, 0.5).x : 0.5, rdF(ld + 140)), f);
        a.rough = lerp(a.rough, rdF(ld + 28) * z12raysDetailBlend((used & 16u) ? z12raysLayerTex(L, rdU(ld + 88), (lf & (1u << 11)) != 0, 1, 1).x : 1,
                                                   (used & (1u << 13)) ? z12raysLayerTex(L, rdU(ld + 124), dB, ds, 0.5).x : 0.5, rdF(ld + 144)), f);
        a.coat = lerp(a.coat, rdF(ld + 40) * ((used & (1u << 10)) ? z12raysLayerTex(L, rdU(ld + 112), (lf & (1u << 13)) != 0, 1, 1).r : 1), f);
        a.coatRough = lerp(a.coatRough, rdF(ld + 44) * ((used & (1u << 11)) ? z12raysLayerTex(L, rdU(ld + 116), (lf & (1u << 13)) != 0, 1, 1).r : 1), f);
        float3 nt = float3(0, 0, 1);
        const uint ni = rdU(ld + 76), ndi = rdU(ld + 104);
        const bool hasN = (used & 2u) && (L.classic ? classicSlot(L.texBase, ni) != 0 : ni < z12raysFrame.Load(Z12RAYS_TEX_COUNT));
        const bool hasND = (used & (1u << 8)) && (L.classic ? classicSlot(L.texBase, ndi) != 0 : ndi < z12raysFrame.Load(Z12RAYS_TEX_COUNT));
        if (hasN) nt = decodeNormalBng(z12raysLayerTex(L, ni, (lf & (1u << 4)) != 0, 1, 1), lf);
        const float str = rdF(ld + 52);
        nt = normalize(nt * float3(str, str, 1));
        if (hasND) {   // normal detail: its xy added, x normalDetailMapStrength
            nt.xy += decodeNormalBng(z12raysLayerTex(L, ndi, (lf & (1u << 5)) != 0, ds, 1), lf).xy * rdF(ld + 56);
            nt = normalize(nt);
        }
        if (all(isfinite(nt))) a.nts = normalize(lerp(a.nts, nt, f));
        a.normalMap = a.normalMap || hasN || hasND;
    }
    return a;
}
float3 unpackNormalR11G11B10(uint p) { return normalize(float3(p & 2047u, (p >> 11) & 2047u, p >> 22) / float3(2047.0, 2047.0, 1023.0) * 2.0 - 1.0); }

// full = false: opacity only (looking through glass and leaves); full = true: everything the shading needs
// a terrain hit inside a hole (the game discards those pixels; Z12RAYS's terrain triangles can be coarser than the hole, e.g. a
// shadow cascade's level of detail spanning a highway cut): record [6] = its hole map's z12raysTex slot + 1, the UVs are the
// heightmap's
bool terrainHole(uint inst, uint prim, float2 bary, float3 rayDir) {
    const uint rb = prim * 48u;
    const uint4 r0 = inst == 0 ? z12raysTriStatic.Load4(rb) : z12raysTriDynamic.Load4(rb);
    if (((r0.y >> 24) & 7u) != 4u) return false;
    {   // terrain is a height field: hit from below, it is a coarse level of detail bridging a cut or canyon the game draws
        // finer (or the far side of a hill seen through it); no open-air ray meets it that way
        const uint pb = prim * 48u;
        const float3 a = asfloat((inst == 0 ? z12raysPosStatic.Load4(pb) : z12raysPosDynamic.Load4(pb)).xyz);
        const float3 b = asfloat((inst == 0 ? z12raysPosStatic.Load4(pb + 16) : z12raysPosDynamic.Load4(pb + 16)).xyz);
        const float3 c = asfloat((inst == 0 ? z12raysPosStatic.Load4(pb + 32) : z12raysPosDynamic.Load4(pb + 32)).xyz);
        float3 nu = cross(b - a, c - a);
        if (nu.z < 0) nu = -nu;
        if (dot(nu, rayDir) > 0) return true;
    }
    const uint hs = inst == 0 ? z12raysTriStatic.Load(rb + 24) : z12raysTriDynamic.Load(rb + 24);
    if (hs == 0 || hs > 4096u) return false;
    const uint r1 = inst == 0 ? z12raysTriStatic.Load(rb + 16) : z12raysTriDynamic.Load(rb + 16);
    const float2 uv0 = f16tof32(uint2(r0.z & 0xFFFFu, r0.z >> 16)), uv1 = f16tof32(uint2(r0.w & 0xFFFFu, r0.w >> 16)), uv2 = f16tof32(uint2(r1 & 0xFFFFu, r1 >> 16));
    const float2 uv = saturate(uv0 * (1 - bary.x - bary.y) + uv1 * bary.x + uv2 * bary.y);
    uint tw, th;
    z12raysTex[NonUniformResourceIndex(hs - 1)].GetDimensions(tw, th);
    return z12raysTex[NonUniformResourceIndex(hs - 1)].Load(int3(min(uint2(uv * float2(tw, th)), uint2(tw - 1, th - 1)), 0)).r > 0.999;
}

Surface hitSurface(uint inst, uint prim, float2 bary, float3 rayDir, float t, EmissiveParams ep, bool full) {
    Surface s;
    s.valid = true;
    s.emissive = 0;
    s.opacity = 1;
    s.albedo = 0;
    s.metallic = 0; s.roughness = 1; s.clearCoat = 0; s.coatRoughness = 0.03; s.kind = inst == 0 ? 0 : 4; s.subsurface = 0;
    // geometric normal from the triangle soup, facing the ray; shading normal from the vertex normals where the decode
    // had them (bindless meshes), on the geometric normal's side
    uint pb = prim * 48u;
    uint4 a0, a1, a2;
    if (inst == 0) { a0 = z12raysPosStatic.Load4(pb); a1 = z12raysPosStatic.Load4(pb + 16); a2 = z12raysPosStatic.Load4(pb + 32); }
    else           { a0 = z12raysPosDynamic.Load4(pb); a1 = z12raysPosDynamic.Load4(pb + 16); a2 = z12raysPosDynamic.Load4(pb + 32); }
    float3 n = normalize(cross(asfloat(a1.xyz) - asfloat(a0.xyz), asfloat(a2.xyz) - asfloat(a0.xyz)));
    if (dot(n, rayDir) > 0) n = -n;
    s.geoNormal = n;
    s.normal = n;
    float3 smoothN = n;      // the mesh's own (unflipped) smooth normal: the tangent frame is built around it
    bool backFace = false;   // the ray hit the side the smooth normal points away from
    const uint dbg = z12raysFrame.Load(Z12RAYS_DEBUG);
    if (full && a0.w != 0 && a1.w != 0 && a2.w != 0 && (dbg & 1u) == 0) {
        float3 ns = unpackNormalR11G11B10(a0.w) * (1 - bary.x - bary.y) + unpackNormalR11G11B10(a1.w) * bary.x + unpackNormalR11G11B10(a2.w) * bary.y;
        if (dot(ns, ns) > 1e-6) {
            ns = normalize(ns);
            smoothN = ns;
            backFace = dot(ns, n) < 0;
            s.normal = backFace ? -ns : ns;
        }
    }
    s.smoothNormal = s.normal;
    // triangle record (48 B): matRef, emissive factor | category << 24, uv0, uv1, uv2 (half2 each), colours 0..2 (or the
    // classic material address, texture base), paint data 0..3 (per palette channel: roughness, metallic, coat, coat roughness)
    const uint rb = prim * 48u;
    uint4 r0 = inst == 0 ? z12raysTriStatic.Load4(rb) : z12raysTriDynamic.Load4(rb);
    uint r1 = inst == 0 ? z12raysTriStatic.Load(rb + 16) : z12raysTriDynamic.Load(rb + 16);
    uint3 r2 = inst == 0 ? z12raysTriStatic.Load3(rb + 20) : z12raysTriDynamic.Load3(rb + 20);
    uint matRef = r0.x;
    // classic materials: [8] the object's cspInstance.instanceColors[0] (RGBA8), which the game multiplies in where the layer
    // asks for it: road markings take their paint colour from it (a grey line texture under a yellow instance colour)
    const uint instColor = matRef == 0xFFFFFFFEu ? (inst == 0 ? z12raysTriStatic.Load(rb + 32) : z12raysTriDynamic.Load(rb + 32)) : 0u;
    const uint cat = (r0.y >> 24) & 7u;   // (low 24 bits: emissive factor; category bit 3: a layered material)
    const bool matV0 = ((r0.y >> 24) & 16u) != 0;   // version 0 material (defaultMatV0)
    const bool vcolRec = ((r0.y >> 24) & 32u) != 0;   // [1] low 24 bits: the triangle's mean vertex colour (not an emissive factor)
    // a road decal: its coverage as it is to the reflection loops, which blend the stack (decalOpacity, roadDecalStack), else
    // solid where it covers at least half. The game blends them (tyre marks and stains at ~40 %, clear gaps at 0); their small
    // alpha-test value made every such overlay opaque, black patches on the road in the mirrors
    const bool decal = ((r0.y >> 24) & 64u) != 0;
    // a layered material (category bit 3; the decode's): its second UV set in [9..11], its layer count - 1 in [8] (bindless) or
    // [1]'s low bits (classic); hits blend layers 1-3 over layer 0 (debug bit 28: layer 0 only)
    const bool layered = ((r0.y >> 24) & 8u) != 0 && (dbg & (1u << 28)) == 0;
    // its corners' visibility ([9], a byte each, bit 24: present), which the game multiplies into the opacity where the material
    // has MaterialFlagVisibility (processVisibility): a light grey wear overlay at a fraction only tints the asphalt; taken
    // whole it paved the road pale in the mirrors
    float decalVis = 1.0;
    if (decal && matRef == 0xFFFFFFFEu) {
        const uint vw = inst == 0 ? z12raysTriStatic.Load(rb + 36) : z12raysTriDynamic.Load(rb + 36);
        if (vw >> 24) decalVis = dot(float3(vw & 255u, (vw >> 8) & 255u, (vw >> 16) & 255u) / 255.0, float3(1 - bary.x - bary.y, bary.x, bary.y));
        // and its distance fade ([11], the decode's: the object's fade end and start), from the main camera as the game's vertex
        // shader fades each corner (so a reflection shows the road as the view does), times the frame's detailAdjust
        const uint df = inst == 0 ? z12raysTriStatic.Load(rb + 44) : z12raysTriDynamic.Load(rb + 44);
        if (df != 0u) {
            const uint64_t pass = z12raysViewPass();
            const uint ro = z12raysFrame.Load(Z12RAYS_REM_OFF);
            const float da = pass != 0 && ro != 0xFFFFFFFFu ? rdF(pass + ro + 12) : 1.0;   // (detailAdjust follows cameraRemainder)
            const float2 f = f16tof32(uint2(df & 0xFFFFu, df >> 16)) * (da > 0.0 && da < 100.0 ? da : 1.0);
            const float3 c = pass != 0 ? rdF3(pass + z12raysFrame.Load(Z12RAYS_EYE_OFF)) + (ro != 0xFFFFFFFFu ? rdF3(pass + ro) : 0) : 0;   // (z12raysCameraPos, defined below)
            const float3 cd = float3(distance(asfloat(a0.xyz), c), distance(asfloat(a1.xyz), c), distance(asfloat(a2.xyz), c));
            decalVis *= dot(1.0 - saturate((cd - f.y) / max(f.x - f.y, 1e-3)), float3(1 - bary.x - bary.y, bary.x, bary.y));
        }
    }
    float2 uv0 = f16tof32(uint2(r0.z & 0xFFFFu, r0.z >> 16)), uv1 = f16tof32(uint2(r0.w & 0xFFFFu, r0.w >> 16)), uv2 = f16tof32(uint2(r1 & 0xFFFFu, r1 >> 16));
    float2 uv = uv0 * (1 - bary.x - bary.y) + uv1 * bary.x + uv2 * bary.y;
    float2 uvB0 = uv0, uvB1 = uv1, uvB2 = uv2;
    uint nLayers = 1;
    if (layered) {
        const uint3 r3 = inst == 0 ? z12raysTriStatic.Load3(rb + 36) : z12raysTriDynamic.Load3(rb + 36);
        uvB0 = f16tof32(uint2(r3.x & 0xFFFFu, r3.x >> 16)); uvB1 = f16tof32(uint2(r3.y & 0xFFFFu, r3.y >> 16)); uvB2 = f16tof32(uint2(r3.z & 0xFFFFu, r3.z >> 16));
        nLayers = ((matRef == 0xFFFFFFFEu ? r0.y : (inst == 0 ? z12raysTriStatic.Load(rb + 32) : z12raysTriDynamic.Load(rb + 32))) & 3u) + 1;
    }
    const float2 uvB = uvB0 * (1 - bary.x - bary.y) + uvB1 * bary.x + uvB2 * bary.y;
    if (g_decalProbe == 1u) decalVis = 1.0;
    if (g_decalProbe == 2u) { s.albedo = (float3)decalVis; s.opacity = 1; return s; }
    if (g_decalProbe == 3u) { s.albedo = float3(frac(uv), 0); s.opacity = 1; return s; }
    float2 lod = float2(clamp(log2(max(t, 1.0)) - 1.0, 0.0, 12.0), 0.0);   // coarse distance mip
    float2 lodB = lod;   // (the second UV set's, layered materials)
    g_uvAniso = false; g_uv1Aniso = false;
    if (g_coneSpread > 0) {   // the ray cone's width here over the triangle's texel density (UV area per world area), widened at a slant
        const float2 e1 = uv1 - uv0, e2 = uv2 - uv0;
        const float3 E1 = asfloat(a1.xyz) - asfloat(a0.xyz), E2 = asfloat(a2.xyz) - asfloat(a0.xyz);
        const float uvArea = abs(e1.x * e2.y - e1.y * e2.x);
        const float worldArea = length(cross(E1, E2));
        const float W = g_coneW0 + g_coneSpread * t;
        const float w = W / max(abs(dot(n, rayDir)), 0.15);
        const float2 f1 = uvB1 - uvB0, f2 = uvB2 - uvB0;
        const float uvAreaB = abs(f1.x * f2.y - f1.y * f2.x);
        if (layered && uvAreaB > 0 && worldArea > 0) { lodB.y = max(w * sqrt(uvAreaB / worldArea), 1e-7); g_uv1LodY = lodB.y; }
        if (uvArea > 0 && worldArea > 0) {
            lod.y = max(w * sqrt(uvArea / worldArea), 1e-7);
            g_uvLodY = lod.y;
            if (layered && !(lodB.y > 0)) { lodB.y = lod.y; g_uv1LodY = lod.y; }
            // the footprint's axes in UV: a vector in the triangle's plane, a E1 + b E2, maps to a e1 + b e2. The short axis at
            // least the long one over rt_aniso: the full ratio (up to 6.7 at a slant) showed the asphalt's fine grain in the mirrors
            // as pixelated noise while driving; a road marking stays readable at a few times (1: one width, as before; debug bit
            // 20 too, A/B)
            const uint ratio = z12raysFrame.Load(Z12RAYS_ANISO);
            const float g11 = dot(E1, E1), g12 = dot(E1, E2), g22 = dot(E2, E2), gd = g11 * g22 - g12 * g12;
            if (gd > 1e-12 && ratio > 1u && g_anisoAllowed && (dbg & (1u << 20)) == 0) {
                float3 along = rayDir - n * dot(rayDir, n);
                along = dot(along, along) > 1e-8 ? normalize(along) : normalize(E1);
                const float3 across = cross(n, along);
                const float2 ab = float2(g22 * dot(along, E1) - g12 * dot(along, E2), g11 * dot(along, E2) - g12 * dot(along, E1)) / gd;
                const float2 cd = float2(g22 * dot(across, E1) - g12 * dot(across, E2), g11 * dot(across, E2) - g12 * dot(across, E1)) / gd;
                g_uvDx = (ab.x * e1 + ab.y * e2) * w;
                g_uvDy = (cd.x * e1 + cd.y * e2) * max(W, w / float(ratio));
                g_uvAniso = all(isfinite(float4(g_uvDx, g_uvDy)));
                if (layered && uvAreaB > 0) {   // (the same axes in the second set)
                    g_uv1Dx = (ab.x * f1 + ab.y * f2) * w;
                    g_uv1Dy = (cd.x * f1 + cd.y * f2) * max(W, w / float(ratio));
                    g_uv1Aniso = all(isfinite(float4(g_uv1Dx, g_uv1Dy)));
                }
            }
        }
    }
    // opacity maps (alpha-tested leaves, fences) at full detail for rays without a cone: averaged mips lose the coverage (a
    // leaf card's clear and opaque texels blend below the test value), and a canopy 30 m toward a low sun let it through
    const float2 lodAlpha = lod.y > 0 || (dbg & (1u << 24)) ? lod : float2(0, 0);   // (debug bit 24: the distance mip, A/B)
    if (cat == 4 && terrainHole(inst, prim, bary, rayDir)) { s.opacity = 0; return s; }   // (a terrain hole, or terrain met from below: see-through)
    if (matRef == 0xFFFFFFFDu || cat == 4 || matRef == 0xFFFFFFFFu) s.kind += matRef == 0xFFFFFFFDu && r2.z != 0 ? 2 : 3;
    else if (matRef == 0xFFFFFFFEu) s.kind += 1;
    if (matRef == 0xFFFFFFFDu && r2.z != 0) { s.albedo = saturate(z12raysTexSample(r2.z, uv, float2(max(lod.x - 4.0, 0.0), lod.y)).rgb); return s; }   // terrain base colour map
    if (cat == 4) { s.albedo = frameF4(Z12RAYS_TERRAIN_COL).rgb; return s; }
    if (matRef == 0xFFFFFFFFu) { s.albedo = frameF4(Z12RAYS_CLASSIC_COL).rgb; return s; }
    const bool classic = matRef == 0xFFFFFFFEu;   // material block snapshot; textures through the job's remap
    uint64_t mat = classic ? ((uint64_t(r2.y) << 32) | r2.x)
                 : (matRef & 1u) != 0 ? vk::RawBufferLoad<uint64_t>(frameAddr(Z12RAYS_CBV_TABLE) + uint64_t((matRef >> 1) & 8191u) * 8, 8) : arenaAddr(matRef);
    if (mat == 0) { s.albedo = frameF4(Z12RAYS_CLASSIC_COL).rgb; return s; }
    if (matV0) {   // defaultMatV0.hlsl processLayers, layer 0: MaterialUniforms_1_0 (160 B), MaterialLayerUniforms_1_0; colours in gamma space
        const uint64_t ly = mat + 160;
        const uint lf = rdU(ly + 104), uv0Used = rdU(ly + 316);
        if (lf & (1u << 20)) s.kind |= 8u;   // (vertex colour multiplies the diffuse colour: not known here)
        float4 dc = asfloat(uint4(rdU(ly), rdU(ly + 4), rdU(ly + 8), rdU(ly + 12)));
        if (vcolRec && (lf & (1u << 20))) dc.rgb *= unpackRGBA8(r0.y);   // vtxColorToBaseColor (gamma space here, like the rest)
        const float2 detUv = uv * float2(rdF(ly + 96), rdF(ly + 100));
        const float at = rdF(mat + 84);   // (alpha test: the diffuse map's alpha is the coverage, at full detail as lodAlpha)
        const float cut = decal || at > 0 ? 0.0 : 1.0;   // (a lost coverage map: a decal or a cut-out leaf drawn nowhere, not as a solid card)
        const float4 dm = (uv0Used & 1u) ? matTex(classic, r2.z, rdU(ly + 124), uv, at > 0 ? lodAlpha : lod, float4(0.5, 0.5, 0.5, cut)) : 1;   // (none: mid grey, gamma space)
        const float4 dd = (uv0Used & 2u) ? matTex(classic, r2.z, rdU(ly + 128), detUv, lod * float2(1, max(abs(rdF(ly + 96)), abs(rdF(ly + 100)))), 0.5) : 0.5;
        dc *= saturate(dm + (dd * 2 - 1));
        if ((uv0Used & 4u) && (lf & 2u) == 0) { const float4 ov = matTex(classic, r2.z, rdU(ly + 132), uv, lod, 0); dc.rgb = lerp(dc.rgb, ov.rgb, ov.a); }
        if (uv0Used & 64u) dc.a *= matTex(classic, r2.z, rdU(ly + 148), uv, lodAlpha, cut).r;
        if ((uv0Used & 256u) == 0 && (lf & (1u << 18))) dc *= unpackRGBA8x4(classic ? instColor : r2.x);   // instanceBaseColor
        if (decal && (rdU(mat + 80) & (1u << 5))) dc.a *= decalVis;   // (MaterialUniforms_1_0.flags: MaterialFlagVisibility)
        // alpha-tested; translucent version 0 materials count as opaque except where fully clear (road markings: decal layers
        // a few cm over the road, transparent between the paint; as solid layers they covered the road in their texture's white)
        s.opacity = decal ? decalOpacity(dc.a) : at > 0 ? (dc.a >= at ? 1.0 : 0.0) : (dc.a > 0.05 ? 1.0 : 0.0);
        if (at > 0) s.kind |= 16u;   // (alpha-tested: a grating, a fence, leaves)
        if (!full) return s;
        s.subsurface = saturate(rdF(mat + 12));   // (MaterialUniforms_1_0.subSurfaceParams.w: thin-surface translucency, leaves)
        s.roughness = saturate(rdF(ly + 108));
        s.metallic = 0; s.clearCoat = 0;
        if ((uv0Used & 8u) && (dbg & 3u) == 0 && (!classic || classicSlot(r2.z, rdU(ly + 136)) != 0)) {   // normal map
            const float str = rdF(ly + 112);
            const float3 nts = normalize(decodeNormalBng(matTex(classic, r2.z, rdU(ly + 136), uv, lod), lf) * float3(str, str, 1));
            float3 nw = perturbNormal(smoothN, asfloat(a0.xyz), asfloat(a1.xyz), asfloat(a2.xyz), uv0, uv1, uv2, nts);
            if (backFace) nw = -nw;
            if (dot(nw, n) > 0.01) s.normal = nw;
        }
        if (lf & (1u << 21)) { s.emissive = max(dc.rgb, 0); dc.rgb = 0; }   // emissive layer: its colour is the emission
        s.albedo = (dbg & 4u) ? float3(0.5, 0.5, 0.5) : toLinearColorBng(saturate(dc.rgb));
        return s;
    }
    uint64_t layer = mat + 80;   // MaterialUniforms_1_5 (80 B), then layer 0 (MaterialLayerUniforms_1_5, offsets as the game's SPIR-V)
    float3 baseColor = rdF3(layer);
    const float3 vcol = vcolRec ? toLinearColorBng(unpackRGBA8(r0.y)) : 1;   // (the vertex shader linearises vertex colours)
    // emissive (defaultMat.hlsl): factor, nits fallback / exposure-cancel flags (flags2 at 156), emissive map (texture 6)
    float3 emissive = max(rdF3(layer + 16), 0);
    const uint layerFlags = rdU(layer + 60);
    if (layerFlags & (1u << 20)) { s.kind |= 8u; baseColor *= vcol; }   // vtxColorToBaseColor
    const uint flags2 = rdU(layer + 156);
    const uint used = rdU(layer + 160);
    if (flags2 & 1u) emissive *= ep.fallback;                          // REMOVETHIS_emissiveNoNits
    if (flags2 & 2u) emissive /= max(ep.compressed, 1e-6);             // emissiveIgnoreExposure
    if (classic && g_decalProbe == 5u) {   // (debug probe: the opacity and colour maps at full detail here, the opacity map's size)
        const uint os = classicSlot(r2.z, rdU(layer + 72)), cs = classicSlot(r2.z, rdU(layer + 80));
        uint tw = 0, th = 0; if (os != 0) z12raysTex[NonUniformResourceIndex(min(os, 4095u))].GetDimensions(tw, th);
        s.opacity = (used & 1u) ? classicTex(os, uv, float2(0, 0), -1).r : -1;
        s.albedo = float3(cs != 0 ? dot(classicTex(cs, uv, float2(0, 0), 0).rgb, float3(0.2126, 0.7152, 0.0722)) : -1, tw, th);
        s.emissive = float3(used, os, cs); s.metallic = 0; s.roughness = decalVis;
        return s;
    }
    if (classic && g_decalProbe == 4u) {   // (debug probe: the material's own data: colour factor, opacity factor, used maps, map slots, layer flags)
        s.albedo = rdF3(layer); s.opacity = rdF(layer + 12);
        s.emissive = float3(used, classicSlot(r2.z, rdU(layer + 72)), classicSlot(r2.z, rdU(layer + 80)));
        s.metallic = asfloat(layerFlags); s.roughness = decalVis; s.coatRoughness = asfloat(instColor);
        return s;
    }
    if (g_decalProbe >= 4u) { s.albedo = -1; s.opacity = matV0 ? -2.0 : -3.0; s.emissive = 0; return s; }
    // one path for classic and bindless materials: textures through matTex (classic: the job's remap, a lost map its neutral
    // value; bindless: the game's array), instance colours from [8] (classic) or [5] (bindless; the palette's three too)
    // opacity: glass and translucent layers (factor), alpha-tested leaves/fences (opacity map against the material's test value)
    float opac = rdF(layer + 12);
    const float at0 = rdF(mat + 4);
    // (a lost opacity map: a decal or an alpha-tested surface drawn nowhere rather than as a solid card: a tyre mark a 3 m band)
    if (used & 1u) opac *= matTex(classic, r2.z, rdU(layer + 72), uv, lodAlpha, decal || at0 > 0 ? 0 : 1).r;
    if (decal && (rdU(mat) & (1u << 5))) opac *= decalVis;   // (MaterialFlagVisibility; road decals: classic)
    s.opacity = decal ? decalOpacity(opac) : at0 > 0 ? (opac >= at0 ? 1.0 : 0.0) : opac;
    if (at0 > 0) s.kind |= 16u;
    if (!full) return s;
    s.subsurface = (rdU(mat) & (1u << 7)) ? saturate(rdF(mat + 12)) : 0.0;   // (MaterialUniforms_1_5: MaterialFlagSubSurface, subSurfaceIntensity)
    // (a lost colour map: a neutral grey; the factor is mostly white where a map gives the colour, and white roads showed)
    {
        float3 bcm = (used & (1u << 2)) ? matTex(classic, r2.z, rdU(layer + 80), uv, lod, float4(0.2, 0.2, 0.2, 1)).rgb : 1;
        if (used & (1u << 7)) {   // the colour detail map (baseColorDetailTexIdx at +100, at uv x detailScale): the game adds it to the map
            const float2 ds = float2(rdF(layer + 64), rdF(layer + 68));
            bcm = colorDetail(bcm, matTex(classic, r2.z, rdU(layer + 100), uv * ds, lod * float2(1, max(abs(ds.x), abs(ds.y))), 0.5).rgb, rdF(layer + 136));
        }
        baseColor *= bcm;
    }
    if (used & (1u << 6)) emissive *= matTex(classic, r2.z, rdU(layer + 96), uv, lod, 1).rgb;
    // record [5..7]: instance colours 0..2 (or the vehicle part's), from the decode's frame
    const bool palette = !classic && (used & (1u << 9)) != 0;
    float4 paintData = 1;   // palette-driven roughness, metallic, clear coat, clear coat roughness (multipliers)
    if (palette) {   // shadergen.h.hlsl getColorPalette (no derivatives here: the alpha edge sharpening is skipped)
        float4 ps = bindlessSample(rdU(layer + 108), uv, lod);
        ps.rgb = ps.rgb / (ps.r + ps.g + ps.b + 1e-10);
        const float a = saturate(ps.a);
        ps.rgb *= a;
        const float3 pal = ps.r * toLinearColorBng(unpackRGBA8(r2.x)) + ps.g * toLinearColorBng(unpackRGBA8(r2.y))
                         + ps.b * toLinearColorBng(unpackRGBA8(r2.z)) + (1 - a);
        if (layerFlags & (1u << 24)) baseColor *= pal;   // paletteBaseColor
        if (layerFlags & (1u << 19)) emissive *= pal;    // instanceEmissive
        if ((layerFlags & (15u << 25)) && !layered) {    // paletteRoughness / Metallic / ClearCoat / ClearCoatRoughness (layered: [8..11] hold its UVs)
            const uint4 pd = inst == 0 ? z12raysTriStatic.Load4(rb + 32) : z12raysTriDynamic.Load4(rb + 32);
            const float4 idata = ps.r * unpackRGBA8x4(pd.x) + ps.g * unpackRGBA8x4(pd.y) + ps.b * unpackRGBA8x4(pd.z) + (1 - a) * unpackRGBA8x4(pd.w);
            paintData = float4((layerFlags & (1u << 25)) ? idata.x : 1, (layerFlags & (1u << 26)) ? idata.y : 1,
                               (layerFlags & (1u << 27)) ? idata.z : 1, (layerFlags & (1u << 28)) ? idata.w : 1);
        }
    } else {
        const uint ic = classic ? instColor : r2.x;
        if (layerFlags & (1u << 18)) baseColor *= unpackRGBA8(ic);   // instanceBaseColor (raw, as the game's)
        if (layerFlags & (1u << 19)) emissive *= unpackRGBA8(ic);    // instanceEmissive
    }
    // vtxColorToEmissive, else the vehicle part's emissive factor (lights on/off); classic: none ([1]'s low bits: a layer count)
    if (!classic) emissive *= vcolRec ? ((layerFlags & (1u << 23)) ? vcol : 1) : unpackRGBA8(r0.y);
    // specular inputs (defaultMat.hlsl: map .x times the factor, times the palette's where the material takes it)
    Z12raysLayerAcc la;
    la.metallic = rdF(layer + 32) * paintData.y; la.rough = rdF(layer + 28) * paintData.x; la.coat = rdF(layer + 40) * paintData.z;
    if (used & (1u << 3)) la.metallic *= matTex(classic, r2.z, rdU(layer + 84), uv, lod, 0).x;   // (none: not metallic)
    if (used & (1u << 4)) la.rough *= matTex(classic, r2.z, rdU(layer + 88), uv, lod, 1).x;
    if (used & (1u << 10)) la.coat *= matTex(classic, r2.z, rdU(layer + 112), uv, lod, 1).r;
    la.baseColor = baseColor; la.emissive = emissive; la.coatRough = rdF(layer + 44) * paintData.w;
    la.nts = float3(0, 0, 1); la.normalMap = false;
    const uint nIdx = rdU(layer + 76);
    if ((used & 2u) && (classic ? classicSlot(r2.z, nIdx) != 0 : nIdx < z12raysFrame.Load(Z12RAYS_TEX_COUNT))) {   // normal map (engine decode, normalMapStrength)
        const float str = rdF(layer + 52);
        la.nts = normalize(decodeNormalBng(matTex(classic, r2.z, nIdx, uv, lod), layerFlags) * float3(str, str, 1));
        la.normalMap = true;
    }
    if (nLayers > 1) {
        Z12raysLayerIn L;
        L.mat = mat; L.n = nLayers; L.classic = classic; L.texBase = r2.z; L.inst = inst; L.rb = rb;
        L.uvA = uv; L.uvB = uvB; L.lodX = lod.x; L.lodYA = lod.y; L.lodYB = lodB.y;
        la = z12raysBlendLayers(la, L, ep);
    }
    s.metallic = saturate(la.metallic); s.roughness = saturate(la.rough); s.clearCoat = saturate(la.coat);
    s.coatRoughness = clamp(la.coatRough, 0.03, 1.0);
    if (la.normalMap && (dbg & 3u) == 0) {   // (tangent frame from the first UV set, as the meshes' tangents)
        float3 nw = perturbNormal(smoothN, asfloat(a0.xyz), asfloat(a1.xyz), asfloat(a2.xyz), uv0, uv1, uv2, la.nts);
        if (backFace) nw = -nw;
        if (dot(nw, n) > 0.01) s.normal = nw;
    }
    s.albedo = (dbg & 4u) ? float3(0.5, 0.5, 0.5) : saturate(la.baseColor);   // (debug bit 2: a grey world)
    s.emissive = la.emissive;
    return s;
}

float3 evalSH9(uint64_t sh, float3 n) {   // ambientSH9 (float4 x 9, rgb): the engine's evalSHIrradiance (sh.h: its basis signs, cosine lobe)
    float3 c = rdF3(sh) * 0.886227
        - rdF3(sh + 16) * (1.023328 * n.y) + rdF3(sh + 32) * (1.023328 * n.z) - rdF3(sh + 48) * (1.023328 * n.x)
        + rdF3(sh + 64) * (0.858086 * n.x * n.y) - rdF3(sh + 80) * (0.858086 * n.y * n.z)
        + rdF3(sh + 96) * (0.247708 * (3 * n.z * n.z - 1)) - rdF3(sh + 112) * (0.858086 * n.x * n.z)
        + rdF3(sh + 128) * (0.429043 * (n.x * n.x - n.y * n.y));
    return max(c, 0);
}

// the game's diffuse ambient at a normal, in light-info units (lighting.hlsl calcDiffuseAmbient: the sky SH, or by ambient.a the
// up/down ambient colour; `ambient` follows the 9 SH vectors in the pass constants)
float3 gameAmbient(uint64_t pass, float3 n) {
    const uint64_t sh = pass + z12raysFrame.Load(Z12RAYS_SH_OFF);
    const float a = rdF(sh + 156);
    const float3 s = evalSH9(sh, n);
    if (a <= 1e-3) return s;
    const float3 up = rdF3(sh + 144);
    const float3 hemi = lerp(up * 0.5, up, clamp(n.z, -1.0, 1.0) * 0.5 + 0.5);
    return a >= 1 - 1e-3 ? hemi : lerp(s, hemi, a);
}

// how much of a pixel's specular is the game's cubemap rather than Z12RAYS's traced reflection (perceptual roughness), from the
// reflection pass's cut-off (GGX alpha): the game fades its screen-space reflection out over the last quarter of the
// perceptual range below the cut (applyReflections.cs: at most 0.1 wide) and traces nothing above it. Those pixels need the
// long-range sky occlusion in the AO term (it occludes the cubemap and the diffuse ambient); traced ones must not get it
// (the composite scales their reflection by it too, and the rays carry their own occlusion)
float cubeShare(float perceptualRoughness) {
    const float rmax = sqrt(max(asfloat(z12raysFrame.Load(Z12RAYS_SSSR_CUT)), 1e-8));
    const float x = saturate((rmax - perceptualRoughness) / max(min(0.1, rmax * 0.25), 1e-6));
    return 1.0 - x * x * (3.0 - 2.0 * x);
}

// octahedral unit vectors in [0, 1]^2
float2 z12raysOctEnc(float3 n) {
    n /= abs(n.x) + abs(n.y) + abs(n.z) + 1e-20;
    float2 p = n.xy;
    if (n.z < 0) p = (1 - abs(p.yx)) * float2(p.x >= 0 ? 1.0 : -1.0, p.y >= 0 ? 1.0 : -1.0);
    return p * 0.5 + 0.5;
}
float3 z12raysOctDec(float2 e) {
    const float2 p = e * 2 - 1;
    float3 n = float3(p, 1 - abs(p.x) - abs(p.y));
    const float t = saturate(-n.z);
    n.xy += float2(n.x >= 0 ? -t : t, n.y >= 0 ? -t : t);
    return normalize(n);
}
// the bounce light images: the open directions' mean (octahedral, 12 bits each) in the low mantissa bits of red and green
float3 giOpenDir(float4 v) { return z12raysOctDec(float2(asuint(v.r) & 0xFFFu, asuint(v.g) & 0xFFFu) / 4095.0); }

// the cloud shadow on the sun at a world position (shadowMapCommon.h sampleCloudCookieCommon: the cookie is placed around the
// main camera, uv = (camera-relative xy + snap bias) / (2 x half extent) + 0.5; outside it, or without one, no cloud)
float cloudTransmittance(uint64_t pass, float3 world) {
    const uint eo = z12raysFrame.Load(Z12RAYS_CLOUD_EXT);
    if (pass == 0 || eo == 0xFFFFFFFFu) return 1;
    const float half = rdF(pass + eo);
    if (!(half > 0)) return 1;
    const uint bo = z12raysFrame.Load(Z12RAYS_CLOUD_BIAS);
    const float2 bias = float2(rdF(pass + bo), rdF(pass + bo + 4));
    const uint ro = z12raysFrame.Load(Z12RAYS_REM_OFF);
    const float3 cam = rdF3(pass + z12raysFrame.Load(Z12RAYS_EYE_OFF)) + (ro != 0xFFFFFFFFu ? rdF3(pass + ro) : 0);
    const float2 uv = (world.xy - cam.xy + bias) / (2.0 * half) + 0.5;
    if (any(uv < 0) || any(uv > 1)) return 1;
    return saturate(z12raysTex[Z12RAYS_CLOUD_SLOT].SampleLevel(z12raysSampler, uv, 0).r);
}

// the sun as the game shades with it: its record in the forward light buffer (lighting.hlsl compute4Lights: colour x
// N.L x exposure, zero inverse radius, the light vector in inLightSpotDir), checked against the sun direction
bool engineSun(uint64_t pass, float3 toSun, out float3 col) {
    col = 0;
    const uint64_t lb = frameAddr(Z12RAYS_SUN_DATA);
    const uint io = z12raysFrame.Load(Z12RAYS_SUN_ID_OFF);
    if (pass == 0 || lb == 0 || io == 0xFFFFFFFFu) return false;
    const uint id = asuint(rdF(pass + io));
    if (id == 0 || (uint64_t(id) + 1) * 64 > uint64_t(z12raysFrame.Load(Z12RAYS_SUN_BYTES))) return false;
    const uint64_t rec = lb + uint64_t(id) * 64;
    const float invR2 = rdF(rec + 12);
    const float3 c = rdF3(rec + 16), dir = rdF3(rec + 32);
    const float dl = length(dir);
    if (invR2 != 0 || abs(dl - 1) > 0.02 || dot(dir / dl, toSun) > -0.98 || any(!isfinite(c)) || any(c < 0)) return false;
    col = c;
    return true;
}

float3 sunDirection(uint64_t pass) {   // the engine's sun direction (fog constants), else the PSSM light axis
    const uint so = z12raysFrame.Load(Z12RAYS_SUNDIR_OFF);
    if (so != 0xFFFFFFFFu) { float3 d = rdF3(pass + so); if (dot(d, d) > 0.5) return normalize(d.z < 0 ? -d : d); }
    uint64_t m = pass + z12raysFrame.Load(Z12RAYS_PSSM_OFF);
    float3 axis = normalize(float3(rdF(m + 8), rdF(m + 24), rdF(m + 40)));
    return axis.z < 0 ? -axis : axis;
}

// a vehicle triangle met from behind (the ray goes along its smooth vertex normal): the raster never shows these (vehicle
// meshes are single-sided, back faces culled), so a reflection ray from inside the cabin must not see the paint of the body
// shell around it, nor a mirror the inside of the car's rear panels; false for the world (category != 1) and meshes without normals
// a road decal (road markings, decal roads): the decode's category bit 6
bool triDecal(uint inst, uint prim) { return (((inst == 0 ? z12raysTriStatic.Load(prim * 48u + 4) : z12raysTriDynamic.Load(prim * 48u + 4)) >> 24) & 64u) != 0; }
uint triCategory(uint inst, uint prim) { return ((inst == 0 ? z12raysTriStatic.Load(prim * 48u + 4) : z12raysTriDynamic.Load(prim * 48u + 4)) >> 24) & 7u; }   // 1: vehicle part (also a parked car in the static scene)
// what a ray meets on the back of a vehicle triangle: the inside of a closed shell (trim panels, console, body). The raster
// never shows it, but it is no hole: a ray from the cabin that passed through it reached painted body panels hidden under
// the trim (orange reflections in brushed-metal trim, light leaking into the cabin). Dark, rough, unlit, facing the ray
void backsideSurface(inout Surface s, float3 rayDir) {
    s.albedo = 0.03; s.emissive = 0; s.metallic = 0; s.roughness = 1; s.clearCoat = 0; s.opacity = 1; s.subsurface = 0;
    s.geoNormal = dot(s.geoNormal, rayDir) > 0 ? -s.geoNormal : s.geoNormal;
    s.normal = s.geoNormal; s.smoothNormal = s.geoNormal;
}
bool vehicleBackFace(uint inst, uint prim, float2 bary, float3 rayDir) {
    const uint pb = prim * 48u;
    if (triCategory(inst, prim) != 1u) return false;
    const uint w0 = inst == 0 ? z12raysPosStatic.Load(pb + 12) : z12raysPosDynamic.Load(pb + 12);
    const uint w1 = inst == 0 ? z12raysPosStatic.Load(pb + 28) : z12raysPosDynamic.Load(pb + 28);
    const uint w2 = inst == 0 ? z12raysPosStatic.Load(pb + 44) : z12raysPosDynamic.Load(pb + 44);
    if (w0 == 0 || w1 == 0 || w2 == 0) return false;
    const float3 ns = unpackNormalR11G11B10(w0) * (1 - bary.x - bary.y) + unpackNormalR11G11B10(w1) * bary.x + unpackNormalR11G11B10(w2) * bary.y;
    return dot(ns, rayDir) > 0.05 * length(ns);
}

// a vehicle's glass (translucent, opacity below 0.5): light passes it into the cabin
bool vehicleGlass(uint inst, uint prim, float2 bary, float3 rayDir, float t) {
    if (triCategory(inst, prim) != 1u) return false;
    const EmissiveParams ep = (EmissiveParams)0;
    return hitSurface(inst, prim, bary, rayDir, t, ep, false).opacity < 0.5;
}

// a committed hit's scene and triangle: the static scene comes in pieces (TLAS instances with binding-table offset 0 and the
// piece's first triangle as custom index), the dynamic BLAS has offset 1 and custom index 0; inst 0 = static, 1 = dynamic,
// prim = the triangle in that scene's position / record buffers
#define Z12RAYS_HIT_INST(q) ((q).CommittedInstanceContributionToHitGroupIndex() != 0 ? 1u : 0u)
#define Z12RAYS_HIT_PRIM(q) ((q).CommittedPrimitiveIndex() + (q).CommittedInstanceID())
bool traceClosest(float3 o, float3 d, float tmin, float tmax, out float t, out uint inst, out uint prim, out float2 bary) {
    RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
    RayDesc r; r.Origin = o; r.Direction = d; r.TMin = tmin; r.TMax = tmax;
    q.TraceRayInline(z12raysScene, RAY_FLAG_NONE, 0xFF, r);
    q.Proceed();
    t = 0; inst = 0; prim = 0; bary = 0;
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return false;
    t = q.CommittedRayT(); inst = Z12RAYS_HIT_INST(q); prim = Z12RAYS_HIT_PRIM(q); bary = q.CommittedTriangleBarycentrics();
    return true;
}

// shadow ray at a hit (sun, lamps): the on-screen sun shadow's rules, so reflections and bounce light see the shadows the
// screen shows: terrain met from below or in a hole, clear alpha-tested texels and vehicle glass let light through, the
// static world's translucent surfaces block it (building windows are shells); still in layers after 6 see-through hits:
// blocked (foliage)
// the light-blocking rule shared by the sun, shadow and fog rays: vehicles let light through below opacity 0.5 (glass), the
// static world only where alpha-tested texels are clear or terrain has a hole
bool blocksLight(uint inst, uint prim, float2 bary, float3 d, float t, EmissiveParams ep) {
    if (inst == 0) {   // static scene: the decode's opacity class (record category bit 7: no texel of it lets light through), terrain
        const uint cb = z12raysTriStatic.Load(prim * 48u + 4) >> 24;
        if (cb & 128u) return true;
        if ((cb & 7u) == 4u) return !terrainHole(inst, prim, bary, d);   // (terrain: only its holes and its underside pass; no material read)
    }
    if (terrainHole(inst, prim, bary, d) || triDecal(inst, prim)) return false;   // (road markings: paint on the road, no shadow of their own)
    const float op = hitSurface(inst, prim, bary, d, t, ep, false).opacity;
    return triCategory(inst, prim) == 1u ? op >= 0.5 : op > 0.02;
}
#define Z12RAYS_CAND_INST(q) ((q).CandidateInstanceContributionToHitGroupIndex() != 0 ? 1u : 0u)
#define Z12RAYS_CAND_PRIM(q) ((q).CandidatePrimitiveIndex() + (q).CandidateInstanceID())

// a road decal stack at a reflection hit: the game draws its road decals in layers on one surface (asphalt, wear, patches,
// paint, markings), each blended by its coverage over the ones under it. A ray meets one layer of a stack lying at one depth,
// and stepping on from it passed the others (the road in the mirrors: the pale ground under it in patches, markings missing).
// The layers within 3 cm of height around the hit, in the game's order (record [10]: the module's place in the recorded
// order + 1, larger on top), narrow ones (bit 30: markings, lane lines, dashes, under 35 cm across) over the rest
// (in the recorded order the asphalt hid them), blended from the top down: their colour, the share left for what lies under them, the topmost covering
// layer (the surface's normal and roughness when they cover it whole), and how far along the ray the stack reaches (decals
// before that are its own)
struct DecalStack { float3 alb; float w; uint prim; float2 bary; float t; float end; };
float decalStackEnd(float3 dir, float t0) { return t0 + clamp(0.03 / max(abs(dir.z), 0.02), 0.01, 1.5); }
// the stack's layers, topmost first (at most 8; the count)
uint roadDecalLayers(float3 o, float3 dir, float t0, out uint lp[8], out float2 lb[8], out float lt[8], out uint lo[8]) {
    RayQuery<RAY_FLAG_FORCE_NON_OPAQUE> q;   // (every triangle in the window a candidate, none committed)
    RayDesc r; r.Origin = o; r.Direction = dir; r.TMin = max(t0 - 0.01, 0.0); r.TMax = decalStackEnd(dir, t0);
    q.TraceRayInline(z12raysScene, RAY_FLAG_NONE, 0xFF, r);
    uint n = 0;
    [unroll] for (uint z = 0; z < 8; z++) { lp[z] = 0; lb[z] = 0; lt[z] = 0; lo[z] = 0; }
    while (q.Proceed()) {
        if (Z12RAYS_CAND_INST(q) != 0) continue;
        const uint p = Z12RAYS_CAND_PRIM(q);
        if (!triDecal(0, p)) continue;
        const uint ord = z12raysTriStatic.Load(p * 48u + 40);   // (bit 30: narrow, the decode's, from the piece's texture mapping)
        const float tc = q.CandidateTriangleRayT();
        bool dup = false;   // (the same piece drawn in two views: one layer)
        [loop] for (uint k = 0; k < n; k++) if (lo[k] == ord && abs(lt[k] - tc) < 1e-4) dup = true;
        if (dup || (n == 8 && ord <= lo[7])) continue;
        uint i = min(n, 7u);   // topmost first; a full list drops its lowest
        [loop] while (i > 0 && lo[i - 1] < ord) { lp[i] = lp[i - 1]; lb[i] = lb[i - 1]; lt[i] = lt[i - 1]; lo[i] = lo[i - 1]; i--; }
        lp[i] = p; lb[i] = q.CandidateTriangleBarycentrics(); lt[i] = tc; lo[i] = ord;
        n = min(n + 1, 8u);
    }
    return n;
}
DecalStack roadDecalStack(float3 o, float3 dir, float t0, EmissiveParams ep) {
    DecalStack st; st.alb = 0; st.w = 1; st.prim = 0; st.bary = 0; st.t = t0; st.end = decalStackEnd(dir, t0);
    uint lp[8]; float2 lb[8]; float lt[8]; uint lo[8];
    const uint n = roadDecalLayers(o, dir, t0, lp, lb, lt, lo);
    bool top = false;
    [loop] for (uint k = 0; k < n && st.w > 0.02; k++) {
        g_decalBlend = true;
        const Surface s = hitSurface(0, lp[k], lb[k], dir, lt[k], ep, true);
        g_decalBlend = false;
        if (s.opacity <= 0.02) continue;
        if (!top) { top = true; st.prim = lp[k]; st.bary = lb[k]; st.t = lt[k]; }
        st.alb += st.w * s.opacity * s.albedo; st.w *= 1 - s.opacity;
    }
    return st;
}
// a see-through static surface the look-through loops met (opacity above 0 and below 1, not a road decal): an overlay lying
// on something a few cm behind it (rubber on a race track's racing line, dirt, a wet sheet on a road mesh) blends over that as
// a road decal layer does; with nothing that close behind it is a shell (a building window, no interior: seen through it was
// black) and stays the surface. Counted solid wherever its alpha passed 0, an overlay drew the track in the mirrors black,
// light only in the gaps around its markings
bool staticOverlay(float3 o, float3 dir, float t, float3 geoN) {
    const float reach = clamp(0.05 / max(abs(dot(dir, geoN)), 0.05), 0.02, 1.0);
    float t2; uint i2, p2; float2 b2;
    return traceClosest(o + dir * (t + 0.002), dir, 0.0, reach, t2, i2, p2, b2);
}

// shadow ray at a hit (sun, lamps): the on-screen sun shadow's rules, so reflections and bounce light see the shadows the
// screen shows. One traversal: every triangle the ray meets is tested (alpha texels, glass, terrain holes) and the first that
// blocks ends it; 8 see-through texels count as blocked (deep in foliage: no sparkles of light)
bool occludedSteps(float3 o, float3 d, float tmax) {   // (the earlier form: opaque any-hit steps, an opacity test per step)
    float tmin = 0.02;
    const EmissiveParams ep = (EmissiveParams)0;
    for (uint i = 0; i < 6; i++) {
        RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
        RayDesc r; r.Origin = o; r.Direction = d; r.TMin = tmin; r.TMax = tmax;
        q.TraceRayInline(z12raysScene, RAY_FLAG_NONE, 0xFF, r);
        q.Proceed();
        if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return false;
        const float t = q.CommittedRayT();
        if (blocksLight(Z12RAYS_HIT_INST(q), Z12RAYS_HIT_PRIM(q), q.CommittedTriangleBarycentrics(), d, t, ep)) return true;
        tmin = t + 0.005;
    }
    return true;
}
bool occluded(float3 o, float3 d, float tmax) {
    if (z12raysFrame.Load(Z12RAYS_DEBUG) & 4096u) return occludedSteps(o, d, tmax);   // (debug A/B)
    const EmissiveParams ep = (EmissiveParams)0;
    // (no opacity flag: the instances say. The static scene's opaque pieces (the decode's classification) end the ray in hardware;
    // only the see-through pieces' and the vehicles' triangles come here to be tested. Forcing every triangle through this test
    // cost 2.5-3 ms a frame in the reflections' and bounce light's shadow and sky rays)
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
    RayDesc r; r.Origin = o; r.Direction = d; r.TMin = 0.02; r.TMax = tmax;
    q.TraceRayInline(z12raysScene, RAY_FLAG_NONE, 0xFF, r);
    uint seeThrough = 0;
    while (q.Proceed()) {
        if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        if (g_dynSkipT > 0 && Z12RAYS_CAND_INST(q) != 0 && q.CandidateTriangleRayT() < g_dynSkipT) continue;
        if (blocksLight(Z12RAYS_CAND_INST(q), Z12RAYS_CAND_PRIM(q), q.CandidateTriangleBarycentrics(), d, q.CandidateTriangleRayT(), ep) || ++seeThrough >= 8)
            q.CommitNonOpaqueTriangleHit();
    }
    return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}

// which of this frame's camera constant buffers belongs to the view a screen pass shades: the one whose camera-relative
// worldToScreenPos0 takes the pass's own screen-to-camera-relative positions back to the same screen points. The most-drawn
// view is usually it, but not always: with the camera looking down at the road (a spinning car seen from above) another
// colour view drew more, its eye was taken for the screen's, every sun ray started metres off its pixel (under the road)
// and whole frames came out sunless, in bursts (a photosensitivity hazard). err: the best match's screen error (NDC)
uint64_t z12raysPassForView(float4x4 screenToCamRel, out float err, out uint idx) {
    err = 1e9; idx = 0xFFFFFFFFu;
    const uint w2s = z12raysFrame.Load(Z12RAYS_W2S_OFF), n = min(z12raysFrame.Load(Z12RAYS_PASS_NCAND), 4u);
    if (w2s == 0xFFFFFFFFu || n == 0) return frameAddr(Z12RAYS_PASS);
    const float2 tp[2] = { float2(0.31, -0.27), float2(-0.42, 0.18) };
    float3 wp[2];
    [unroll] for (uint k = 0; k < 2; k++) { const float4 h = mul(screenToCamRel, float4(tp[k], 0.5, 1)); wp[k] = h.xyz / h.w; }
    uint64_t best = 0;
    for (uint i = 0; i < n; i++) {
        const uint64_t a = frameAddr(Z12RAYS_PASS_CANDS + i * 8);
        if (a == 0) continue;
        float4 r0 = asfloat(uint4(rdU(a + w2s), rdU(a + w2s + 4), rdU(a + w2s + 8), rdU(a + w2s + 12)));
        float4 r1 = asfloat(uint4(rdU(a + w2s + 16), rdU(a + w2s + 20), rdU(a + w2s + 24), rdU(a + w2s + 28)));
        float4 r2 = asfloat(uint4(rdU(a + w2s + 32), rdU(a + w2s + 36), rdU(a + w2s + 40), rdU(a + w2s + 44)));
        float4 r3 = asfloat(uint4(rdU(a + w2s + 48), rdU(a + w2s + 52), rdU(a + w2s + 56), rdU(a + w2s + 60)));
        float e = 0, eT = 0;   // (both storage orders: the error of the right one is tiny)
        [unroll] for (uint k = 0; k < 2; k++) {
            const float4 p = float4(wp[k], 1);
            const float4 sr = float4(dot(r0, p), dot(r1, p), dot(r2, p), dot(r3, p));
            const float4 sc = r0 * p.x + r1 * p.y + r2 * p.z + r3 * p.w;
            e += abs(sr.w) > 1e-6 ? length(sr.xy / sr.w - tp[k]) : 1e9;
            eT += abs(sc.w) > 1e-6 ? length(sc.xy / sc.w - tp[k]) : 1e9;
        }
        e = min(e, eT);
        if (e < err) { err = e; best = a; idx = i; }
    }
    return best;
}

// the engine's local lights at a hit (cluster_shade.cs.hlsl / cluster_forward.h.hlsl): windowed inverse-square falloff,
// spot cone, colour x brightness x exposure (the lit buffer's units, no calibration); diffuse as the deferred composite
// (diffColor / pi), Cook-Torrance specular (GGX D x V x F), a clear-coat lobe on top. Lights that cast shadows in the
// engine get shadow rays: one to the strongest at this point, one to a light picked from the rest in proportion to its
// contribution (weighted reservoir), its visibility scaling their sum (unbiased; the denoiser averages it). Car mirrors have
// no denoiser, only TAA, which cannot average a reflection that moves: there g_locPicks independent picks, their mean.
// Lights without shadows in the engine have none here either.
uint pcgNext(inout uint st) { st = st * 747796405u + 2891336453u; uint w = ((st >> ((st >> 28u) + 4u)) ^ st) * 277803737u; return (w >> 22u) ^ w; }
// an engine light within r of p (this frame's selection: the 64 lights nearest the camera)? glowing surfaces next to one are
// its lamp (bulb, lens, headlight): the game lights the scene from the light itself
// where a lamp's shadow ray stops short of the lamp (its own fixture must not shadow it): world lamps the game shadow-maps
// keep what lies close to them (the game's map has it: a sign's lamp sits against the panel and gantry that hold most of its
// light in; skipping 1 m there flooded a tunnel's road, walls and cars green from two 45000-brightness sign lamps); a
// vehicle's lamps (ownerId set) and lamps without a game shadow (street lamps: the light inside a head up to ~1 m)
// min(1 m, half the distance): 15 cm for a car's lamps let its own headlight housing and nose shadow the beam (the
// headlights' pool on the road visibly dimmer at night)
float lampGap(float dist, bool shortGap) { return min(shortGap ? 0.15 : 1.0, 0.5 * dist); }
bool nearEngineLight(float3 p, float r) {
    const uint64_t list = frameAddr(Z12RAYS_LIGHT_LIST), sel = frameAddr(Z12RAYS_LIGHT_SEL);
    if (list == 0 || sel == 0) return false;
    const uint n = min(rdU(sel), 64u);
    for (uint k = 0; k < n; k++) {
        const float3 d = rdF3(list + uint64_t(rdU(sel + 16 + k * 4)) * 160) - p;
        if (dot(d, d) < r * r) return true;
    }
    return false;
}

float3 localLights(float3 P, float3 N, float3 geoN, float3 V, Surface s, float exposure, uint seed, out float3 diffOnly) {
    diffOnly = 0;
    const uint64_t list = frameAddr(Z12RAYS_LIGHT_LIST), sel = frameAddr(Z12RAYS_LIGHT_SEL);
    if (list == 0 || sel == 0) return 0;
    const uint n = min(rdU(sel), 64u);
    const float rough = max(0.02, s.roughness), a = rough * rough, a2 = a * a;
    const float ca = max(s.coatRoughness * s.coatRoughness, 0.03), ac2 = ca * ca;   // clear coat (its own roughness)
    const float nv = max(1e-5, dot(N, V));
    const float3 f0 = lerp(float3(0.04, 0.04, 0.04), s.albedo, s.metallic);
    const float f90 = saturate(max(max(f0.r, f0.g), f0.b) * 50);
    const float3 diffC = s.albedo * (1 - s.metallic) * (1.0 / 3.14159265);
    float3 sum = 0;
    float3 c0 = 0, d0 = 0, restSum = 0;   // strongest shadowed light; the rest's sum
    float t0 = 0, l0 = 0, restW = 0;
    float3 cr[4] = { (float3)0, (float3)0, (float3)0, (float3)0 }, dr[4] = { (float3)0, (float3)0, (float3)0, (float3)0 };   // the reservoirs' picks (g_locPicks of them)
    float tr[4] = { 0, 0, 0, 0 }, lr[4] = { 0, 0, 0, 0 };
    const uint picks = clamp(g_locPicks, 1u, 4u);
    uint rng = seed;
    for (uint k = 0; k < n; k++) {
        const uint64_t L = list + uint64_t(rdU(sel + 16 + k * 4)) * 160;
        const float3 toL = rdF3(L) - P;   // positionWS
        // (no nearer than the emitter's size or Z12RAYS_LOC_MIN_D: the engine's 1/d^2 is for its screen pixels, which are never
        // inside a lamp; a ray hit can be. The car's afterfire light sits in the tailpipe: the chrome tips' traced reflection
        // met the pipe a few cm from it and showed a white-blue or orange blob in each tip while driving, where the game's
        // cubemap shows the tip dark)
        const float dMin = max(max(rdF(L + 76), 0.0), asfloat(z12raysFrame.Load(Z12RAYS_LOC_MIN_D)));   // sourceRadius
        // a car's lamps on that car's own body next to them: none. The engine draws a lamp's glow with its emissive material;
        // its lights are for what the beam reaches. The rear of a car carries rows of them (a reverse-light strip is six
        // 150-unit spots 4 cm apart, the brake light five stacked), and a ray hit on the bumper or diffuser a few cm away (the
        // chrome tailpipe tips' traced reflection) took all of them at 1/d^2: blue-white and orange blobs in the tips
        if ((s.kind & 4u) != 0 && rdF(L + 92) != 0 && dot(toL, toL) < 0.09) continue;   // (ownerId: a vehicle's light; within 30 cm)
        const float d2 = max(dot(toL, toL), max(dMin * dMin, 1e-6));
        const float tt = d2 * rdF(L + 28);   // invRadiusSq
        if (tt >= 1) continue;               // (beyond the radius)
        const float dist = sqrt(d2);
        const float3 l = toL / dist;
        const float ndl = saturate(dot(N, l));
        if (ndl <= 0) continue;
        const float window = saturate(1 - tt * tt);
        float atten = window * window / d2;
        const float4 sp = rdF4(L + 48);      // spotCosOuter, spotInvFalloff, lightType, cookieIndex
        if (sp.z > 0.5) {
            const float cosAng = dot(-l, rdF3(L + 16));
            if (cosAng < sp.x) continue;
            atten *= saturate((cosAng - sp.x) * sp.y);
        }
        if (atten <= 0) continue;
        float4 col = rdF4(L + 32);           // colour, brightness
        const int cookie = int(sp.w);        // the beam pattern (headlights): tint, and attenuation by its brightest channel
        if (cookie >= 0 && cookie < 8 && (z12raysFrame.Load(Z12RAYS_COOKIES) & (1u << cookie)) != 0) {
            float2 cuv;   // worldToLightProj (column-major float4x4 at +96): spot = world -> light clip, point = rotation
            if (sp.z > 0.5) {
                const float4 pc = rdF4(L + 96) * P.x + rdF4(L + 112) * P.y + rdF4(L + 128) * P.z + rdF4(L + 144);
                cuv = pc.xy / pc.w * 0.5 + 0.5;
                cuv.y = 1 - cuv.y;
            } else cuv = (rdF3(L + 96) * -l.x + rdF3(L + 112) * -l.y + rdF3(L + 128) * -l.z).xy;
            const float3 tint = z12raysTex[Z12RAYS_COOKIE_SLOT + cookie].SampleLevel(z12raysSampler, saturate(cuv), 0).rgb;
            atten *= max(tint.r, max(tint.g, tint.b));
            col.rgb *= tint;
            if (atten <= 0) continue;
        }
        const float irr = ndl * atten * col.a * exposure;
        const float3 hv = normalize(l + V);
        const float nh = max(1e-5, dot(N, hv)), vh = max(1e-5, dot(V, hv));
        const float dd = nh * nh * (a2 - 1) + 1;
        const float D = min(a2 / (3.14159265 * dd * dd), 60.0);   // (capped like the sun's: no fireflies from small bright lamps)
        const float Vis = 0.5 / (ndl * sqrt(a2 + (1 - a2) * nv * nv) + nv * sqrt(a2 + (1 - a2) * ndl * ndl) + 1e-7);
        const float fw = pow(1 - vh, 5);
        const float3 F = f0 + (f90 - f0) * fw;
        float3 brdf = diffC + ((z12raysFrame.Load(Z12RAYS_DEBUG) & 16u) ? 0 : D * Vis * F);
        if (s.clearCoat > 0 && (z12raysFrame.Load(Z12RAYS_DEBUG) & 16u) == 0) {
            const float Fc = s.clearCoat * (0.04 + 0.96 * fw);
            const float ddc = nh * nh * (ac2 - 1) + 1;
            const float Dc = min(ac2 / (3.14159265 * ddc * ddc), 60.0);
            const float Vc = 0.5 / (ndl * sqrt(ac2 + (1 - ac2) * nv * nv) + nv * sqrt(ac2 + (1 - ac2) * ndl * ndl) + 1e-7);
            brdf = brdf * (1 - Fc) + Dc * Vc * Fc;
        }
        const float3 c = col.rgb * irr * brdf;
        sum += c;
        diffOnly += col.rgb * irr * diffC;   // (for the check; scaled by the shadowed fraction below)
        // the part a shadow removes: lights with a shadow map in the engine (its strength); with every light ray traced on
        // screen (rt_local_shadows 2), every light, fully
        const bool allShadowed = z12raysFrame.Load(Z12RAYS_LOCAL_SHADOW) == 2u;
        const float strength = allShadowed ? 1.0 : saturate(rdF(L + 88));   // shadowStrength (shadowViewCount at +72)
        if (strength > 0 && (allShadowed || rdF(L + 72) > 0)) {
            float3 sc = c * strength;                    // the part a shadow removes
            float lum = dot(sc, float3(0.2126, 0.7152, 0.0722));
            float3 sd = l; float st = max(dist - lampGap(dist, rdF(L + 72) > 0 && rdF(L + 92) == 0), 0.05);   // (the shadow ray's length: short of the lamp; +92 ownerId)
            if (lum <= 0) continue;
            if (lum > l0) {   // new strongest: the previous one joins the rest
                const float3 pc = c0, pd = d0; const float pt = t0, pl = l0;
                c0 = sc; d0 = sd; t0 = st; l0 = lum;
                sc = pc; sd = pd; st = pt; lum = pl;
            }
            if (lum > 0) {   // weighted reservoirs over the rest (independent picks: their mean has 1/picks the variance)
                restW += lum; restSum += sc;
                [unroll] for (uint j = 0; j < 4; j++)
                    if (j < picks && float(pcgNext(rng) >> 8) * (1.0 / 16777216.0) * restW < lum) { cr[j] = sc; dr[j] = sd; tr[j] = st; lr[j] = lum; }
            }
        }
    }
    // (stop short of the lamp: its own housing or the car's headlight glass must not shadow it; lampGap)
    if ((z12raysFrame.Load(Z12RAYS_DEBUG) & 8u) != 0) return sum;
    const float unshadowed = dot(sum, 1);
    // rays only where the light they can remove is visible (as on screen: 0.2 % of white after exposure); by day the car's
    // and the street's lamps add next to nothing, and every bounce and reflection hit paid two rays for them
    if (!g_locShadowRays) { sum = max(sum, 0); return sum; }
    if (l0 > 0.002 && occluded(P + geoN * 0.03, d0, t0)) sum -= c0;   // (ending short of the lamp, as on screen: lampGap)
    if (lr[0] > 0 && restW > 0.002) {
        sum -= restSum;
        float3 vis = 0;
        [unroll] for (uint j = 0; j < 4; j++)
            if (j < picks && lr[j] > 0 && !occluded(P + geoN * 0.03, dr[j], tr[j])) vis += cr[j] * (restW / lr[j]);
        sum += vis / float(picks);
    }
    sum = max(sum, 0);
    diffOnly *= unshadowed > 0 ? saturate(dot(sum, 1) / unshadowed) : 0;
    return sum;
}


// ---- world light cache: what the bounce pass measured at visible surfaces (bounce irradiance, long-range sky visibility),
// kept in a hashed grid of world cells (25 cm within ~12 m of the camera, doubling with every octave of distance; split by
// the geometric normal's main axis) so that ray hits anywhere, on screen or not, find the light already gathered there.
// Hits then carry bounced light (and, through the bounce rays, light bounced more than once) and real sky occlusion.
#define Z12RAYS_CACHE_N (1u << 20)
#define Z12RAYS_CACHE_STALE 900u   // frames an entry stays valid without a refresh (~15 s)
uint z12raysHash(uint a) { a ^= a >> 16; a *= 0x7feb352du; a ^= a >> 15; a *= 0x846ca68bu; a ^= a >> 16; return a; }
// a point of the unit square for a pixel and frame: each 3 x 3 pixel tile holds the 9 cells of a 3 x 3 grid once (in a
// scrambled order), so any 3 x 3 window of pixels averages a stratified 9-point estimate; a hashed point within the cell; the
// whole pattern shifted per frame (R2). Interleaved gradient noise, thresholded where samples straddle an edge (penumbrae),
// drew fine diagonal lines that TAA could not average while the camera moved
static const uint kZ12raysStrat3[9] = { 4, 0, 8, 2, 6, 1, 7, 3, 5 };
float2 z12raysStrat3(uint2 pix, uint frame) {
    const uint k = kZ12raysStrat3[(pix.x % 3u) + 3u * (pix.y % 3u)];
    const uint h = z12raysHash(pix.x * 0x8da6b343u ^ z12raysHash(pix.y * 0xd8163841u ^ frame * 0xcb1ab31fu));
    const float2 j = float2(float(h & 0xFFFFu), float(h >> 16)) * (1.0 / 65536.0);
    const float2 r2 = float2(uint2(frame * 3242174889u, frame * 2447445413u) >> 8) * (1.0 / 16777216.0);   // (R2 sequence, fixed point)
    return frac((float2(float(k % 3u), float(k / 3u)) + j) * (1.0 / 3.0) + r2);
}
// a cell's hash slot and key from its integer coordinates, level and normal axis
void cacheCellKey(int3 c, float lvl, uint nb, out uint slot, out uint key) {
    const uint h = z12raysHash(asuint(c.x) ^ z12raysHash(asuint(c.y) ^ z12raysHash(asuint(c.z) ^ z12raysHash(uint(lvl) * 8u + nb))));
    slot = h & (Z12RAYS_CACHE_N - 1u);
    key = z12raysHash(h ^ 0x9e3779b9u) | 1u;
}
void cacheCell(float3 P, float3 Ng, float dist, out uint slot, out uint key) {
    const float lvl = clamp(ceil(log2(max(dist * 0.02, 0.25) / 0.25)), 0.0, 10.0);
    const float cs = 0.25 * exp2(lvl);
    const int3 c = int3(floor(P / cs));
    const float3 a = abs(Ng);
    const uint nb = a.x > a.y && a.x > a.z ? (Ng.x > 0 ? 0u : 1u) : a.y > a.z ? (Ng.y > 0 ? 2u : 3u) : (Ng.z > 0 ? 4u : 5u);
    cacheCellKey(c, lvl, nb, slot, key);
}
float3 z12raysCameraPos() {
    const uint64_t pass = z12raysViewPass();
    if (pass == 0) return 0;
    const uint ro = z12raysFrame.Load(Z12RAYS_REM_OFF);
    return rdF3(pass + z12raysFrame.Load(Z12RAYS_EYE_OFF)) + (ro != 0xFFFFFFFFu ? rdF3(pass + ro) : 0);
}
// a cell's entry (linear probing over 4 slots): its bounce irradiance and sky visibility, if fresh
bool cacheProbe(uint slot, uint key, uint now, out float3 E, out float V) {
    E = 0; V = 1;
    [unroll] for (uint i = 0; i < 4; i++) {
        const uint o = ((slot + i) & (Z12RAYS_CACHE_N - 1u)) * 32u;
        const uint4 a = z12raysCache.Load4(o);   // key, frame, E.r, E.g
        if (a.x == key) {
            if (now - a.y > Z12RAYS_CACHE_STALE) return false;
            const uint2 b = z12raysCache.Load2(o + 16);
            E = float3(asfloat(a.z), asfloat(a.w), asfloat(b.x)); V = asfloat(b.y);
            return all(isfinite(E)) && all(E >= 0) && V >= 0 && V <= 1;
        }
        if (a.x == 0) return false;
    }
    return false;
}
bool cacheLookup(float3 P, float3 Ng, out float3 E, out float V) {
    E = 0; V = 1;
    if (z12raysFrame.Load(Z12RAYS_CACHE) == 0 || z12raysViewPass() == 0) return false;
    uint slot, key;
    cacheCell(P, Ng, length(P - z12raysCameraPos()), slot, key);
    return cacheProbe(slot, key, z12raysFrame.Load(Z12RAYS_FRAME_NO), E, V);
}
// the cache between cells, for reflections of large surfaces: the four cells around P in the surface's plane (same level and
// normal axis; P's own cell along the normal) weighted bilinearly. One cell's value is the noisy running average of the
// pixels that fed it: the road behind the car in a door mirror showed the cell grid as blotches ~25 cm across
bool cacheLookupSmoothAt(float3 P, float3 Ng, float lvl, out float3 E, out float V) {
    E = 0; V = 1;
    const float cs = 0.25 * exp2(lvl);
    const float3 a = abs(Ng);
    const uint nb = a.x > a.y && a.x > a.z ? (Ng.x > 0 ? 0u : 1u) : a.y > a.z ? (Ng.y > 0 ? 2u : 3u) : (Ng.z > 0 ? 4u : 5u);
    const float3 m = nb < 2u ? float3(1, 0, 0) : nb < 4u ? float3(0, 1, 0) : float3(0, 0, 1);   // (the normal axis: no blend across it)
    const float3 g = P / cs - 0.5;
    const int3 c0 = int3(lerp(floor(g), floor(P / cs), m));
    const float3 f = (g - floor(g)) * (1 - m);
    const uint now = z12raysFrame.Load(Z12RAYS_FRAME_NO);
    float3 eSum = 0; float vSum = 0, wSum = 0;
    [unroll] for (uint i = 0; i < 8; i++) {
        const int3 o = int3(i & 1u, (i >> 1) & 1u, i >> 2);
        const float w = (o.x ? f.x : 1 - f.x) * (o.y ? f.y : 1 - f.y) * (o.z ? f.z : 1 - f.z);
        if (w <= 0) continue;
        uint slot, key;
        cacheCellKey(c0 + o, lvl, nb, slot, key);
        float3 e; float v;
        if (cacheProbe(slot, key, now, e, v)) { eSum += w * e; vSum += w * v; wSum += w; }
    }
    if (wSum < 0.1) return false;
    E = eSum / wSum; V = vSum / wSum;
    return true;
}
// the cells are sized by the distance they were seen from (25 cm within 12.5 m of the camera, doubling with each doubling),
// so a spot first seen up close has none of its size: the road along a car's path, hidden by the car from the chase camera
// until it is uncovered behind it (or under the rear bumper), was only ever on screen 12.5 m+ ahead. Its lookups missed and
// the callers took open sky: in a tunnel the sky's blue ambient under and behind the moving car, a pale blue trail.
// Z12RAYS_SKY_FRESH: then the cells one and two sizes up (seen from farther), then one down (seen from nearer: reversing)
bool cacheLookupSmooth(float3 P, float3 Ng, out float3 E, out float V) {
    E = 0; V = 1;
    if (z12raysFrame.Load(Z12RAYS_CACHE) == 0 || z12raysViewPass() == 0) return false;
    const float dist = length(P - z12raysCameraPos());
    const float lvl = clamp(ceil(log2(max(dist * 0.02, 0.25) / 0.25)), 0.0, 10.0);   // (as cacheCell)
    if (cacheLookupSmoothAt(P, Ng, lvl, E, V)) return true;
    if (z12raysFrame.Load(Z12RAYS_SKY_FRESH) == 0) return false;
    // the other sizes: P's own cell only (one probe each). The four-cell blend at each of them made a miss 16 random reads of
    // the 32 MB table: 2 ms of the reflections at Chinatown night (a rescue for spots never seen at their size: coarse anyway)
    const uint now = z12raysFrame.Load(Z12RAYS_FRAME_NO);
    const float3 a = abs(Ng);
    const uint nb = a.x > a.y && a.x > a.z ? (Ng.x > 0 ? 0u : 1u) : a.y > a.z ? (Ng.y > 0 ? 2u : 3u) : (Ng.z > 0 ? 4u : 5u);
    const float lv[3] = { lvl + 1.0, lvl + 2.0, lvl - 1.0 };
    [unroll] for (uint k = 0; k < 3; k++) {
        if (lv[k] < 0.0 || lv[k] > 10.0) continue;
        uint slot, key;
        cacheCellKey(int3(floor(P / (0.25 * exp2(lv[k])))), lv[k], nb, slot, key);
        if (cacheProbe(slot, key, now, E, V)) return true;
    }
    E = 0; V = 1;
    return false;
}
void cacheInsert(float3 P, float3 Ng, float dist, float3 E, float V) {
    if (!all(isfinite(E)) || any(E < 0)) return;
    uint slot, key;
    cacheCell(P, Ng, dist, slot, key);
    const uint now = z12raysFrame.Load(Z12RAYS_FRAME_NO);
    [unroll] for (uint i = 0; i < 4; i++) {
        const uint o = ((slot + i) & (Z12RAYS_CACHE_N - 1u)) * 32u;
        const uint k = z12raysCache.Load(o);
        if (k == key) {   // (several pixels share a cell: a running average of their accumulated values)
            const uint4 a = z12raysCache.Load4(o);
            const uint2 b = z12raysCache.Load2(o + 16);
            const float w = now - a.y > 8u ? 1.0 : 0.25;   // (an entry not refreshed lately takes the new value whole)
            const float3 e = lerp(float3(asfloat(a.z), asfloat(a.w), asfloat(b.x)), E, w);
            z12raysCache.Store4(o, uint4(key, now, asuint(e.x), asuint(e.y)));
            z12raysCache.Store2(o + 16, uint2(asuint(e.z), asuint(lerp(asfloat(b.y), V, w))));
            return;
        }
        if (k == 0 || now - z12raysCache.Load(o + 4) > Z12RAYS_CACHE_STALE) {
            uint prev;
            z12raysCache.InterlockedCompareExchange(o, k, key, prev);
            if (prev == k) {
                z12raysCache.Store4(o, uint4(key, now, asuint(E.x), asuint(E.y)));
                z12raysCache.Store4(o + 16, uint4(asuint(E.z), asuint(V), 0u, 0u));   // (bytes 24-31: no sun record yet)
                return;
            }
        }
    }
}

// the sun's visibility at a bounce hit from the world light cache (bounce rays only: reflections keep exact shadow rays, so
// dappled light stays sharp in a mirror). Bytes 24-27 of the cell's entry: the visibility (low 16 bits, +1: 0 = none) and
// the frame it was last refreshed (high 16). Shadow rays only in warps where a record is missing or older than 32 frames,
// and in 1 warp in 8 (blended in at 1/4, so the cell's value is the average over its area and the recent frames). A cell no
// screen texel has filled yet (the canopy above the camera) is claimed with its bounce data marked stale (frame now -
// 1000: lookups ignore it until a texel fills it). In a forest the hits' shadow rays through the canopy were ~0.7 ms
float sunVisCached(float3 hitWorld, float3 geoN, float3 toSun, uint seed) {
    const float3 o0 = hitWorld + geoN * 0.03;
    if (z12raysFrame.Load(Z12RAYS_CACHE) == 0 || z12raysViewPass() == 0) return occluded(o0, toSun, 3000.0) ? 0.0 : 1.0;
    uint slot, key;
    cacheCell(hitWorld, geoN, length(hitWorld - z12raysCameraPos()), slot, key);
    const uint now = z12raysFrame.Load(Z12RAYS_FRAME_NO);
    uint o = 0xFFFFFFFFu, freeO = 0xFFFFFFFFu, freeK = 0;
    [unroll] for (uint i = 0; i < 4; i++) {
        const uint oo = ((slot + i) & (Z12RAYS_CACHE_N - 1u)) * 32u;
        const uint2 kf = z12raysCache.Load2(oo);
        if (kf.x == key) { o = oo; break; }
        if (freeO == 0xFFFFFFFFu && (kf.x == 0 || now - kf.y > Z12RAYS_CACHE_STALE)) { freeO = oo; freeK = kf.x; }
        if (kf.x == 0) break;
    }
    float v = -1;
    if (o != 0xFFFFFFFFu) {
        const uint w = z12raysCache.Load(o + 24);
        if ((w & 0xFFFFu) != 0 && ((now - (w >> 16)) & 0xFFFFu) <= 32u) v = float((w & 0xFFFFu) - 1u) / 65534.0;
    }
    // per warp, not per hit: a warp waits for a shadow ray if any of its lanes traces one, so the refresh is the warp's
    // (1 frame in 8, from its first lane's seed), and where any lane has no record all its lanes trace (the latency is paid)
    uint st = WaveReadLaneFirst(seed) ^ 0x5bd1e995u;
    if (!WaveActiveAnyTrue(v < 0) && (pcgNext(st) & 7u) != 0) return v;
    const float sv = occluded(o0, toSun, 3000.0) ? 0.0 : 1.0;
    const float nv = v < 0 ? sv : lerp(v, sv, 0.25);
    const uint rec = ((now & 0xFFFFu) << 16) | (uint(saturate(nv) * 65534.0 + 0.5) + 1u);
    if (o != 0xFFFFFFFFu) z12raysCache.Store(o + 24, rec);
    else if (freeO != 0xFFFFFFFFu) {
        uint prev;
        z12raysCache.InterlockedCompareExchange(freeO, freeK, key, prev);
        if (prev == freeK) { z12raysCache.Store(freeO + 4, now - 1000u); z12raysCache.Store2(freeO + 24, uint2(rec, 0u)); }
    }
    return nv;
}

// the game's environment BRDF fit (bng.hlsl environmentBRDFAprox): scale and bias on the specular colour
float2 z12raysEnvBRDF(float nv, float roughness) {
    const float4 r = roughness * float4(-1, -0.0275, -0.572, 0.022) + float4(1, 0.0425, 1.04, -0.04);
    const float a004 = min(r.x * r.x, exp2(-9.28 * nv)) * r.x + r.y;
    return float2(-1.04, 1.04) * a004 + r.zw;
}

// the radiance a hit surface sends back along -dir, in the lit buffer's units: the engine's sun (ray-traced shadow) and sky
// SH in the engine's units, its emission, its local lights (withLocal). Shared by the reflection and bounce-light rays.
struct HitShade { float3 sunTerm; float3 amb; float3 emis; float3 loc; float3 locDiff; float3 bounce; float3 model; };
// sky visibility at a hit, as the screen's long-range term: 2 fixed rays 50 deg off the normal (opposite azimuths from a hash
// of the position: stable, no flicker in reflections), 20 m; any hit within that blocks
// sky visibility at a hit: rays around its normal up to the bounce range (two at 50 degrees; more for a finer answer)
// directions from the caller's seed (per pixel and frame: the noise averages over frames under TAA and the reflection
// denoiser). They were hashed from the hit's 25 cm world cell: one fixed direction per cell, open or blocked, a checker
// on the road and diagonal bands across a car door in the ray-traced mirrors
static uint g_skyRays = 1;   // sky rays per uncached hit (the mirrors, without a denoiser of their own, take 4)
// lamps light a hit only while the sun is down (dim: Z12RAYS_SUN_DIM, as the sun's rays): smooth glass's reflection hits. By day a lamp's
// light is lost next to the sun's in a reflection of 4-15 %, and its loop over the lamp list (up to 64, records read from memory)
// was ~1.5 ms of the windscreen's ~3.7 from the driver's seat
static bool g_locNightOnly = false;
static float3 g_coatEnvOut = 0;   // shadeHit's clear-coat environment term as it went into h.model (lit units), and its weight
static float g_coatEnvW = 0;      // (a caller that traces the coat's reflection swaps the blurred sky for it)
float hitSkyVis(float3 P, float3 N, float3 Ng, uint seed, uint rays = 1) {
    const float range = min(clamp(asfloat(z12raysFrame.Load(Z12RAYS_GI_RANGE)), 1.0, 500.0), 20.0);   // (overhangs, tunnels: near; open-sky rays are the costly ones)
    const float sg = N.z >= 0 ? 1.0 : -1.0;
    const float aa = -1.0 / (sg + N.z), bb = N.x * N.y * aa;
    const float3 T = float3(1 + sg * N.x * N.x * aa, sg * bb, -sg * N.x), B = float3(bb, sg + N.y * N.y * aa, -N.y);
    uint st = seed * 0x9E3779B9u + 0x7F4A7C15u;
    const float phi0 = 6.28318531 * float(pcgNext(st) >> 8) * (1.0 / 16777216.0);
    const float u0 = float(pcgNext(st) >> 8) * (1.0 / 16777216.0);
    const float3 o = P + Ng * 0.05;
    float vis = 0;
    [loop] for (uint i = 0; i < rays; i++) {
        const float phi = phi0 + 6.28318531 * float(i) / float(rays);
        const float u = frac(u0 + float(i) * 0.61803399);
        const float2 cs = float2(sqrt(1 - u), sqrt(u));   // (cosine-weighted: cos, sin of the angle from the normal)
        float3 d = normalize(N * cs.x + (T * cos(phi) + B * sin(phi)) * cs.y);
        if (dot(d, Ng) < 0.05) d = normalize(d + Ng * (0.05 - dot(d, Ng)));
        vis += occluded(o, d, range) ? 0.0 : 1.0;   // (the shadow rays' rules: glass, clear texels and terrain holes let the sky in)
    }
    return vis / float(rays);
}

HitShade shadeHit(Surface s, float3 hitWorld, float3 dir, EmissiveParams ep, uint seed, bool withLocal, bool longSky = false, bool cachedSun = false) {
    uint64_t pass = z12raysViewPass();
    const EmissiveParams ep0 = ep;
    float3 sunTerm = 0, amb = 0, bounce = 0;
    bool sunUp = false;   // (the sun bright enough for its shadow rays)
    bool dayLit = false;   // (g_locNightOnly: the game's sun known to be up, and this hit sees it or the sky; lamps then add nothing visible.
                           // In a tunnel or a car park by day the lamps are its light; a sun the light buffer can't say leaves them on)
    if (pass != 0) {
        float3 toSun = sunDirection(pass);
        float ndl = saturate(dot(s.normal, toSun));
        // the sun's colour x exposure from the game's light buffer (moonlight at night); else its fog radiance, exposed
        float3 sunCol;
        const bool es = engineSun(pass, toSun, sunCol);
        if (es) sunCol *= ep0.exposure;
        else { const uint ro = z12raysFrame.Load(Z12RAYS_SUNRAD_OFF); sunCol = (ro != 0xFFFFFFFFu ? max(rdF3(pass + ro), 0) : 1) * ep0.exposure; }
        // (debug 1024: no sun shadow rays.) A sun too dim to matter (moonlight, Z12RAYS_SUN_DIM): unshadowed and no rays, as the
        // screen's sun mask has it. Its shadow rays at the reflection hits cost 1.4 ms at Chinatown night for next to no light
        sunUp = !(es && dot(sunCol, float3(0.2126, 0.7152, 0.0722)) < asfloat(z12raysFrame.Load(Z12RAYS_SUN_DIM)));
        const bool noSunRays = (z12raysFrame.Load(Z12RAYS_DEBUG) & 1024u) != 0 || !sunUp;
        float sunVis = 0;
        if (ndl > 0 && dot(s.geoNormal, toSun) > -0.05)
            sunVis = noSunRays ? 1.0 : (cachedSun && (s.kind & 4u) == 0) ? sunVisCached(hitWorld, s.geoNormal, toSun, seed) : (occluded(hitWorld + s.geoNormal * 0.03, toSun, 3000.0) ? 0.0 : 1.0);   // (bounce hits: the cell's cached value)
        if (sunVis > 0) sunVis *= cloudTransmittance(pass, hitWorld);   // (the game's cloud shadows)
        // metal/dielectric split, Schlick Fresnel with roughness, clear coat on top (car paint). Units: the
        // diffuse terms leave out 1/pi (absorbed by ks/ka), so the specular terms carry pi relative to them
        const float3 v = -dir;
        const float nv = max(dot(s.normal, v), 1e-3);
        const float fres = pow(1 - saturate(nv), 5);
        const float3 F0 = lerp(float3(0.04, 0.04, 0.04), s.albedo, s.metallic);
        const float3 F = F0 + (max(float3(1, 1, 1) * (1 - s.roughness), F0) - F0) * fres;
        const float Fc = s.clearCoat * (0.04 + 0.96 * fres);
        const float3 diffAlb = s.albedo * (1 - s.metallic) * (1 - F) * (1 - Fc);
        const uint64_t sh = pass + z12raysFrame.Load(Z12RAYS_SH_OFF);
        const float3 R = reflect(dir, s.normal);
        const float3 envR = evalSH9(sh, R);   // sky irradiance around the mirror direction: a blurred environment
        sunTerm = diffAlb * sunCol * (ndl * sunVis);
        // thin-surface translucency (leaves), as the game's sun pass (lighting/advanced/vectorLightP.hlsl): a back face of a
        // material with a subsurface intensity passes the sun through, a broad scatter plus a lobe toward the viewer. Without
        // it a canopy seen from below (and every bounce ray that meets one) was lit by sky alone: dark, and the road under it
        // got blue sky light and no green canopy light (Z12RAYS_FOLIAGE_SSS 0: off, for A/B)
        const float rawNdl = dot(s.normal, toSun);
        if (s.subsurface > 0 && rawNdl < 0 && z12raysFrame.Load(Z12RAYS_FOLIAGE_SSS) != 0) {
            const float wrap = saturate(-rawNdl);
            const float tr = max(saturate(wrap + 0.5) * 0.5, wrap * saturate(dot(dir, toSun)));
            float vis = noSunRays ? 1.0 : cachedSun ? sunVisCached(hitWorld, -s.geoNormal, toSun, seed) : (occluded(hitWorld - s.geoNormal * 0.03, toSun, 3000.0) ? 0.0 : 1.0);   // (from the leaf's sunward side)
            if (vis > 0) vis *= cloudTransmittance(pass, hitWorld);
            sunTerm += diffAlb * sunCol * (tr * vis * s.subsurface);
        }
        if (ndl > 0 && sunVis > 0) {   // GGX sun highlight (base layer + clear coat), clamped against fireflies
            const float3 hv = normalize(toSun + v);
            const float nh = saturate(dot(s.normal, hv));
            const float a = max(s.roughness * s.roughness, 0.03), a2 = a * a;
            const float dd = nh * nh * (a2 - 1) + 1;
            const float D = min(a2 / (3.14159265 * dd * dd), 60.0);
            const float ca = max(s.coatRoughness * s.coatRoughness, 0.03), ac = ca * ca, ddc = nh * nh * (ac - 1) + 1;
            const float Dc = min(ac / (3.14159265 * ddc * ddc), 60.0);
            {
                // the game's sun highlight (lighting.hlsl AL_CalcSpecular, vectorLightP): D x height-correlated Smith
                // visibility x Schlick on v.h (f90 from the reflectance). The old G ~ n.l over 4 n.v (n.v floored at 0.1)
                // overstated rough surfaces seen at a slant ~3x: the road in the door mirrors, ~1 m up looking back along
                // it, was near white in the sun where the game's own view of that asphalt is dark grey
                const float nl = max(ndl, 1e-5), nvs = max(dot(s.normal, v), 1e-5), vh = max(dot(v, hv), 1e-5);
                const float fw = pow(1 - vh, 5);
                const float Vis = 0.5 / (nl * sqrt(a2 + (1 - a2) * nvs * nvs) + nvs * sqrt(a2 + (1 - a2) * nl * nl) + 1e-7);
                const float Vc = 0.5 / (nl * sqrt(ac + (1 - ac) * nvs * nvs) + nvs * sqrt(ac + (1 - ac) * nl * nl) + 1e-7);
                const float3 Fs = F0 + (saturate(max(F0.r, max(F0.g, F0.b)) * 50.0) - F0) * fw;
                const float Fcs = s.clearCoat * (0.04 + 0.96 * fw);
                sunTerm += sunCol * (3.14159265 * ndl) * (Fs * D * Vis * (1 - Fcs) + Fcs * Dc * Vc);
            }
        }
        // environment reflection weighted as the game weights its image-based light (bng.hlsl environmentBRDFAprox: the
        // split-sum fit, base layer under the clear coat); Schlick with roughness overstated rough metal (car paint) ~1.5x
        const float2 abBase = z12raysEnvBRDF(nv, s.roughness), abCoat = z12raysEnvBRDF(nv, s.coatRoughness);
        const float coatEnv = s.clearCoat * (0.04 * abCoat.x + abCoat.y);
        const float3 baseEnv = F0 * abBase.x + abBase.y;
        amb = diffAlb * evalSH9(sh, s.normal) + (baseEnv * (1 - coatEnv) + coatEnv) * envR;
        float3 cE; float cV, skyF = 1;
        // a hit on moving geometry (a car) has no cache record (its cells stay put while it moves) and counted as open sky:
        // in a tunnel a bounce ray that met the car's body brought back the full sky light off its paint and clear coat, and
        // the road around and under the car glowed pale blue, a trail behind it as it drove. Its own sky rays (2) instead
        const bool dynSky = (s.kind & 4u) != 0 && z12raysFrame.Load(Z12RAYS_GI_DYN_SKY) != 0;
        if ((s.kind & 4u) == 0 && (g_cacheSmooth ? cacheLookupSmooth(hitWorld, s.geoNormal, cE, cV) : cacheLookup(hitWorld, s.geoNormal, cE, cV))) {   // (not on moving geometry: the cache's cells stay put)   // the light the bounce pass gathered here: sky occlusion + bounced light
            skyF = cV;
            bounce = diffAlb * cE * (1.0 / 3.14159265);
        } else if ((longSky || dynSky) && z12raysFrame.Load(Z12RAYS_SKY_VIS) != 0)   // how much sky the hit sees, glossy or rough: a painted panel under a
            skyF = hitSkyVis(hitWorld, s.normal, s.geoNormal, seed, dynSky ? max(g_skyRays, 2u) : g_skyRays);   // dashboard has almost none
        amb *= skyF;
        dayLit = es && sunUp && (sunVis > 0 || skyF > 0.25);
        g_coatEnvOut = coatEnv * envR * skyF * frameF4(Z12RAYS_KA).rgb;
        g_coatEnvW = coatEnv;
    }
    // emissive lands in the lit buffer as material.emissive * compressEmissiveExposure(lastFrameExposure) (permutations.h)
    const float3 emis = ep.valid ? s.emissive * ep.compressed : 0;
    float3 locDiff = 0;
    const float3 loc = withLocal && !(g_locNightOnly && dayLit) ? localLights(hitWorld, s.normal, s.geoNormal, -dir, s, ep.exposure, seed, locDiff) : 0;
    HitShade h;
    h.sunTerm = sunTerm; h.amb = amb; h.emis = emis; h.loc = loc; h.locDiff = locDiff; h.bounce = bounce;
    h.model = sunTerm * frameF4(Z12RAYS_KS).rgb + amb * frameF4(Z12RAYS_KA).rgb + emis + bounce;
    if ((z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 23)) && s.subsurface > 0) h.model = float3(s.subsurface * 4.0, 0, 0);   // (debug: ray hits on translucent leaves, red)   // (the sun carries the exposure, the sky SH has it; the bounce light is in the lit buffer's units)
    return h;
}
#endif
