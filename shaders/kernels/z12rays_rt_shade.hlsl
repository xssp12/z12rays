// Z12RAYS's clustered local-light shading for BeamNG: replaces cluster_shade.cs (same bindings, same output).
// 1. Local lights. rt_local_shadows=0: the game's pass, unchanged. Otherwise the game's light loop with ray-traced shadows
//    (z12rays_rt_shade_lib.hlsli: each light the game adds is noted, the hidden part comes off after the loop): lights the game gives no shadow
//    map (most street lamps, building and interior lights) get a shadow ray from the pixel to a random point of the light's
//    emitter (its sourceRadius, else 3 cm), ending short of the lamp so its own housing and glass don't shadow it (lampGap:
//    1 m, 15 cm for lamps the game shadow-maps, whose maps keep the panel or housing right beside them); mode 2
//    traces every light (the game's atlas shadows ignored). Rays only for lights that add a visible amount here, at most
//    Z12RAYS_LOCAL_RAYS per pixel: the strongest light, and picks from the rest in proportion to their light whose visible
//    share scales the rest (see z12rays_rt_shade_lib.hlsli). Point lights with a small emitter give near-hard shadows; the jitter
//    across frames is TAA's.
// 2. Bounce light: the quarter-resolution irradiance the AO kernel traced this frame, upsampled with depth-aware weights
//    and added to the diffuse light info, which the deferred composite multiplies by diffColor / pi like any other light.
// 3. Own lighting (rt_own): the game's sky light is replaced by Z12RAYS's. The composite adds the game's ambient as
//    gameAmbient(N) x AO x material AO; the light info here gets AO x (sky through the open directions - gameAmbient(N)),
//    so the sum is the sky arriving from where the bounce rays found open sky (the mean open direction's irradiance) with
//    the long-range sky occlusion on every surface: glossy ones too, where the AO term must stay without it (it also
//    scales their traced reflections). AO is the game's final (denoised) term, read where the composite reads it. The
//    material's own AO multiplies only the game's part: the difference is not under it, so where both are dark (a
//    baked crease inside a tunnel) the removal is capped at 85 % of the game's sky (light info stays above minus that).
//
// Built from the player's own copy of the game's pass: tools/build-kernels.py includes z12rays_rt_shade_lib.hlsli into it before
// its main, renames the main to z12raysGameClusterLights and hooks it at its shadow lookup, after each light it adds and after the
// loop; this file includes the result and adds the bounce light and Z12RAYS's sky light after it (z12rays_shade_main).
#include "game/cluster_shade.cs.hlsl"

// the group's 8 x 8 pixels need bounce texels gid * (8 / div) - 2 .. (5 x 5 around each pixel): loaded once into group memory
// (7 x 7 at quarter resolution, 9 x 9 at half), so the filter reads no global memory per tap
groupshared float4 sGI[13][13];   // (+-4 texels: young spots take their 5 x 5 taps 2 apart, Z12RAYS_GI_YOUNG)

[numthreads(8, 8, 1)]
void z12rays_shade_main(uint3 dispatchThreadID : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID) {
    z12raysGameClusterLights(dispatchThreadID);   // (the game's light loop, with Z12RAYS's shadow rays unless rt_local_shadows is 0)
    const uint dbgf = z12raysFrame.Load(Z12RAYS_DEBUG);
    if (all(dispatchThreadID.xy == 0u) && (dbgf & (1u << 16))) {   // (the sky light and the sun's colour, for the module's log)
        const uint64_t pp = z12raysViewPass();
        if (pp != 0) {
            const uint o = 16u + z12raysFrame.Load(Z12RAYS_SAMPLE_CAP) * 36u + 1024u * 12u + 864u;
            const uint64_t shp = pp + z12raysFrame.Load(Z12RAYS_SH_OFF);
            float3 sc = 0; const float3 ts = sunDirection(pp); engineSun(pp, ts, sc);
            z12raysSamples.Store4(o, asuint(float4(evalSH9(shp, float3(0, 0, 1)), ts.z)));
            z12raysSamples.Store4(o + 16u, asuint(float4(evalSH9(shp, float3(0, 0, -1)), 0)));
            z12raysSamples.Store4(o + 32u, asuint(float4(sc, 0)));
        }
    }
    if (dbgf & 64u) { if (all(dispatchThreadID.xy < uint2(screenDimensions.xy))) lightinfoOut[dispatchThreadID.xy] = float4(4, 0, 0, 0); return; }   // (debug: is this pass's output used; uniform return)
    const uint gi = z12raysFrame.Load(Z12RAYS_GI);
    if ((gi & 1u) == 0) return;   // (uniform: before the group barrier)
    const uint2 pix = dispatchThreadID.xy;
    const uint2 full = uint2(screenDimensions.xy);
    const uint div = z12raysFrame.Load(Z12RAYS_GI_DIV) == 2u ? 2u : 4u;
    const uint2 giRes = (full + div - 1) / div;
    const uint cur = (gi >> 1) & 1u;
    const int2 base = int2(gid.xy) * int(8 / div) - 4;
    const uint tile = 8 / div + 9;
    for (uint li = gtid.y * 8 + gtid.x; li < tile * tile; li += 64) {
        const int2 q = base + int2(li % tile, li / tile);
        sGI[li / tile][li % tile] = all(q >= 0) && all(q < int2(giRes)) ? z12raysGI[cur][q] : float4(0, 0, 0, 0);   // (alpha 0: nothing accumulated there)
    }
    GroupMemoryBarrierWithGroupSync();
    if (any(pix >= full)) return;
    const float depthNdc = prepassDepth.Load(int3(pix, 0));
#ifdef BNG_USE_REVERSED_DEPTH_BUFFER
    if ((dbgf & 256u) && depthNdc <= 0.0) { lightinfoOut[pix] = float4(0, 4, 0, 0); return; }   // (debug: weight view, green = no depth here)
    if (depthNdc <= 0.0) return;
#else
    if (depthNdc >= 1.0) return;
#endif
    const float dist = length(reconstructViewPos(pix, depthNdc));
    // 5 x 5 quarter-resolution texels around this pixel: Gaussian in texels x same surface (view distance). A young spot (its
    // centre texel fewer than 8 frames old: after a load, a teleport, a camera switch, a newly revealed area) takes them 2
    // texels apart: ~4x the samples while its history fills, so it is not grainy for the first second (Z12RAYS_GI_YOUNG)
    const float2 gp = (float2(pix) + 0.5) / float(div) - 0.5;
    const int2 gc = int2(round(gp));
    const bool young = z12raysFrame.Load(Z12RAYS_GI_YOUNG) != 0 && (asuint(sGI[gc.y - base.y][gc.x - base.x].a) & 0xFFFFu) < 8u;
    const int stp = young ? 2 : 1;
    const float gk = young ? 0.35 / 4.0 : 0.35;
    float3 sum = 0, sumDir = 0;
    float wsum = 0, sumV = 0;
    [unroll] for (int y = -2; y <= 2; y++)
    [unroll] for (int x = -2; x <= 2; x++) {
        const int2 q = gc + int2(x, y) * stp;
        const int2 t = q - base;
        const float4 v = sGI[t.y][t.x];
        const float2 dq = float2(q) - gp;
        const float vd = f16tof32(asuint(v.a) >> 16);   // (view distance in the high half of alpha, frames accumulated in the low)
        const float w = (asuint(v.a) & 0xFFFFu) != 0 ? exp(-gk * dot(dq, dq)) * exp(-abs(vd - dist) / (0.03 * dist + 0.05)) : 0;
        sum += v.rgb * w; wsum += w;
        const float vt = float(asuint(v.b) & 0xFFFu) / 4095.0;   // (long-range sky visibility, open directions' mean)
        sumV += vt * w; sumDir += giOpenDir(v) * (vt * w);
    }
    if (dbgf & 256u) {   // (debug: weight found: red = weight / 25; bright green = none (the game's ambient stays); blue = texels nearby never written (age 0))
        uint empty = 0;
        [unroll] for (int y = -2; y <= 2; y++) [unroll] for (int x = -2; x <= 2; x++) { const int2 t = gc + int2(x, y) - base; empty += (asuint(sGI[t.y][t.x].a) & 0xFFFFu) == 0 ? 1u : 0u; }
        lightinfoOut[pix] = wsum < 1e-4 ? float4(0, 8, 0, 0) : float4(wsum / 25.0, 0, float(empty) / 25.0 * 8.0, 0); return;
    }
    if (dbgf & (1u << 22)) { const float4 g0 = prepassRT0.Load(int3(pix, 0)); lightinfoOut[pix] = float4(g0.w * 4.0, g0.z * 4.0, 0.0, 0); return; }   // (debug: the G-buffer: red = subsurface x4, green = perceptual roughness x4)
    if (dbgf & 16384u) { const float4 v = sGI[gc.y - base.y][gc.x - base.x]; const float V = float(asuint(v.b) & 0xFFFu) / 4095.0; lightinfoOut[pix] = float4(V, V, V, 0) * 3.0; return; }   // (debug: long-range sky visibility)
    if (wsum < 1e-4) return;
    const float3 E = sum / wsum * asfloat(z12raysFrame.Load(Z12RAYS_GI_STRENGTH));
    const float4 prev = lightinfoOut[pix];
    if (dbgf & 128u) { lightinfoOut[pix] = float4(E * 8.0, 0); return; }   // (debug: the bounce light alone, x8)
    float3 sky = 0;
    const uint64_t pass = z12raysViewPass();
    const uint aoIdx = z12raysFrame.Load(Z12RAYS_AOF_IDX);
    if (z12raysFrame.Load(Z12RAYS_OWN) != 0 && pass != 0 && aoIdx < 2u
        && dot(evalSH9(pass + z12raysFrame.Load(Z12RAYS_SH_OFF), float3(0, 0, 1)), float3(0.2126, 0.7152, 0.0722)) > 0.002) {   // (a dark sky: nothing to change)
        const float4 rt0 = prepassRT0.Load(int3(pix, 0));
        const float3 N = decodeNormalXY(rt0.xy);
        float V = saturate(sumV / wsum);
        if (rt0.w > 0.01) V = lerp(V, 1.0, asfloat(z12raysFrame.Load(Z12RAYS_FOLIAGE_OPEN)));   // (foliage: as z12rays_rt_ao.hlsl)
        const float3 nb = dot(sumDir, sumDir) > 1e-10 ? normalize(sumDir) : N;
        const float inAo = cubeShare(rt0.z);   // (pixels the AO term gives the long-range occlusion already: as z12rays_rt_ao.hlsl)
        uint aw, ah;
        const uint slot = Z12RAYS_AOF_SLOT - aoIdx;
        z12raysTex[slot].GetDimensions(aw, ah);
        const float ao = saturate(z12raysTex[slot].Load(int3(min(pix * uint2(aw, ah) / full, uint2(aw, ah) - 1), 0)).r);
        const float3 gN = gameAmbient(pass, N);
        sky = max(ao * (lerp(V, 1.0, inAo) * gameAmbient(pass, nb) - gN), -0.85 * ao * gN);
        if (dbgf & (1u << 20)) { lightinfoOut[pix] = float4(0.25 + sky * 2.0, 0); return; }   // (debug: the change to the sky light, x2 around grey)
    }
    lightinfoOut[pix] = float4(prev.rgb + E + sky, prev.a);
}
