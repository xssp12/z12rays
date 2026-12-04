// Z12RAYS ray-traced reflection capture for BeamNG: fills the faces of the game's dynamic reflection cubemap (the local
// reflection probe around the player's vehicle, rendered a few faces per frame) by ray tracing, in place of the game's
// raster render of those faces (the core skips their draws; the game's culling still runs, so Z12RAYS's scene keeps
// learning what they saw). The game's cloud pass has drawn sky and clouds over the cleared face by now; rays that hit
// geometry overwrite it, misses keep that sky. The game's GGX prefilter then builds the mip chain from these faces as
// before. Each face's camera is the one the game set up for it (its pass constants: world-to-screen matrix, eye), so
// texel directions match the raster render exactly. One ray per Z12RAYS_CUBE_DIV x Z12RAYS_CUBE_DIV block of texels (the
// prefiltered mips the rough surfaces sample are built from these blocks; near-mirror surfaces are ray traced on screen).
// Hits are shaded like off-screen reflection hits (Z12RAYS's model of the engine's lighting: ray-traced sun and lamp shadows,
// sky light with long-range visibility), in the lit buffer's units: the capture is stored pre-exposed, as the game's.
// Compiled once per storage format of the game's cube (Z12RAYS_CUBE_FMT).
#include "z12rays_rt_common.hlsli"

#ifndef Z12RAYS_CUBE_FMT
#define Z12RAYS_CUBE_FMT "rgba16f"
#endif
[[vk::binding(0, 7)]] [[vk::image_format(Z12RAYS_CUBE_FMT)]] RWTexture2DArray<float4> z12raysCube : register(u0, space7);
[[vk::binding(1, 7)]] RWByteAddressBuffer z12raysCubeStats : register(u1, space7);   // check mode: per face statistics

struct CubeParams {
    uint passLo, passHi;   // the face's RenderPassConstBuffer
    uint w2sOff, eyeOff, remOff;
    uint layer, size, div;
    uint flags;            // bit 0: check (compare with the game's raster face, write nothing); bit 1: write the left half only (debug); bit 3: the stored eye
};
[[vk::push_constant]] CubeParams pc;

float lum(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

// closest hit that is not the capture's own car (the game leaves it out of its capture): within 3 m of the centre, moving
// vehicles and bindless vehicle parts are rejected during traversal, and classic-material triangles that are not flat
// (a parked car's body; road decals lie flat and stay); everything else is a hit
bool traceSkipOwn(float3 eye, float3 o, float3 d, float tmin, float tmax, out float t, out uint inst, out uint prim, out float2 bary) {
    RayQuery<RAY_FLAG_FORCE_NON_OPAQUE> q;
    RayDesc r; r.Origin = o; r.Direction = d; r.TMin = tmin; r.TMax = tmax;
    q.TraceRayInline(z12raysScene, RAY_FLAG_NONE, 0xFF, r);
    while (q.Proceed()) {
        if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        const uint ci = q.CandidateInstanceContributionToHitGroupIndex() != 0 ? 1u : 0u;
        const uint cp = q.CandidatePrimitiveIndex() + q.CandidateInstanceID();
        const float3 p = o + d * q.CandidateTriangleRayT();
        if (dot(p - eye, p - eye) < 9.0) {
            const uint cat = triCategory(ci, cp);
            if (ci != 0u || cat == 1u) continue;   // moving vehicles, bindless vehicle parts
            if (cat == 3u) {   // classic materials: a parked car, but also road decals; decals are flat and face up: they stay
                const uint pb = cp * 48u;
                const float3 a = asfloat(z12raysPosStatic.Load3(pb)), b = asfloat(z12raysPosStatic.Load3(pb + 16)), c = asfloat(z12raysPosStatic.Load3(pb + 32));
                const float3 n = normalize(cross(b - a, c - a));
                if (abs(n.z) < 0.8) continue;
            }
        }
        q.CommitNonOpaqueTriangleHit();
    }
    t = 0; inst = 0; prim = 0; bary = 0;
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return false;
    t = q.CommittedRayT(); inst = Z12RAYS_HIT_INST(q); prim = Z12RAYS_HIT_PRIM(q); bary = q.CommittedTriangleBarycentrics();
    return true;
}
// from the centre along d, hits between tmin and tmax (distances from the centre): the own-car test only where the car can
// be (the first 3 m, inspecting candidates), the plain opaque traversal beyond
bool traceFrom(float3 eye, float3 o, float3 d, float tmin, float tmax, out float t, out uint inst, out uint prim, out float2 bary) {
    if (tmin < 3.0 && traceSkipOwn(eye, o, d, tmin, min(tmax, 3.0), t, inst, prim, bary)) return true;
    return traceClosest(o, d, max(tmin, 3.0), tmax, t, inst, prim, bary);
}

[numthreads(8, 8, 1)]
void z12rays_cube_main(uint3 tid : SV_DispatchThreadID) {
    const uint div = max(pc.div, 1u), n = pc.size / div;
    if (tid.x >= n || tid.y >= n) return;
    if ((z12raysFrame.Load(Z12RAYS_VALID) & 3u) == 0) return;
    const uint64_t pass = (uint64_t(pc.passHi) << 32) | pc.passLo;
    // every face's camera sits here; without a face draw this frame (flag 8), the centre the last fill used (one frame old)
    const float3 eye = (pc.flags & 8u) ? asfloat(z12raysCubeStats.Load3(512)) : rdF3(pass + pc.eyeOff) + (pc.remOff != 0xFFFFFFFFu ? rdF3(pass + pc.remOff) : 0);
    if ((pc.flags & 8u) == 0 && tid.x == 0 && tid.y == 0) z12raysCubeStats.Store3(512, asuint(eye));
    // the texel's direction by the cube map convention (Vulkan / D3D face layout; the game samples its capture with world
    // vectors, so cube space is world space): s, t across the face, major axis per layer
    const float2 st = (float2(tid.xy) + 0.5) / float(n) * 2.0 - 1.0;
    float3 dir;
    switch (pc.layer) {
        case 0: dir = float3(1, -st.y, -st.x); break;    // +X
        case 1: dir = float3(-1, -st.y, st.x); break;    // -X
        case 2: dir = float3(st.x, 1, st.y); break;      // +Y
        case 3: dir = float3(st.x, -1, -st.y); break;    // -Y
        case 4: dir = float3(st.x, -st.y, 1); break;     // +Z
        default: dir = float3(-st.x, -st.y, -1); break;  // -Z
    }
    dir = normalize(dir);

    if (tid.x == n / 2 && tid.y == n / 2) {   // (debug: this face's camera: forward and eye, per layer at 256 + 32 x layer)
        const uint o = 256u + min(pc.layer, 7u) * 32u;
        z12raysCubeStats.Store3(o, asuint(dir)); z12raysCubeStats.Store3(o + 12, asuint(eye)); z12raysCubeStats.Store(o + 24, z12raysFrame.Load(Z12RAYS_FRAME_NO));
    }
    float t; uint inst, prim; float2 bary;
    const float maxT = asfloat(z12raysFrame.Load(Z12RAYS_MAX_T));
    bool hit = traceFrom(eye, eye, dir, 0.05, maxT, t, inst, prim, bary);
    const EmissiveParams ep = emissiveParams();
    Surface surf = (Surface)0;
    float tTotal = t;
    bool found = false;
    bool backside = false;   // (the inside of a vehicle shell: opaque, dark)
    [loop] for (uint skip = 0; hit && skip < 6; skip++) {   // glass, clear texels: look through
        surf = hitSurface(inst, prim, bary, dir, tTotal, ep, false);
        if (vehicleBackFace(inst, prim, bary, dir)) { backside = true; found = true; break; }
        if (surf.opacity >= 0.5) { found = true; break; }
        float t2;
        if (tTotal + 0.002 >= maxT) { hit = false; break; }   // (a ray must not start past its end)
        hit = traceFrom(eye, eye, dir, tTotal + 0.002, maxT, t2, inst, prim, bary);
        tTotal = t2;
    }
    if (!found) hit = false;
    if ((pc.flags & 2u) && tid.x >= n / 2) return;   // (debug: the game's raster stays on the right half)
    if (!hit) return;   // the sky (and clouds) the game drew stay
    const float3 hp = eye + dir * tTotal;
    Surface s = hitSurface(inst, prim, bary, dir, tTotal, ep, true);
    if (backside) backsideSurface(s, dir);
    // (no long-range sky occlusion here: from the capture's centre, inside the car, low rays land on the ground under its
    // body, where the car blocks the sky; the car's paint sees ground farther out. The sun shadow stays)
    const HitShade hs = shadeHit(s, hp, dir, ep, (tid.x * 1973u + tid.y * 9277u + pc.layer * 26699u + z12raysFrame.Load(Z12RAYS_FRAME_NO) * 7919u) | 1u, true, false);
    // the capture is stored at its own exposure: the main view's reflectionExposureScale (right after fogSunRadiance in the
    // pass constants) takes a capture texel to the view's units, so Z12RAYS's view-unit radiance is divided by it
    const uint ro = z12raysFrame.Load(Z12RAYS_SUNRAD_OFF);
    const uint64_t mainPass = frameAddr(Z12RAYS_PASS);
    float toCapture = 1.0;
    if (ro != 0xFFFFFFFFu && mainPass != 0) { const float sc = rdF(mainPass + ro + 12); if (sc > 1e-8 && sc < 1e8) toCapture = 1.0 / sc; }
    const float3 radiance = max(hs.model + hs.loc, 0) * toCapture;
    if (!all(isfinite(radiance)) || any(radiance > 65000.0)) return;   // (never write garbage into the game's capture)
    const uint3 base = uint3(tid.xy * div, pc.layer);
    if (pc.flags & 1u) {   // check: Z12RAYS's ray against the game's raster texel (log2 ratio of luminance, fixed point 1/256), 1 ray in 16
        if (((tid.x | tid.y) & 3u) != 0) return;
        const float3 game = z12raysCube[base].rgb;
        const float lg = lum(game), lo = lum(radiance);
        if (lg > 1e-6 && lo > 1e-6 && all(isfinite(game))) {
            const int lr = int(clamp(log2(lg / lo), -8.0, 8.0) * 256.0);
            const uint o = min(pc.layer, 5u) * 32u;
            z12raysCubeStats.InterlockedAdd(o + 0, 1u);
            z12raysCubeStats.InterlockedAdd(o + 4, uint(lr));
            z12raysCubeStats.InterlockedAdd(o + 8, uint(abs(lr)));
            z12raysCubeStats.InterlockedAdd(o + 12, abs(lr) < 128 ? 1u : 0u);   // within a factor of 1.41
        }
        return;
    }
    for (uint y = 0; y < div; y++)
        for (uint x = 0; x < div; x++) z12raysCube[base + uint3(x, y, 0)] = float4(radiance, 1.0);
}
