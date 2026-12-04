// Z12RAYS ray-traced ambient occlusion for BeamNG: replaces the XeGTAO main pass (CSGTAOHigh: same bindings, same output).
// Built against the game's own shader sources, like the reflection kernel. The original pass is included with its entry
// renamed, so every resource declaration and helper is the game's; z12rays_ao_main traces occlusion rays through Z12RAYS's
// acceleration structure (the whole scene around the camera, cars at this frame's positions) instead of marching the
// half-resolution depth buffer, so occluders off screen, behind or under things count too. The game's denoise and
// temporal upsample passes and its composite (diffuse AO, directional specular visibility from the bent normal) are
// unchanged.
#define CSGTAOHigh z12rays_unused_gtao_main
#include "shaders/common/postFx/gtao/vaGTAO.hlsl"
#undef CSGTAOHigh

#include "z12rays_rt_common.hlsli"

#define Z12RAYS_AO_RADIUS    304   // float: occlusion radius (metres)
#define Z12RAYS_AO_RAYS      308   // uint: rays per pixel per frame
#define Z12RAYS_AO_ALPHA     312   // uint: 1 = rays pass through glass and alpha-tested surfaces (material reads at every hit)

// occlusion of one ray: 0 open, up to 1 for a hit at the surface (smooth falloff to the radius). Passed through:
// glass, translucent and alpha-tested surfaces (leaves, fences), as in the reflections, and the receiver's own surface
// as the scene has it (a road decal over terrain, a slightly different LOD: within `plane` of the receiver's plane and
// facing the same way)
// fast path: any hit outside the receiver's own plane occludes, by its distance (no material reads)
float rayOcclusionOpaque(float3 o, float3 d, float radius, float3 P, float3 Ng, float plane) {
    {   // anything within the radius at all (the common open case: one any-hit query)
        RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q0;
        RayDesc r0; r0.Origin = o; r0.Direction = d; r0.TMin = 0; r0.TMax = radius;
        q0.TraceRayInline(z12raysScene, RAY_FLAG_NONE, 0xFF, r0);
        q0.Proceed();
        if (q0.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return 0;
    }
    float tStart = 0;
    [loop] for (uint skip = 0; skip < 4; skip++) {   // (own-surface hits and vehicle windows to step past: nearest first, since the falloff
                                              // needs the nearest hit and a step past the first-found one skipped nearer ones)
        RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
        RayDesc r; r.Origin = o; r.Direction = d; r.TMin = tStart; r.TMax = radius;
        q.TraceRayInline(z12raysScene, RAY_FLAG_NONE, 0xFF, r);
        q.Proceed();
        if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return 0;
        float t = q.CommittedRayT();
        if (triDecal(Z12RAYS_HIT_INST(q), Z12RAYS_HIT_PRIM(q))) { tStart = t + 0.01; continue; }   // (road markings occlude nothing)
        if (triCategory(Z12RAYS_HIT_INST(q), Z12RAYS_HIT_PRIM(q)) == 1u) {   // a vehicle: the nearest hit, and through its windows
            float t2; uint i2, p2; float2 b2;
            if (!traceClosest(o, d, tStart, radius, t2, i2, p2, b2)) return 0;
            if (vehicleGlass(i2, p2, b2, d, t2)) { tStart = t2 + 0.01; continue; }
            t = t2;
        }
        const float3 hp = o + d * t;
        if (abs(dot(hp - P, Ng)) >= plane) { const float x = t / radius; return 1 - x * x; }
        tStart = t + 0.01;   // (the receiver's surface as the scene has it: look past it)
    }
    return 0;
}

// one traversal (rt_ao_alpha 2, A/B): every triangle the ray meets within the radius is tested as it is met (road
// markings, terrain holes and the receiver's own surface pass; otherwise a material read: half opaque or more blocks) and
// the traversal goes on for a nearer blocker; 8 see-through texels count as blocked. Measured SLOWER than the default
// closest-hit steps below (rt_ao_alpha 1: hardware closest-hit, a material read only at the hits): forest 3.42 -> 3.7-3.98
// ms, tunnel 1.98 -> 2.06 ms (a software test for every candidate triangle costs more than a few hardware searches)
float rayOcclusionOnePass(float3 o, float3 d, float radius, float3 P, float3 Ng, float plane) {
    const EmissiveParams ep = (EmissiveParams)0;
    RayQuery<RAY_FLAG_FORCE_NON_OPAQUE> q;
    RayDesc r; r.Origin = o; r.Direction = d; r.TMin = 0.0; r.TMax = radius;
    q.TraceRayInline(z12raysScene, RAY_FLAG_NONE, 0xFF, r);
    uint tests = 0;
    while (q.Proceed()) {
        if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        const uint inst = Z12RAYS_CAND_INST(q), prim = Z12RAYS_CAND_PRIM(q);
        const float t = q.CandidateTriangleRayT();
        if (triDecal(inst, prim)) continue;   // (road markings occlude nothing)
        if (abs(dot(o + d * t - P, Ng)) < plane) continue;   // (the receiver's surface as the scene has it)
        const float2 bary = q.CandidateTriangleBarycentrics();
        if (terrainHole(inst, prim, bary, d)) continue;
        if (++tests > 8 || hitSurface(inst, prim, bary, d, t, ep, false).opacity >= 0.5) q.CommitNonOpaqueTriangleHit();
    }
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return 0;
    const float x = q.CommittedRayT() / radius;
    return 1 - x * x;
}

float rayOcclusion(float3 o, float3 d, float radius, float3 P, float3 Ng, float plane) {
    const uint aoAlpha = z12raysFrame.Load(Z12RAYS_AO_ALPHA);
    if (aoAlpha == 0) return rayOcclusionOpaque(o, d, radius, P, Ng, plane);
    if (aoAlpha == 2) return rayOcclusionOnePass(o, d, radius, P, Ng, plane);
    float t; uint inst, prim; float2 bary;
    float tTotal = 0;
    const EmissiveParams ep = (EmissiveParams)0;
    [loop] for (uint skip = 0; skip < 4; skip++) {
        if (!traceClosest(o + d * tTotal, d, 0.0, radius - tTotal, t, inst, prim, bary)) return 0;
        tTotal += t;
        if (triDecal(inst, prim)) { tTotal += 0.002; if (tTotal >= radius) return 0; continue; }   // (road markings occlude nothing)
        const Surface s = hitSurface(inst, prim, bary, d, tTotal, ep, false);
        const float3 hp = o + d * tTotal;
        const bool own = (abs(dot(hp - P, Ng)) < plane && abs(dot(s.geoNormal, Ng)) > 0.95)
            || ((z12raysFrame.Load(Z12RAYS_DEBUG) & 128u) && (s.kind & 3u) >= 2u);   // (debug: terrain transparent)
        if (s.opacity >= 0.5 && !own) { const float x = tTotal / radius; return 1 - x * x; }
        tTotal += 0.002;
        if (tTotal >= radius) return 0;
    }
    return 0;
}

// the receiver's geometric normal from the depth buffer (the G-buffer normal is normal-mapped): per axis the
// neighbour on the side with the smaller depth step, so silhouettes don't bend it
float3 relPosition(int2 px, uint2 size) {
    const float2 uv = (float2(px) + 0.5) / float2(size);
    const float4 h = mul(g_screenToWorldPos0, float4(uv.x * 2.0 - 1.0, (1.0 - uv.y) * 2.0 - 1.0, g_fullResDepth.Load(int3(px, 0)), 1.0));
    return h.xyz / h.w;
}
float3 depthNormal(int2 px, uint2 size, float3 rel, float3 fallback) {
    const int2 mx = int2(size) - 1;
    const float3 l = relPosition(clamp(px - int2(1, 0), 0, mx), size), r = relPosition(clamp(px + int2(1, 0), 0, mx), size);
    const float3 u = relPosition(clamp(px - int2(0, 1), 0, mx), size), dn = relPosition(clamp(px + int2(0, 1), 0, mx), size);
    const float3 dx = dot(r - rel, r - rel) < dot(rel - l, rel - l) ? r - rel : rel - l;
    const float3 dy = dot(dn - rel, dn - rel) < dot(rel - u, rel - u) ? dn - rel : rel - u;
    float3 n = cross(dx, dy);
    if (dot(n, n) < 1e-12 || !all(isfinite(n))) return fallback;
    n = normalize(n);
    return dot(n, -rel) < 0 ? -n : n;   // toward the camera
}

// ---- the screen lane: an AO ray through the depth buffer first (rt_ao_screen). The rays are short (the AO radius): the
// depth buffer is already there, in cache, and holds exactly what was drawn (alpha-tested leaves as their texels, glass
// not at all, which the BVH path pays material reads for). 8 jittered steps along the ray: every step on screen and in
// front of the visible surface = the ray stayed in space the camera sees: open. A step behind the visible surface by less
// than an occluder's assumed thickness (and not the receiver's own plane) = a hit there. A step that leaves the screen or
// lies further behind a foreground object (what is behind it is not in the buffer) = unknown: the BVH ray answers.
// Measured (RTX 3090 Ti, 2 rays per half-res pixel, 50 cm): the lane answers 89 % of rays in a tunnel, 75 % in a forest,
// but 40 % / 64 % of warps still hold a BVH ray and pay both: the AO pass 1.86 -> 2.15 ms (tunnel), 3.4 -> 3.75 ms (forest),
// even with the 8 loads batched. The march alone is cheaper than the BVH ray (~0.8x / ~0.5x), but mixed warps pay both.
// The per-tile choice (rt_ao_screen 3: BVH only for 8 frames after a tile's fallback) did not win either: the rays change
// direction every frame, so nearly every tile soon has one fallback (4 % forest / 15 % tunnel of rays stayed on screen;
// AO pass 3.15 -> 3.23 ms forest, 2.83 -> 2.92 ms tunnel). Off by default (rt_ao_screen 0): on this hardware the BVH alone
// is the cheapest for 50 cm AO rays.
float4x4 z12raysInverse(float4x4 m) {   // (general 4 x 4 inverse by cofactors: the inverse of g_screenToWorldPos0 projects like relPosition)
    const float a00 = m[0][0], a01 = m[0][1], a02 = m[0][2], a03 = m[0][3];
    const float a10 = m[1][0], a11 = m[1][1], a12 = m[1][2], a13 = m[1][3];
    const float a20 = m[2][0], a21 = m[2][1], a22 = m[2][2], a23 = m[2][3];
    const float a30 = m[3][0], a31 = m[3][1], a32 = m[3][2], a33 = m[3][3];
    const float b00 = a00 * a11 - a01 * a10, b01 = a00 * a12 - a02 * a10, b02 = a00 * a13 - a03 * a10;
    const float b03 = a01 * a12 - a02 * a11, b04 = a01 * a13 - a03 * a11, b05 = a02 * a13 - a03 * a12;
    const float b06 = a20 * a31 - a21 * a30, b07 = a20 * a32 - a22 * a30, b08 = a20 * a33 - a23 * a30;
    const float b09 = a21 * a32 - a22 * a31, b10 = a21 * a33 - a23 * a31, b11 = a22 * a33 - a23 * a32;
    const float det = b00 * b11 - b01 * b10 + b02 * b09 + b03 * b08 - b04 * b07 + b05 * b06;
    const float id = abs(det) > 1e-30 ? 1.0 / det : 0.0;
    float4x4 r;
    r[0][0] = ( a11 * b11 - a12 * b10 + a13 * b09) * id; r[0][1] = (-a01 * b11 + a02 * b10 - a03 * b09) * id;
    r[0][2] = ( a31 * b05 - a32 * b04 + a33 * b03) * id; r[0][3] = (-a21 * b05 + a22 * b04 - a23 * b03) * id;
    r[1][0] = (-a10 * b11 + a12 * b08 - a13 * b07) * id; r[1][1] = ( a00 * b11 - a02 * b08 + a03 * b07) * id;
    r[1][2] = (-a30 * b05 + a32 * b02 - a33 * b01) * id; r[1][3] = ( a20 * b05 - a22 * b02 + a23 * b01) * id;
    r[2][0] = ( a10 * b10 - a11 * b08 + a13 * b06) * id; r[2][1] = (-a00 * b10 + a01 * b08 - a03 * b06) * id;
    r[2][2] = ( a30 * b04 - a31 * b02 + a33 * b00) * id; r[2][3] = (-a20 * b04 + a21 * b02 - a23 * b00) * id;
    r[3][0] = (-a10 * b09 + a11 * b07 - a12 * b06) * id; r[3][1] = ( a00 * b09 - a01 * b07 + a02 * b06) * id;
    r[3][2] = (-a30 * b03 + a31 * b01 - a32 * b00) * id; r[3][3] = ( a20 * b03 - a21 * b01 + a22 * b00) * id;
    return r;
}
// occlusion (1 - (t / r)^2 at the hit, 0 open), or -1: unknown (the BVH answers). The ray's clip position is linear in t
// (one matrix product per ray, 4 multiply-adds a step); depths compared as view depth (the game's linearization), the
// scene position read only where a step is behind the surface
float screenOcclusion(float3 o, float3 d, float radius, float3 P, float3 Ng, float plane, float4x4 w2s, uint2 size, float jitter, float3 cam) {
    const float thick = max(0.08, 0.3 * radius);   // (an occluder is taken to be at least this deep behind its visible face)
    const float3 oRel = o - cam, pRel = P - cam;   // (the depth buffer's positions are camera-relative)
    const float4 c0 = mul(w2s, float4(oRel, 1.0)), cd = mul(w2s, float4(d, 0.0));
    const float lm = g_GTAOConsts.DepthUnpackConsts.x, la = g_GTAOConsts.DepthUnpackConsts.y;
    // all 8 steps' depths fetched at once (independent loads: one memory latency, not 8 in a row), then decided in order
    int2 px[8]; float zs[8], nb[8]; bool on[8];
    [unroll] for (uint i = 0; i < 8; i++) {
        const float4 c = c0 + cd * (radius * (float(i) + jitter) / 8.0);
        const float iw = 1.0 / max(c.w, 1e-6);
        const float2 uv = float2(c.x * iw * 0.5 + 0.5, 0.5 - c.y * iw * 0.5);
        on[i] = c.w > 1e-6 && all(uv > 0.0) && all(uv < 1.0);
        px[i] = clamp(int2(uv * float2(size)), int2(0, 0), int2(size) - 1);
        zs[i] = lm / (la - c.z * iw);
        nb[i] = g_fullResDepth.Load(int3(px[i], 0));
    }
    [unroll] for (uint j = 0; j < 8; j++) {
        if (!on[j]) return -1.0;   // (leaves the screen)
        if (nb[j] <= 0.0) continue;   // (sky there: nothing in front; reversed depth)
        const float behind = zs[j] - lm / (la - nb[j]);
        if (behind <= 0.005 + zs[j] * 0.002) continue;   // (in front of the visible surface: space the camera sees)
        if (abs(dot(relPosition(px[j], size) - pRel, Ng)) < plane) continue;   // (the receiver's own surface, as the raster has it)
        if (behind < thick) { const float x = radius * (float(j) + jitter) / 8.0 / radius; return 1.0 - x * x; }
        return -1.0;   // (hidden behind a foreground object)
    }
    return 0.0;
}

// irradiance from one cosine-distributed direction: pi x the radiance of what the ray hits, as the reflections shade it,
// with the hit's sky light occluded like the game's own ambient (one ray around the hit's normal within the AO radius:
// a car's underside or a tunnel ceiling is not lit by the open sky). Misses add nothing (the game's ambient has the sky).
// the game's own lit pixel for a world point visible last frame (its scene history, reprojected with the GTAO pass's
// previous-frame matrix; the stored depth must match): exact lighting, every light, the game's AO, earlier bounces
bool litRadiance(float3 world, float3 cam, out float3 L) {
    L = 0;
    if (z12raysFrame.Load(Z12RAYS_LIT) == 0) return false;
    const float4 pc = mul(g_prevWorldToScreenPos0, float4(world - cam + g_currMinusPrevCamPos.xyz, 1.0));
    if (pc.w <= 0) return false;
    const float2 uv = (pc.xy / pc.w) * float2(0.5, -0.5) + 0.5;
    if (any(uv <= 0) || any(uv >= 1)) return false;
    uint dw, dh, lw, lh;
    z12raysLitDepth.GetDimensions(dw, dh);
    z12raysLitScene.GetDimensions(lw, lh);
    const float depth = z12raysLitDepth.Load(int3(uv * float2(dw, dh), 0));
    const float expected = pc.z / pc.w;
    if (depth <= 0 || abs(depth - expected) > max(abs(expected) * 0.02, 2e-5)) return false;   // (reversed depth: 0 = sky)
    L = z12raysLitScene.Load(int3(uv * float2(lw, lh), 0)).rgb;
    return all(isfinite(L)) && all(L >= 0);
}

static bool g_hitDyn = false;   // (the last bounceSample met a moving object: a car)
float3 bounceSample(float3 origin, float3 d, float range, uint seed, float2 xo, float3 cam, out float tHit) {
    float t; uint inst, prim; float2 bary;
    tHit = 0; g_hitDyn = false;
    if (!traceClosest(origin, d, 0.0, range, t, inst, prim, bary)) return 0;
    const EmissiveParams ep0 = (EmissiveParams)0;
    bool backside = false;
    [loop] for (uint skip = 0; skip < 4; skip++) {   // (terrain holes / from below, leaves' clear texels, glass: look through; the inside of a vehicle shell is opaque)
        if (vehicleBackFace(inst, prim, bary, d)) { backside = true; break; }
        if (!terrainHole(inst, prim, bary, d) && hitSurface(inst, prim, bary, d, t, ep0, false).opacity >= 0.5) break;
        if (!traceClosest(origin, d, t + 0.01, range, t, inst, prim, bary)) return 0;
    }
    tHit = t;
    g_hitDyn = inst != 0u;   // (the dynamic scene: vehicles)
    const EmissiveParams ep = emissiveParams();
    const float3 hp = origin + d * t;
    Surface hs = hitSurface(inst, prim, bary, d, t, ep, true);
    if (backside) backsideSurface(hs, d);
    // glowing surfaces (lamp bulbs, light lenses) are not light sources here: the game lights the scene from those lamps
    // with its own local lights, which the hits' shading has; counting their glow too lit walls by night that no lamp reaches
    const bool glows = dot(hs.emissive, float3(1, 1, 1)) > 1e-4;
    // ... unless no engine light is near it: lit windows, neon, signs and screens, brake lights light their surroundings here
    const bool emits = glows && z12raysFrame.Load(Z12RAYS_EMIS_GI) != 0 && !nearEngineLight(hp, 2.5);
    float3 lit;   // rough, non-metal, non-glowing surfaces seen last frame: the game's pixel (its view-dependent part is small there)
    if (!backside && !glows && hs.roughness > 0.35 && hs.metallic < 0.5 && hs.clearCoat < 0.3 && litRadiance(hp, cam, lit)) return 3.14159265 * lit;   // (a back side: the screen shows its lit front)
    // (longSky: where the world light cache has nothing for the hit, one sky ray of its own. Without it a missed hit was lit as
    // open sky: under a bridge, hits on the covered road in cached cells came out dark and those in empty cells sky-bright,
    // the underside's bounce light tiled into blobs that came and went with distance, as the cache's cells grow with it)
    const HitShade sh = shadeHit(hs, hp, d, ep, seed, true, z12raysFrame.Load(Z12RAYS_GI_MISS_SKY) != 0, z12raysFrame.Load(Z12RAYS_GI_SUN_CACHE) != 0);   // (the sun's visibility from the world cache; rt_gi_sun_cache 0: a shadow ray per hit)
    const float3 n = hs.normal, ng = hs.geoNormal;
    const float sg = n.z >= 0 ? 1.0 : -1.0;
    const float a = -1.0 / (sg + n.z), b = n.x * n.y * a;
    const float3 T = float3(1 + sg * n.x * n.x * a, sg * b, -sg * n.x), B = float3(b, sg + n.y * n.y * a, -n.y);
    const float r = sqrt(xo.x), phi = 6.28318531 * xo.y;
    float3 d2 = normalize(T * (r * cos(phi)) + B * (r * sin(phi)) + n * sqrt(max(1 - xo.x, 0.0)));
    if (dot(d2, ng) < 0.02) d2 = normalize(reflect(d2, ng) + ng * 0.02);
    const float radius = clamp(asfloat(z12raysFrame.Load(Z12RAYS_AO_RADIUS)), 0.25, 20.0);
    const float occ = rayOcclusionOpaque(hp + ng * (0.02 + t * 0.002), d2, radius, hp, ng, 0.05 + t * 0.004);
    return 3.14159265 * max(sh.model - (emits ? 0 : sh.emis) - sh.amb * frameF4(Z12RAYS_KA).rgb * occ + sh.loc, 0);   // (its glow only where it is a light source)
}

// the bounce light images (rgba32f): irradiance, and in alpha the view distance (half, high 16 bits) with the number of
// frames accumulated (low 16 bits)
float4 giPack(float3 E, float dist, uint age) { return float4(E, asfloat((f32tof16(dist) << 16) | min(age, 0xFFFFu))); }
// + the long-range sky visibility (0..1, 12 bits) in the low mantissa bits of blue (an irradiance error below 0.05 %)
float4 giPackV(float3 E, float V, float dist, uint age) { E.b = asfloat((asuint(max(E.b, 1e-20)) & ~0xFFFu) | uint(saturate(V) * 4095.0 + 0.5)); return giPack(E, dist, age); }
// + the mean direction of the rays that reach the open sky (giOpenDir) in red and green (normal floats: never flushed as denormals)
float4 giPackVN(float3 E, float V, float3 n, float dist, uint age) {
    const float2 o = saturate(z12raysOctEnc(n));
    E.r = asfloat((asuint(max(E.r, 1e-20)) & ~0xFFFu) | uint(o.x * 4095.0 + 0.5));
    E.g = asfloat((asuint(max(E.g, 1e-20)) & ~0xFFFu) | uint(o.y * 4095.0 + 0.5));
    return giPackV(E, V, dist, age);
}
float giV(float4 v) { return float(asuint(v.b) & 0xFFFu) / 4095.0; }
float giDist(float4 v) { return f16tof32(asuint(v.a) >> 16); }
uint giAge(float4 v) { return asuint(v.a) & 0xFFFFu; }

// one-bounce diffuse light at quarter resolution (one pixel per 4 x 4): a cosine-distributed ray from the surface, the
// radiance of what it hits as the reflections shade it (sun with its shadow, sky, local lights, emission), irradiance =
// pi x radiance; last frame's result reprojected by the camera motion carries ~16 frames. Sky rays add nothing: the
// game's own ambient (sky SH times the ray-traced AO) has them. cluster_shade adds it to the diffuse light info.
void bounceLight(uint2 pos, float2 resolution_out, uint depthWidth, uint depthHeight, uint64_t pass, uint eyeOff) {
    const uint gi = z12raysFrame.Load(Z12RAYS_GI);
    if ((gi & 1u) == 0 || pass == 0 || eyeOff == 0xFFFFFFFFu || (z12raysFrame.Load(Z12RAYS_VALID) & 3u) == 0) return;
    const float scale = max(round(float(depthWidth) / resolution_out.x), 1.0);   // full / AO resolution
    const uint div = z12raysFrame.Load(Z12RAYS_GI_DIV) == 2u ? 2u : 4u;                 // bounce light resolution: full / div
    const uint k = uint(max(float(div) / scale, 1.0));
    if (any((pos % k) != 0)) return;
    const uint2 g = pos / k;
    const uint2 giRes = uint2((depthWidth + div - 1) / div, (depthHeight + div - 1) / div);
    if (any(g >= giRes)) return;
    const uint cur = (gi >> 1) & 1u;
    const int2 fp = min(int2(g * div + div / 2), int2(depthWidth, depthHeight) - 1);
    const float ndcDepth = g_fullResDepth.Load(int3(fp, 0));
    if (ndcDepth == 0.0) { z12raysGI[cur][g] = giPackVN(0, 1, float3(0, 0, 1), 0, 0); return; }
    const uint2 size = uint2(depthWidth, depthHeight);
    const float3 rel = relPosition(fp, size);
    const uint remOff = z12raysFrame.Load(Z12RAYS_REM_OFF);
    const float3 cam = rdF3(pass + eyeOff) + (remOff != 0xFFFFFFFFu ? rdF3(pass + remOff) : 0);
    const float dist = length(rel);
    const float3 P = rel + cam;
    const float3 normalWS = decodeNormalXY(g_srcNormalmap.Load(int3(fp, 0)).xy);
    const float3 Ng = depthNormal(fp, size, rel, normalWS);
    const float3 N = dot(normalWS, Ng) > 0.05 ? normalWS : Ng;
    const float3 origin = P + Ng * (0.02 + dist * 0.002);
    const float sgn = N.z >= 0 ? 1.0 : -1.0;
    const float aa = -1.0 / (sgn + N.z), bb = N.x * N.y * aa;
    const float3 T = float3(1 + sgn * N.x * N.x * aa, sgn * bb, -sgn * N.x), B = float3(bb, sgn + N.y * N.y * aa, -N.y);
    const float2 bn = g_blueNoise.Load(int3(int2(g * 3 + 17) & 127, 0));
    const uint frame = z12raysFrame.Load(Z12RAYS_FRAME_NO);   // (Z12RAYS's counter: the game's noise index stops while the simulation is paused)
    const float2 xi = frac(bn + float2(float(frame * 3242174893u), float(frame * 2447445413u)) * (1.0 / 4294967296.0));
    // last frame's bounce light at this point (camera reprojection, as the game's AO history), matched by view distance
    float3 hist = 0;
    float hw = 0, ageW = 0, histV = 0;
    float3 histM = 0;   // (the open directions' mean, weighted by their share)
    bool still = false;   // the camera has not moved and this point's history sits exactly here: accumulate far longer
    // where it was: the camera's reprojection (exact for the static world), or where the game's velocity buffer (camera and
    // moving objects; checked: the same size as the depth, and on static surfaces the camera's reprojection to 0.01 px)
    // disagrees with it by more than a texel, the buffer's (the car in a chase view, the cabin from the seat). Which texels
    // hold it: those whose stored view distance is the distance this point had from last frame's camera (static) or has
    // now (moving with the camera), within what a plane at this point's orientation spans between them. The current distance
    // alone dropped the history wherever the camera moves fast toward or away from a point (an orbit around the car, the road
    // ahead while driving), and the old fallback (the same texel when the distance matched) then took another road point at
    // that distance: the bounce light was dragged around with the camera (white arcs circling the car)
    const bool velOk = z12raysFrame.Load(Z12RAYS_VEL) != 0;
    bool seeded = false;
    bool movingObj = false;   // (a car on the move: its bounce light neither seeds from nor goes into the world light cache, whose
                              // cells stay where they are: at 200 km/h the car left stale cells behind every frame and the
                              // road under it read them back as reddish blotches)
    // (w 1: the engine's cut: a camera switch, a respawn. The history was dropped there, so every switch started the bounce light
    // from nothing (grainy for a second or more). The world has not changed: the same surface seen from the new camera keeps
    // its history, the distance / plane tests below still reject what is not the same surface (a teleport fails them). On
    // a cut only the camera's reprojection, no velocities (the game's are not valid across it). Z12RAYS_GI_CUT_KEEP 0: dropped)
    const bool camCut = g_currMinusPrevCamPos.w > 0.5;
    if (!camCut || z12raysFrame.Load(Z12RAYS_GI_CUT_KEEP) != 0) {
        const float3 relPrev = rel + g_currMinusPrevCamPos.xyz;   // (this point from last frame's camera, if static)
        const float4 pc = mul(g_prevWorldToScreenPos0, float4(relPrev, 1.0));
        const float2 cuv = (float2(fp) + 0.5) / float2(depthWidth, depthHeight);
        float2 puv = pc.w > 0 ? (pc.xy / pc.w) * float2(0.5, -0.5) + 0.5 : float2(-1, -1);
        float dExp = length(relPrev);
        if (velOk && !camCut) {
            uint vw, vh;
            z12raysTex[Z12RAYS_VEL_SLOT].GetDimensions(vw, vh);
            const float2 vel = z12raysTex[Z12RAYS_VEL_SLOT].Load(int3(min(uint2(cuv * float2(vw, vh)), uint2(vw - 1, vh - 1)), 0)).xy;
            const float2 vuv = cuv + vel;
            if (all(isfinite(vuv)) && (pc.w <= 0 || length((vuv - puv) * float2(giRes)) > 1.0)) { puv = vuv; dExp = dist; movingObj = true; }
        }
        // the view distance a plane through this point (its geometric normal) changes by from one texel to the next: on a road
        // at a grazing angle far more than the 2 % allowed for the point itself
        float slope = 0;
        {
            const float rn = dot(rel, Ng);
            [unroll] for (uint ax = 0; ax < 2; ax++) {
                const float2 u2 = cuv + (ax == 0 ? float2(float(div) / float(depthWidth), 0) : float2(0, float(div) / float(depthHeight)));
                const float4 h2 = mul(g_screenToWorldPos0, float4(u2.x * 2.0 - 1.0, (1.0 - u2.y) * 2.0 - 1.0, ndcDepth, 1.0));
                const float3 d2 = normalize(h2.xyz / h2.w);
                const float dn = dot(d2, Ng);
                slope = max(slope, dn * rn > 1e-6 ? abs(rn / dn - dist) : dist);
            }
            slope = min(slope, 0.5 * dist);
        }
        if (all(puv > -0.5)) {
            // (near-still counts: a parked car's camera sways a few mm with the engine running, a cockpit camera with the road;
            // the 0.1 mm / 0.05 texel test never passed there and the 16-frame window left the bounce light blotchy "even
            // standing still". 2 cm and a quarter texel: its history is still this point's)
            still = all(abs(g_currMinusPrevCamPos.xyz) < 0.02) && all(abs(puv - cuv) * float2(giRes) < 0.25);
            const float2 gp = puv * float2(giRes) - 0.5 - 0.5 / float(div);   // (fp is the texel's centre pixel; its centre lies half a full-resolution pixel past the texel's: without this every frame blended 23 % of the history in from the lower-right neighbours)
            // reprojected into its own texel (a still or slow camera; the projection's sub-pixel jitter moves it a little every
            // frame): that texel's history alone. Bilinear blending there mixed a share of the neighbours in every frame, a
            // steady blur that drained the bounce light's peaks (beside a sunlit car: half of the reference). If that texel
            // holds another surface, the four around the point
            const bool own = all(abs(gp - float2(g)) < 0.5);
            for (uint pass2 = own ? 0u : 1u; pass2 < 2u && hw <= 0.05; pass2++) {
                const int2 g0 = pass2 == 0 ? int2(g) : int2(floor(gp));
                const float2 f = pass2 == 0 ? float2(0, 0) : gp - float2(g0);
                [unroll] for (int j = 0; j < 4; j++) {
                    const int2 q = g0 + int2(j & 1, j >> 1);
                    if (any(q < 0) || any(q >= int2(giRes))) continue;
                    const float4 v = z12raysGI[cur ^ 1u][q];
                    const float tol = 0.02 * dExp + 0.03 + slope * (length(float2(q) - gp) + 0.5);
                    const float dv = giDist(v);
                    const float w = ((j & 1) ? f.x : 1 - f.x) * ((j >> 1) ? f.y : 1 - f.y) * (giAge(v) > 0 && (abs(dv - dExp) < tol || abs(dv - dist) < tol) ? 1.0 : 0.0);
                    hist += v.rgb * w; hw += w; ageW += float(giAge(v)) * w; histV += giV(v) * w; histM += giOpenDir(v) * (giV(v) * w);
                }
                if (hw <= 0.05) { hist = 0; hw = 0; ageW = 0; histV = 0; histM = 0; }
            }
        }
        if (hw <= 0.05 && !velOk) {   // (no velocity buffer: something moving with the camera (the cabin from the driver's seat, the car
                                      // in a chase view) stays at its screen position; same surface = same view distance)
            const float4 v = z12raysGI[cur ^ 1u][g];
            if (giAge(v) > 0 && abs(giDist(v) - dist) < 0.01 * dist + 0.02) { hist = v.rgb; hw = 1; ageW = float(giAge(v)); histV = giV(v); histM = giOpenDir(v) * giV(v); }
        }
    }
    // newly revealed (no history): the world light cache's value here (what this spot measured while it was on screen, or what
    // neighbouring pixels in the same 25 cm cells measure now) as a 2-frame history, instead of a fresh 2-ray estimate under
    // a fixed cap (noisy, and dark blotches where the cap cut it)
    if (hw <= 0.05 && !movingObj && (z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 24)) == 0) {   // (debug bit 24: no seeding; a moving car: no stale cells)
        float3 cE; float cV;
        // (the seed counts as Z12RAYS_GI_SEED_AGE frames: it is the cell's settled average; at 2 the first noisy rays outweighed it
        // at once and a fresh area was grainy anyway)
        if (cacheLookupSmooth(P, Ng, cE, cV)) { hist = cE; hw = 1; ageW = max(asfloat(z12raysFrame.Load(Z12RAYS_GI_SEED_AGE)), 1.0); histV = cV; histM = N * cV; seeded = true; still = false; }
    }
    // the ray budget follows time, not frames: above rt_gi_rate fps only a share of the texels trace this frame, in turn
    // (the texel's slot in its 2 x 2 block, the block's order shuffled; each slot traced in ceil(4 x share) of 4 frames).
    // The others carry their history, reprojected as above (the camera, the velocity buffer: the light stays on its
    // surfaces); a texel with no history, a cache seed or fewer than 8 frames always traces. Bounce light is the same from
    // every view: what changes it is the light and the scene, not the frame rate, and each new sample still weighs 1/age
    const float share = asfloat(z12raysFrame.Load(Z12RAYS_GI_SHARE));
    if (share > 0 && share < 0.999 && hw > 0.05 && !seeded && ageW / hw >= 8) {
        const uint slots = clamp(uint(ceil(share * 4.0)), 1u, 4u);
        const uint slot = (((g.x & 1u) | ((g.y & 1u) << 1)) + (z12raysHash((g.x >> 1) * 7919u + (g.y >> 1) * 104729u) & 3u)) & 3u;
        if (((slot - frame * slots) & 3u) >= slots) {
            const float3 h = hist / hw;
            z12raysGI[cur][g] = giPackVN(all(isfinite(h)) ? h : 0, histV / hw, dot(histM, histM) > 1e-10 ? normalize(histM) : N, dist, uint(ageW / hw + 0.5));
            return;
        }
    }
    const float range = clamp(asfloat(z12raysFrame.Load(Z12RAYS_GI_RANGE)), 1.0, 500.0);
    // rays by the history's age (Z12RAYS_GI_YOUNG): 4x for its first 4 frames (nothing carried over, a cache seed, a cut, a load),
    // 2x up to 16, then the base. A young spot's noise is what shows after a load, a teleport or a camera switch; settled
    // spots, almost all of a frame while driving, cost nothing more. (Off: 2x only where nothing carries over)
    const float ageY = hw > 0.05 ? ageW / hw : 0.0;
    const uint mult = z12raysFrame.Load(Z12RAYS_GI_YOUNG) != 0 ? (ageY < 4.0 ? 4u : ageY < 16.0 ? 2u : 1u) : (hw > 0.05 ? 1u : 2u);
    const uint nr = min(clamp(z12raysFrame.Load(Z12RAYS_GI_RAYS), 1u, 4u) * mult, 8u);
    float3 E = 0;
    float t = 0;
    float3 d = N;
    bool dynNear = false;   // (a ray met a car: this spot's light follows something that moves, Z12RAYS_GI_DYN_FAST)
    float3 M = 0;  // the open rays' directions (summed): the sky light's direction (own lighting)
    float Vw = 0;  // (the rays' weight in V: directions a near hit leaves to the AO term carry none)
    float V = 0;   // long-range sky visibility: rays that reach the open sky within the bounce range (hits within the AO radius
                   // count as open as far as the AO pass occludes them; beyond it, a hit means bounce light from there, not sky)
    const float aoR = clamp(asfloat(z12raysFrame.Load(Z12RAYS_AO_RADIUS)), 0.25, 20.0);
    // rays: a walk through a 256-direction cosine spiral (stratified radius, golden-angle steps), nr steps per frame from a
    // per-pixel start and rotation: every pixel covers the whole lobe in 256 / nr frames, neighbours decorrelated
    const uint k0 = uint(bn.x * 256.0) + frame * nr;
    for (uint ri = 0; ri < nr; ri++) {
        const uint kk = (k0 + ri * (256u / nr)) & 255u;   // (this frame's rays spread over the spiral)
        const float2 u = float2((float(kk) + 0.5) / 256.0, frac(float(kk) * 0.61803399 + bn.y));
        const float r = sqrt(u.x), phi = 6.28318531 * u.y;
        float3 dr = normalize(T * (r * cos(phi)) + B * (r * sin(phi)) + N * sqrt(max(1 - u.x, 0.0)));
        if (dot(dr, Ng) < 0.02) dr = normalize(reflect(dr, Ng) + Ng * 0.02);
        float tr;
        E += bounceSample(origin, dr, range, (g.x * 1973u + g.y * 9277u + frame * 26699u + ri * 7907u) | 1u,
                          frac(xi + float2(0.5698403, 0.7548777) + float(ri) * float2(0.3247, 0.1793)), cam, tr);
        dynNear = dynNear || g_hitDyn;
        if (ri == 0) { t = tr; d = dr; }
        // long-range sky visibility: the share of open directions among those this frame's rays say something about. A miss is
        // open, a hit beyond the AO radius closed; a hit within it is the AO term's: that falloff 1 - (t / r)^2 (a hit at the
        // surface fully, one near the radius hardly: a blocker 30-50 cm away, missed by both, lit a cabin's trim with the open
        // sky's cubemap) of the direction is left out here (what lies past the blocker is unknown), the rest counts closed.
        // That share counted as open before, whatever lay beyond: in a tunnel the rays from the road that meet the car's body
        // made a ring of open sky around the car (its sky light a white halo, smeared into a cloud behind the car in a fast
        // orbit, and no firefly cap there: the cap's sun floor follows this visibility). (Continuing those rays past the AO
        // radius instead went through the ground under a near hit and found open sky below it: a white rim on the car's sills)
        const float x = tr / aoR;
        const float open = tr <= 0 ? 1.0 : 0.0;
        Vw += tr > 0 && x < 1 ? x * x : 1.0;
        V += open;
        M += dr * open;
    }
    E /= float(nr);
    const float vInfo = Vw / float(nr);   // (how much this frame's rays say about the long range: 0 where all met a near blocker)
    V = Vw > 1e-3 ? V / Vw : 1.0;
    M /= float(nr);
    // accumulate: a plain mean over the first 16 frames a point is seen (a newly revealed surface converges as fast as the
    // samples allow), then a 1/16 running average
    float3 outE = E;
    float outV = V;
    // the sun's share of the firefly floor (below): only where the sky is open. Bounce rays that escape the 40 m range (V)
    // say how open it is: in a tunnel none do, and the day's sun at the tunnel's 4x exposure had lifted the floor past every
    // lamp's hot spot (orange blotches over the walls and road while driving: no history to clamp against either)
    float3 sunC0;
    const float sunLum0 = engineSun(pass, sunDirection(pass), sunC0) ? dot(sunC0 * emissiveParams().exposure, float3(0.2126, 0.7152, 0.0722)) : 0.0;
    const bool noClamp = (z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 17)) != 0;   // (debug bit 17: no clamp)
    {   // a newly revealed point (no history to compare with): a fixed cap, ~3-5x a lit tunnel's bounce, plus the sun's floor
        const float capNew = max(1.5, sunLum0 * saturate(2.0 * V));
        const float le0 = dot(E, float3(0.2126, 0.7152, 0.0722));
        if (hw <= 0.05 && le0 > capNew && !noClamp) { E *= capNew / le0; outE = E; }
    }
    float3 outM = M;
    uint age = 1;
    if (hw > 0.05) {
        const float3 h = hist / hw;
        const uint ageH = uint(ageW / hw + 0.5);
        const float lh = dot(h, float3(0.2126, 0.7152, 0.0722)), le = dot(E, float3(0.2126, 0.7152, 0.0722));
        // fireflies: a rare very bright hit doesn't flash. Never below the brightest diffuse bounce there is (a white surface in
        // full sun): in the open most rays reach the sky and add nothing, the few that meet a sunlit car or wall carry the whole
        // bounce, and a cap at 32 x the running mean cut them (the ground's bounce light at 22-44% of the reference)
        const float cap = max(32 * lh + 0.1, sunLum0 * saturate(2.0 * histV / hw));   // (the sun's floor where the sky is open)
        const float capYoung = max(1.5, cap);   // (fewer than 4 frames: the running mean is still one or two samples)
        if (le > (ageH >= 4 ? cap : capYoung) && !noClamp) E *= (ageH >= 4 ? cap : capYoung) / le;
        // a still view (photo mode, a parked camera) keeps averaging: up to 128 frames (~3x less noise after ~2.5 s; lighting
        // changes in a still view then settle over that time); moving, 32 (16 left the reprojected bounce light visibly
        // blotchy while driving; the velocity reprojection keeps a history on its own surface, and the caps above keep a
        // sudden change from being averaged in slowly)
        age = min(ageH + 1, still ? 128u : 64u);
        // a spot whose rays met a car this frame (Z12RAYS_GI_DYN_FAST): 4 frames. Its light follows the car (the car's occlusion,
        // the light off its body, its lamps); the long window dragged that behind the car as a pale smear on the road
        // (not on the moving car itself: its own light moves with it and is reprojected with it, the long window keeps its paint
        // smooth; not in a still view: a parked car does not move)
        const bool dynFast = dynNear && !movingObj && !still && z12raysFrame.Load(Z12RAYS_GI_DYN_FAST) != 0;
        outE = lerp(h, E, max(1.0 / float(age), dynFast ? 0.25 : still ? 1.0 / 128.0 : 1.0 / 32.0));
        // long-range visibility: a 1/32 window, also in a still view (it was 1/128 there: samples taken while the scene was
        // still being completed after a load or a teleport, rays escaping to "open sky", took ~17 s at 20 fps to fade, the
        // tunnel too bright meanwhile); frames whose rays all met near blockers keep it
        // ... unless the scene has stood a while (Z12RAYS_SCENE_AGE, ~4 s at 30 fps): then 128 frames in a still view, 48 moving. 32
        // left the visibility ~9 % noisy per texel (one ray a frame), multiplied straight into the ambient: a mottled car body
        // and blotchy shade, never settling
        const bool settled = z12raysFrame.Load(Z12RAYS_SCENE_AGE) > 120u && (z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 11)) == 0;   // (debug bit 11: the old 32 always)
        const float vWin = dynFast ? 0.25 : settled ? (still ? 1.0 / 128.0 : 1.0 / 48.0) : 1.0 / 32.0;
        outV = lerp(histV / hw, V, max(1.0 / float(age), vWin) * vInfo);
        outM = lerp(histM / hw, M, max(1.0 / float(age), vWin));
    }
    z12raysGI[cur][g] = giPackVN(all(isfinite(outE)) ? outE : 0, outV, dot(outM, outM) > 1e-10 ? normalize(outM) : N, dist, age);
    // (spots near a passing car do write: the road the car is about to cover must be in the cache, the strip it uncovers is
    // seeded from it; without those entries the uncovered strip read "open sky": the game's bright blue ambient trailing the
    // car through tunnels)
    if (age >= 4 && !movingObj) cacheInsert(P, Ng, dist, outE, outV);   // (settled values into the world light cache)
    const uint dbg = z12raysFrame.Load(Z12RAYS_DEBUG);
    if ((dbg & 32u) && all(g == uint2(float2(giRes) * float2(float((dbg >> 8) & 1023u), float((dbg >> 18) & 1023u)) / 1000.0))) {
        const uint o = 16 + z12raysFrame.Load(Z12RAYS_SAMPLE_CAP) * 36 + 1024 * 12 + 128;   // (probe readback: bounce light at this pixel)
        // reference: 256 stratified cosine rays at this pixel, no clamp, no history (what the accumulation should converge to)
        float3 acc = 0; uint hits = 0;
        for (uint i = 0; i < 256; i++) {
            const float2 u = float2((float(i) + 0.5) / 256.0, frac(float(i) * 0.61803399 + 0.31));
            const float rr = sqrt(u.x), ph = 6.28318531 * u.y;
            float3 dd = normalize(T * (rr * cos(ph)) + B * (rr * sin(ph)) + N * sqrt(max(1 - u.x, 0.0)));
            if (dot(dd, Ng) < 0.02) dd = normalize(reflect(dd, Ng) + Ng * 0.02);
            float tt;
            acc += bounceSample(origin, dd, range, (i * 7919u + frame * 26699u) | 1u, frac(float2(float(i) * 0.75487767, float(i) * 0.56984029) + 0.13), cam, tt);
            hits += tt > 0 ? 1u : 0u;
        }
        z12raysSamples.Store4(o, asuint(float4(acc / 256.0, float(hits))));
        z12raysSamples.Store4(o + 16, asuint(float4(hw > 0.05 ? hist / hw : 0, hw)));
        z12raysSamples.Store4(o + 32, asuint(float4(outE, outV)));   // (w: the long-range sky visibility stored)
        // the engine's own light at this surface as light-info irradiance: sky (SH at the normal, before AO) and the sun at normal incidence
        const EmissiveParams epp = emissiveParams();
        const float3 ambEq = 3.14159265 * evalSH9(pass + z12raysFrame.Load(Z12RAYS_SH_OFF), N) * frameF4(Z12RAYS_KA).rgb;
        float3 sunC;
        const bool sunOk = engineSun(pass, sunDirection(pass), sunC);
        const float3 sunEq = sunOk ? sunC * epp.exposure : -1;
        z12raysSamples.Store4(o + 48, asuint(float4(ambEq, dot(sunEq, float3(0.2126, 0.7152, 0.0722)))));
    }
}

// the long-range sky visibility at a surface point: last frame's quarter-resolution value (this frame's is being written by
// this dispatch), reprojected like the bounce history (the camera, or the velocity buffer where it disagrees) and matched by
// view distance; without a velocity buffer surfaces moving with the camera at their own screen position; newly revealed
// surfaces the world light cache's value; 1 where nothing is known (the short-range AO alone, as before)
// the game's normal map (G-buffer target 0) as declared float3 by vaGTAO.hlsl (register t1 = binding 48 with the build's
// t shift): the same image as float4, for its alpha (the material's subsurface intensity: foliage)
[[vk::binding(48, 0)]] Texture2D<float4> z12raysSrcNormal4;

// the long-range sky visibility of a point nothing is known about (no history, no cache cell near its size: the road under a
// moving car's rear bumper, which is uncovered anew every frame), traced here: 4 cosine rays as the bounce pass counts them
// (a hit within the AO radius is the AO term's and says nothing; beyond it, closed; a miss within the bounce range, open).
// Where every ray meets a near blocker (under the car) the point counts as closed: the car's underside over it, the tunnel
// or the sky past that unknown, and open sky there was the pale blue glow under the bumper
float freshLongVis(float3 P, float3 Ng, uint seed) {
    const float range = min(clamp(asfloat(z12raysFrame.Load(Z12RAYS_GI_RANGE)), 1.0, 500.0), 20.0);
    const float aoR = clamp(asfloat(z12raysFrame.Load(Z12RAYS_AO_RADIUS)), 0.25, 20.0);
    const float sg = Ng.z >= 0 ? 1.0 : -1.0;
    const float aa = -1.0 / (sg + Ng.z), bb = Ng.x * Ng.y * aa;
    const float3 T = float3(1 + sg * Ng.x * Ng.x * aa, sg * bb, -sg * Ng.x), B = float3(bb, sg + Ng.y * Ng.y * aa, -Ng.y);
    uint st = seed * 0x9E3779B9u + 0x7F4A7C15u;
    const float phi0 = 6.28318531 * float(pcgNext(st) >> 8) * (1.0 / 16777216.0);
    const float u0 = float(pcgNext(st) >> 8) * (1.0 / 16777216.0);
    const float3 o = P + Ng * 0.05;
    float vis = 0, wt = 0;
    [loop] for (uint i = 0; i < 4u; i++) {
        const float phi = phi0 + 6.28318531 * float(i) / 4.0;
        const float u = frac(u0 + float(i) * 0.61803399);
        const float3 d = normalize(Ng * sqrt(1 - u) + (T * cos(phi) + B * sin(phi)) * sqrt(u));
        if (occluded(o, d, aoR)) continue;   // (the AO term's)
        wt += 1;
        vis += range > aoR && occluded(o + d * aoR, d, range - aoR) ? 0.0 : 1.0;   // (no range past the AO radius: open)
    }
    return wt > 0 ? vis / wt : 0.0;
}

float longSkyVisibility(float3 rel, float3 Ng, float dist, uint depthWidth, uint depthHeight, uint2 pos) {
    const uint gi = z12raysFrame.Load(Z12RAYS_GI);
    if ((gi & 1u) == 0 || z12raysFrame.Load(Z12RAYS_SKY_VIS) == 0) return 1.0;
    const uint prev = ((gi >> 1) & 1u) ^ 1u;
    const uint div = z12raysFrame.Load(Z12RAYS_GI_DIV) == 2u ? 2u : 4u;
    const uint2 giRes = uint2((depthWidth + div - 1) / div, (depthHeight + div - 1) / div);
    float vs = 0, w = 0;
    // (as the bounce history: the camera's reprojection and last frame's view distance, or the velocity buffer's where it
    // disagrees (a surface moving itself) and the current distance)
    const float4 pc = mul(g_prevWorldToScreenPos0, float4(rel + g_currMinusPrevCamPos.xyz, 1.0));
    float2 puv = pc.w > 0 ? (pc.xy / pc.w) * float2(0.5, -0.5) + 0.5 : float2(-1, -1);
    const float2 puvCam = puv; const float dExpCam = length(rel + g_currMinusPrevCamPos.xyz);
    float dExp = dExpCam;
    const bool velOk = z12raysFrame.Load(Z12RAYS_VEL) != 0;
    if (velOk) {
        float2 resolution_out;
        g_outWorkingAOTerm.GetDimensions(resolution_out.x, resolution_out.y);
        const float2 cuv = (float2(pos) + 0.5) / resolution_out;
        uint vw, vh;
        z12raysTex[Z12RAYS_VEL_SLOT].GetDimensions(vw, vh);
        const float2 vuv = cuv + z12raysTex[Z12RAYS_VEL_SLOT].Load(int3(min(uint2(cuv * float2(vw, vh)), uint2(vw - 1, vh - 1)), 0)).xy;
        if (all(isfinite(vuv)) && (pc.w <= 0 || length((vuv - puv) * float2(giRes)) > 1.0)) { puv = vuv; dExp = dist; }
    }
    if (g_currMinusPrevCamPos.w > 0.5) {   // (the engine's cut: the camera's reprojection, validated below, as the bounce light; Z12RAYS_GI_CUT_KEEP)
        if (z12raysFrame.Load(Z12RAYS_GI_CUT_KEEP) != 0) { puv = puvCam; dExp = dExpCam; } else puv = -1;
    }
    if (all(puv > -0.5)) {
        const float2 gp = puv * float2(giRes) - 0.5;
        const int2 g0 = int2(floor(gp));
        if (z12raysFrame.Load(Z12RAYS_SKY_VIS) == 2u) {   // (rt_sky_vis 2: the 2 x 2 texels around the point, bilinear x same surface)
            const float2 f = gp - float2(g0);
            [unroll] for (int j = 0; j < 4; j++) {
                const int2 q = g0 + int2(j & 1, j >> 1);
                if (any(q < 0) || any(q >= int2(giRes))) continue;
                const float4 v = z12raysGI[prev][q];
                const float dv = giDist(v);
                const float wj = ((j & 1) ? f.x : 1 - f.x) * ((j >> 1) ? f.y : 1 - f.y) * (giAge(v) > 0 && (abs(dv - dExp) < 0.05 * dExp + 0.05 || abs(dv - dist) < 0.05 * dist + 0.05) ? 1.0 : 0.0);
                vs += giV(v) * wj; w += wj;
            }
        } else {   // 4 x 4 taps, 1 texel apart (rt_sky_vis 1), 2 apart (3) or 4 apart (4, the default): Gaussian x same surface.
                   // Long-range visibility is occlusion by things metres away (a tunnel's roof, a bridge, the car body round a
                   // recess): it cannot vary over centimetres, but one ray a texel left it ~4-9 % noisy texel to texel, and the AO
                   // term multiplied that into the ambient as mottling (a car's rear panel); the wide footprint averages ~4x the
                   // texels for the same 16 taps
            const uint svm = z12raysFrame.Load(Z12RAYS_SKY_VIS);
            const int st = svm >= 4u ? 4 : svm == 3u ? 2 : 1;   // (4: 4 texels apart, ~64 px)
            const float s2 = 0.5 / float(st * st);
            const int2 gc = int2(round(gp));
            [unroll] for (int j = 0; j < 16; j++) {
                const int2 q = st == 1 ? g0 + int2(j & 3, j >> 2) - 1 : gc + (int2(j & 3, j >> 2) * 2 - 3) * (st / 2);   // (-1..2; -3, -1, 1, 3; -6, -2, 2, 6)
                if (any(q < 0) || any(q >= int2(giRes))) continue;
                const float4 v = z12raysGI[prev][q];
                const float2 dq = float2(q) - gp;
                const float dv = giDist(v);
                const float wj = exp(-s2 * dot(dq, dq)) * (giAge(v) > 0 && (abs(dv - dExp) < 0.05 * dExp + 0.05 || abs(dv - dist) < 0.05 * dist + 0.05) ? 1.0 : 0.0);
                vs += giV(v) * wj; w += wj;
            }
        }
    }
    if (w <= 0.05 && !velOk && g_currMinusPrevCamPos.w < 0.5) {   // (no velocity buffer; moving with the camera: same screen position)
        float2 resolution_out;
        g_outWorkingAOTerm.GetDimensions(resolution_out.x, resolution_out.y);
        const int2 q = min(int2((float2(pos) + 0.5) / resolution_out * float2(giRes)), int2(giRes) - 1);
        const float4 v = z12raysGI[prev][q];
        if (giAge(v) > 0 && abs(giDist(v) - dist) < 0.05 * dist + 0.05) { vs = giV(v); w = 1; }
    }
    if (w <= 0.05) {   // newly revealed (behind the car in an orbit): the world light cache's value here. 1 (open) there made the
                       // game's AO filter carry full sky light over those pixels for many frames: a white band trailing the car
        float3 cE; float cV;
        if (cacheLookupSmooth(rel + z12raysCameraPos(), Ng, cE, cV)) { vs = cV; w = 1; }
    }
    if (w <= 0.05 && z12raysFrame.Load(Z12RAYS_SKY_FRESH) != 0)   // nothing known here at all: rays of its own, not open sky
        return freshLongVis(rel + z12raysCameraPos(), Ng, (pos.x * 1973u + pos.y * 9277u + z12raysFrame.Load(Z12RAYS_FRAME_NO) * 26699u) | 1u);
    return w > 0.05 ? saturate(vs / w) : 1.0;
}

// the full-resolution depth/normal texel under a working-resolution AO pixel (nearest, by pixel centres)
int2 z12raysDepthTexel(uint2 pos, uint2 outSize, uint2 depthSize) {
    const float2 centre = (float2(pos) + 0.5) / float2(outSize);
    return min(int2(centre * float2(depthSize)), int2(depthSize) - 1);
}

// fully open visibility (sky, or no scene yet), in the pass's output encoding
void z12raysWriteOpen(uint2 pos, float3 normalWS) {
#if GTAO_BENT_NORMALS
    g_outWorkingAOTerm[pos] = bngEncodeBentVisibility(1.0, float4(normalWS, 1.0));   // (the normal itself as the bent normal)
#else
    g_outWorkingAOTerm[pos] = 1.0;
#endif
}

[numthreads(XE_GTAO_NUMTHREADS_X, XE_GTAO_NUMTHREADS_Y, 1)]
void z12rays_ao_main(uint3 thread_id : SV_DispatchThreadID) {
    const uint2 pos = thread_id.xy;
    uint2 outSize, depthSize;
    g_outWorkingAOTerm.GetDimensions(outSize.x, outSize.y);
    g_fullResDepth.GetDimensions(depthSize.x, depthSize.y);
    if (any(pos >= outSize)) return;
    const float2 resolution_out = float2(outSize);
    const uint depthWidth = depthSize.x, depthHeight = depthSize.y;
    // last frame's view for passes without these constants (the mirrors' and glass's lit-pixel lookups, z12rays_rt_forward.hlsli; the
    // scene debug view): the main view's only, the one whose depth is the lit history's size. Every view's AO wrote it, and one
    // after the main view's (the car's mirror camera, a cubemap face) left its own: the lookups reprojected into the wrong view
    bool litMain = false;
    if (all(pos == 0)) {
        uint lw = 0, lh = 0; z12raysLitDepth.GetDimensions(lw, lh);
        litMain = z12raysFrame.Load(Z12RAYS_LIT) == 0 || (lw == depthWidth && lh == depthHeight);
    }
    if (litMain) {
        const uint o = Z12RAYS_LIT_VIEW_AT();
        [unroll] for (uint i = 0; i < 4; i++) z12raysSamples.Store4(o + i * 16, asuint(g_prevWorldToScreenPos0[i]));
        z12raysSamples.Store4(o + 64, asuint(g_currMinusPrevCamPos));
        z12raysSamples.Store(o + 80, z12raysFrame.Load(Z12RAYS_FRAME_NO));
    }
    const int2 depthPixel = z12raysDepthTexel(pos, outSize, depthSize);
    const float ndcDepth = g_fullResDepth.Load(int3(depthPixel, 0));
    const float3 normalWS = decodeNormalXY(g_srcNormalmap.Load(int3(depthPixel, 0)).xy);
    // the view this frame's screen passes shade (z12raysViewPass): matched here, with the game's GTAO matrices, for every later pass
    float vErr; uint vIdx;
    const uint64_t vSel = z12raysPassForView(g_screenToWorldPos0, vErr, vIdx);
    const bool vOk = vSel != 0 && vErr < 0.02;
    if (all(pos == 0u)) z12raysSamples.Store4(Z12RAYS_VIEW_SEL_AT(), uint4(uint(vSel), uint(vSel >> 32), z12raysFrame.Load(Z12RAYS_FRAME_NO), vOk ? 1u : 0u));
    g_viewPass = vOk ? vSel : frameAddr(Z12RAYS_PASS);
    if (litMain) {   // (and its camera, absolute: z12raysCameraPos is the last view's to pick one; only from the view matched to this one,
                     // else the last good one stays: the frame's most drawn view was another, at the last vehicle camera's place)
        const uint eo = z12raysFrame.Load(Z12RAYS_EYE_OFF), ro = z12raysFrame.Load(Z12RAYS_REM_OFF);
        if (vOk && eo != 0xFFFFFFFFu) z12raysSamples.Store3(Z12RAYS_LIT_VIEW_AT() + 96, asuint(rdF3(vSel + eo) + (ro != 0xFFFFFFFFu ? rdF3(vSel + ro) : 0)));
    }
    const uint64_t pass = g_viewPass;
    const uint eyeOff = z12raysFrame.Load(Z12RAYS_EYE_OFF);
    bounceLight(pos, resolution_out, depthWidth, depthHeight, pass, eyeOff);
    if (ndcDepth == 0.0 || (z12raysFrame.Load(Z12RAYS_VALID) & 3u) == 0 || pass == 0 || eyeOff == 0xFFFFFFFFu) { z12raysWriteOpen(pos, normalWS); return; }   // sky (or no scene yet)
    // the surface point in absolute world coordinates (the acceleration structure's): camera-relative from the
    // pass's own unprojection, plus the camera position of the main view's constants
    const float2 uv = (float2(depthPixel) + 0.5) / float2(depthWidth, depthHeight);
    const float4 h = mul(g_screenToWorldPos0, float4(uv.x * 2.0 - 1.0, (1.0 - uv.y) * 2.0 - 1.0, ndcDepth, 1.0));
    const float3 rel = h.xyz / h.w;
    const uint remOff = z12raysFrame.Load(Z12RAYS_REM_OFF);
    const float3 cam = rdF3(pass + eyeOff) + (remOff != 0xFFFFFFFFu ? rdF3(pass + remOff) : 0);
    const float dist = length(rel);
    const float3 P = rel + cam;
    const float3 Ng = depthNormal(depthPixel, uint2(depthWidth, depthHeight), rel, normalWS);
    const float3 N = (z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 18)) == 0 && dot(normalWS, Ng) > 0.05 ? normalWS : Ng;   // shading normal (normal maps), on the visible side (debug bit 18: the geometric normal)
    if (z12raysFrame.Load(Z12RAYS_AO_MODE) == 1u) {   // (rt_ao_mode 1: the short range from the game's own horizon search (screen space: contact scale, the data on screen),
                                              // the long-range sky visibility and the bounce light (above) ray traced as in mode 0)
        z12rays_unused_gtao_main(thread_id);   // (writes its term to g_outWorkingAOTerm[pos])
        float ls = 1.0;
        const float w = cubeShare(g_srcNormalmap.Load(int3(depthPixel, 0)).z);
        if (w > 0 && dot(evalSH9(pass + z12raysFrame.Load(Z12RAYS_SH_OFF), float3(0, 0, 1)), float3(0.2126, 0.7152, 0.0722)) > 0.002)
            ls = lerp(1.0, longSkyVisibility(rel, Ng, dist, depthWidth, depthHeight, pos), w);
#if GTAO_BENT_NORMALS
        float4 v = g_outWorkingAOTerm[pos];
        v.r *= ls;
        g_outWorkingAOTerm[pos] = v;
#else
        g_outWorkingAOTerm[pos] = g_outWorkingAOTerm[pos] * ls;
#endif
        return;
    }
    const float3 origin = P + Ng * (0.02 + dist * 0.002);
    const float plane = 0.05 + dist * 0.004;   // (the scene's and the raster's surface can differ by this much)
    const float radius = clamp(asfloat(z12raysFrame.Load(Z12RAYS_AO_RADIUS)), 0.25, 20.0);
    const uint rays = clamp(z12raysFrame.Load(Z12RAYS_AO_RAYS), 1u, 16u);
    // tangent frame around the normal (Frisvad / Duff et al.)
    const float sgn = N.z >= 0 ? 1.0 : -1.0;
    const float aa = -1.0 / (sgn + N.z), bb = N.x * N.y * aa;
    const float3 T = float3(1 + sgn * N.x * N.x * aa, sgn * bb, -sgn * N.x), B = float3(bb, sgn + N.y * N.y * aa, -N.y);
    // cosine-weighted directions: blue noise per pixel, a stratified R2 walk over the rays and the frames (the game's
    // denoise and 16-frame history average them)
    const float2 bn = g_blueNoise.Load(int3(int2(pos) & 127, 0));
    const uint frame = z12raysFrame.Load(Z12RAYS_FRAME_NO);   // (Z12RAYS's counter: the game's noise index stops while the simulation is paused)
    float visible = 0;
    float3 bent = 0;
    const uint aoScreen = z12raysFrame.Load(Z12RAYS_AO_SCREEN);
    const float4x4 w2s = aoScreen != 0 ? z12raysInverse(g_screenToWorldPos0) : (float4x4)0;
    uint bvhRays = 0;
    // per tile (rt_ao_screen 3, 4): a warp pays the BVH trace if any of its rays falls back, so mixing both lanes in one tile
    // costs both. Each 8 x 8 tile (one thread group) keeps the last frame one of its rays fell back (the world cache
    // buffer's tail); a tile with a fallback in the last 8 frames traces the BVH only, the others march (a ray that still
    // falls back marks the tile); after 8 clean frames a BVH tile marches again
    const bool perTile = aoScreen == 3u || aoScreen == 4u;
    const uint tileAddr = Z12RAYS_CACHE_N * 32u + min((pos.y >> 3) * ((uint(resolution_out.x) + 7u) >> 3) + (pos.x >> 3), 65535u) * 4u;
    const uint tileLast = perTile ? z12raysCache.Load(tileAddr) : 0u;
    const bool tryScreen = aoScreen != 0 && !(perTile && tileLast != 0 && tileLast + 8u >= frame);
    for (uint i = 0; i < rays; i++) {
        const uint k = frame * rays + i;
        const float2 xi = frac(bn + float2(float(k * 3242174893u), float(k * 2447445413u)) * (1.0 / 4294967296.0));
        const float r = sqrt(xi.x), phi = 6.28318531 * xi.y;
        float3 d = normalize(T * (r * cos(phi)) + B * (r * sin(phi)) + N * sqrt(max(1 - xi.x, 0.0)));
        if (dot(d, Ng) < 0.02) d = normalize(reflect(d, Ng) + Ng * 0.02);   // (into the open side of the actual surface)
        float occ = tryScreen ? screenOcclusion(origin, d, radius, P, Ng, plane, w2s, uint2(depthWidth, depthHeight), frac(dot(xi, float2(0.7548777, 0.5698403)) + 0.5), cam) : -1.0;
        if (occ < 0) { occ = rayOcclusion(origin, d, radius, P, Ng, plane); bvhRays++; }
        const float open = 1 - occ;
        visible += open;
        bent += d * open;
    }
    float visibility = visible / float(rays);   // cosine-weighted: the diffuse accessibility
    if (perTile && tryScreen && bvhRays > 0) { uint pv; z12raysCache.InterlockedMax(tileAddr, frame, pv); }   // (this tile mixes lanes: BVH only for 8 frames)
    if (aoScreen == 2u || aoScreen == 4u) {   // (debug counts: rays and BVH fallbacks at 1 pixel in 256; waves (1 in 4) and those with any fallback)
        const uint oc = 16 + z12raysFrame.Load(Z12RAYS_SAMPLE_CAP) * 36 + 1024 * 12 + 960;
        if (all((pos & 15u) == 0u)) { z12raysSamples.InterlockedAdd(oc, rays); z12raysSamples.InterlockedAdd(oc + 4, bvhRays); }
        const bool anyFb = WaveActiveAnyTrue(bvhRays > 0);
        if (WaveIsFirstLane() && ((pos.x >> 3) + (pos.y >> 3)) % 4u == 0u) { z12raysSamples.InterlockedAdd(oc + 8, 1u); z12raysSamples.InterlockedAdd(oc + 12, anyFb ? 1u : 0u); }
    }
    if ((z12raysFrame.Load(Z12RAYS_DEBUG) & 32u) && all(pos == uint2(resolution_out * float2(float((z12raysFrame.Load(Z12RAYS_DEBUG) >> 8) & 1023u), float((z12raysFrame.Load(Z12RAYS_DEBUG) >> 18) & 1023u)) / 1000.0))) {   // debug readback (rt_debug_flags 32)
        const uint o = 16 + z12raysFrame.Load(Z12RAYS_SAMPLE_CAP) * 36 + 1024 * 12;
        z12raysSamples.Store4(o, asuint(float4(P, ndcDepth)));
        z12raysSamples.Store4(o + 16, asuint(float4(cam, visibility)));
        z12raysSamples.Store4(o + 32, asuint(float4(rel, radius)));
        z12raysSamples.Store4(o + 48, asuint(float4(N, float(frame))));   // (w: the noise index this frame)
    }
    visibility = pow(saturate(visibility), g_GTAOConsts.FinalValuePower);
    if (z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 19)) {   // (debug: does the scene hold what this pixel shows? 1 yes, 0.4 something in front, 0 nothing there)
        float tc; uint ic, pc2; float2 bc;
        const bool hc = traceClosest(cam, rel / dist, min(0.25, dist * 0.5), dist + 1.0, tc, ic, pc2, bc);   // (past the first 25 cm: the driver's head around the camera)
        const float tol = 0.03 + dist * 0.01;
        visibility = !hc || tc > dist + tol ? 0.0 : tc < dist - tol ? 0.4 : 1.0;
        if ((z12raysFrame.Load(Z12RAYS_DEBUG) & 32u) && all(pos == uint2(resolution_out * float2(float((z12raysFrame.Load(Z12RAYS_DEBUG) >> 8) & 1023u), float((z12raysFrame.Load(Z12RAYS_DEBUG) >> 18) & 1023u)) / 1000.0))) {
            const uint o = 16 + z12raysFrame.Load(Z12RAYS_SAMPLE_CAP) * 36 + 1024 * 12;   // (the probe's slot: camera-ray distance in place of the radius, the hit's material in the noise index)
            z12raysSamples.Store(o + 44, asuint(hc ? tc : -1.0));
            z12raysSamples.Store(o + 12, asuint(hc ? float((ic == 0 ? z12raysTriStatic.Load(pc2 * 48u + 4u) : z12raysTriDynamic.Load(pc2 * 48u + 4u)) >> 24) + (ic == 0 ? 0.0 : 1000.0) : -1.0));   // (ndc slot: the hit's category byte, +1000 dynamic)
            z12raysSamples.Store(o + 60, asuint(hc ? float(ic == 0 ? z12raysTriStatic.Load(pc2 * 48u) : z12raysTriDynamic.Load(pc2 * 48u)) : -1.0));
            if (hc) {   // (the hit as the shading sees it: albedo, opacity; kind, roughness; triangle record words 0, 1, 5, 9)
                const Surface sp = hitSurface(ic, pc2, bc, rel / dist, tc, (EmissiveParams)0, true);
                z12raysSamples.Store4(o + 208, asuint(float4(sp.albedo, sp.opacity)));
                const uint rb = pc2 * 48u;
                const uint4 rw = ic == 0 ? uint4(z12raysTriStatic.Load(rb), z12raysTriStatic.Load(rb + 4), z12raysTriStatic.Load(rb + 20), z12raysTriStatic.Load(rb + 36))
                                         : uint4(z12raysTriDynamic.Load(rb), z12raysTriDynamic.Load(rb + 4), z12raysTriDynamic.Load(rb + 20), z12raysTriDynamic.Load(rb + 36));
                z12raysSamples.Store4(o + 224, uint4(sp.kind, asuint(sp.roughness), rw.x, rw.y));
                z12raysSamples.Store2(o + 240, rw.zw);
                {   // (a classic material's first layer: used textures, opacity texture index, its remap slot, opacity factor)
                    const uint3 r2 = ic == 0 ? z12raysTriStatic.Load3(rb + 20) : z12raysTriDynamic.Load3(rb + 20);
                    const uint64_t mat = (uint64_t(r2.y) << 32) | r2.x;
                    uint4 mi = uint4(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
                    if (rw.x == 0xFFFFFFFEu && mat != 0) {
                        const uint64_t layer = mat + 80;
                        const uint idx = rdU(layer + 72);
                        mi = uint4(rdU(layer + 160), idx, z12raysRemap.Load((r2.z + min(idx, 31u)) * 4), asuint(rdF(layer + 12)));
                        // the opacity texture at the hit's UV (mip 0), its size, and the UV
                        const uint4 r0 = ic == 0 ? z12raysTriStatic.Load4(rb) : z12raysTriDynamic.Load4(rb);
                        const uint r1 = ic == 0 ? z12raysTriStatic.Load(rb + 16) : z12raysTriDynamic.Load(rb + 16);
                        const float2 uvA = f16tof32(uint2(r0.z & 0xFFFFu, r0.z >> 16)), uvB = f16tof32(uint2(r0.w & 0xFFFFu, r0.w >> 16)), uvC = f16tof32(uint2(r1 & 0xFFFFu, r1 >> 16));
                        const float2 uv = uvA * (1 - bc.x - bc.y) + uvB * bc.x + uvC * bc.y;
                        const uint slot = min(mi.z, 4095u);
                        uint tw, th; z12raysTex[NonUniformResourceIndex(slot)].GetDimensions(tw, th);
                        z12raysSamples.Store4(o + 356, uint4(asuint(z12raysTex[NonUniformResourceIndex(slot)].SampleLevel(z12raysSampler, uv, 0).r), tw, asuint(uv.x), asuint(uv.y)));
                    }
                    z12raysSamples.Store4(o + 340, mi);
                }
                if (ic == 0 && triDecal(0, pc2)) {   // (a road decal: its stack's layers, topmost first: order + 1, coverage, colour, distance; +1024, past the slot)
                    uint lp[8]; float2 lb[8]; float lt[8]; uint lo[8];
                    const uint n = roadDecalLayers(cam, rel / dist, tc, lp, lb, lt, lo);
                    z12raysSamples.Store(o + 1024, n);
                    for (uint k = 0; k < n; k++) {
                        g_decalBlend = true;
                        const Surface sl = hitSurface(0, lp[k], lb[k], rel / dist, lt[k], (EmissiveParams)0, true);
                        g_decalBlend = false;
                        z12raysSamples.Store3(o + 1028 + k * 24, uint3(lo[k], asuint(sl.opacity), asuint(lt[k])));
                        z12raysSamples.Store3(o + 1040 + k * 24, asuint(sl.albedo));
                    }
                }
                else z12raysSamples.Store(o + 1024, 0u);
            }
        }
    }
    {   // long-range sky visibility (tunnels, bridge undersides, street canyons, forests), on surfaces without traced reflections:
        // the composite scales the screen-space reflection by this same AO term (ssr x response x ao.r), and Z12RAYS's traced
        // reflections already carry their occlusion; pixels with traced reflections keep it at 1 (cubeShare)
        const float w = cubeShare(g_srcNormalmap.Load(int3(depthPixel, 0)).z);   // (perceptual roughness)
        // (not where the sky lights nothing visible: at night its 16 taps a pixel cost ~1.5 ms for no change; the sky's
        // brightest direction, after exposure, against 0.2 % of white)
        if (w > 0 && dot(evalSH9(pass + z12raysFrame.Load(Z12RAYS_SH_OFF), float3(0, 0, 1)), float3(0.2126, 0.7152, 0.0722)) > 0.002) {
            float ls = longSkyVisibility(rel, Ng, dist, depthWidth, depthHeight, pos);
            // foliage (the G-buffer's subsurface intensity): a canopy is no solid roof. Leaves pass and scatter about half
            // the light they meet (reflectance + transmittance ~0.25-0.5 in the visible), so the light inside a tree is far
            // more even than opaque occluders of the same coverage give; the bounce rays see one scattering event, not the
            // many. Z12RAYS_FOLIAGE_OPEN takes that share of the long-range occlusion back on leaves
            if (z12raysSrcNormal4.Load(int3(depthPixel, 0)).w > 0.01) ls = lerp(ls, 1.0, asfloat(z12raysFrame.Load(Z12RAYS_FOLIAGE_OPEN)));
            visibility *= lerp(1.0, ls, w);
        }
    }
    if (z12raysFrame.Load(Z12RAYS_DEBUG) & 16384u) visibility = longSkyVisibility(rel, Ng, dist, depthWidth, depthHeight, pos);   // (debug: the long-range part alone)
    if (z12raysFrame.Load(Z12RAYS_DEBUG) & 32768u) visibility = 0;   // (debug: no ambient at all: how much of the image is the AO-scaled ambient)
#if GTAO_BENT_NORMALS
    const float3 bentWS = dot(bent, bent) > 1e-8 ? normalize(bent) : N;
    g_outWorkingAOTerm[pos] = bngEncodeBentVisibility(visibility, float4(bentWS * visibility, visibility));
#else
    g_outWorkingAOTerm[pos] = visibility;
#endif
}
