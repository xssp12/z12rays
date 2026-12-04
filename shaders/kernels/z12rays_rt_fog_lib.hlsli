// The ray-traced parts of Z12RAYS's fog lighting (see z12rays_rt_fog.hlsl), included into the game's fog pass by tools/build-kernels.py
// right before its main, after the game's own includes (fog.h.hlsl: computeSceneFog, SceneLitFogParams, fogData, ...).
#include "z12rays_rt_common.hlsli"

// the fog sample's stratum: a 4 x 4 Bayer matrix, whose two checkerboard halves hold 0..7 and 8..15, so the tracing half of
// any 4 x 4 window (the filter's footprint) holds each of 8 strata once and its average is a stratified 8-sample estimate.
// (Interleaved gradient noise here, thresholded wherever the ray passes from sunlit into shaded fog, drew fine diagonal lines
// in the haze and the sky that TAA could not average while the camera moved.)
static const uint kFogBayer[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };
float z12raysFogXi(uint2 p, uint frame) {
    const uint s = kFogBayer[(p.y & 3u) * 4u + (p.x & 3u)] & 7u;
    uint h = p.x * 0x8da6b343u ^ p.y * 0xd8163841u ^ frame * 0xcb1ab31fu; h ^= h >> 15; h *= 0x2c1b3c6du; h ^= h >> 12;
    const float jitter = float(h >> 8) * (1.0 / 16777216.0);   // (within the stratum)
    return frac((float(s) + jitter) * 0.125 + float((frame * 2654435769u) >> 8) * (1.0 / 16777216.0));   // (rotated per frame: golden ratio, fixed point)
}

// sun visibility from a fog sample: near the camera as the sun shadows (leaves' clear texels pass light); far out one
// opaque ray (alpha texels make no visible difference to haze hundreds of metres away)
bool fogSunVisible(float3 p, float3 toSun, float dist) {
    if (dist < 150.0) return !occluded(p + toSun * 0.05, toSun, 3000.0);
    RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
    RayDesc r; r.Origin = p + toSun * 0.05; r.Direction = toSun; r.TMin = 0.02; r.TMax = 3000.0;
    q.TraceRayInline(z12raysScene, RAY_FLAG_NONE, 0xFF, r);
    q.Proceed();
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return true;
    return terrainHole(Z12RAYS_HIT_INST(q), Z12RAYS_HIT_PRIM(q), q.CommittedTriangleBarycentrics(), toSun);
}

// one engine light's radiance at P scattered toward the camera (rayDir: camera -> P): the engine's attenuation, spot cone and
// beam cookie as at surfaces, x the fog's phase function. l / dist: toward the light. 0 outside its range or cone
float3 lampFogRadiance(uint64_t L, float3 P, float3 rayDir, float g, float exposure, out float3 l, out float dist) {
    const float3 toL = rdF3(L) - P;
    const float d2 = max(dot(toL, toL), 0.0025);   // (5 cm: the floor localFogLight's sampling puts on the ray's distance to the light)
    dist = sqrt(d2);
    l = toL / dist;
    const float tt = d2 * rdF(L + 28);   // invRadiusSq
    if (tt >= 1) return 0;
    const float window = saturate(1 - tt * tt);
    float atten = window * window / d2;
    const float4 sp = rdF4(L + 48);      // spotCosOuter, spotInvFalloff, lightType, cookieIndex
    if (sp.z > 0.5) {
        const float cosAng = dot(-l, rdF3(L + 16));
        if (cosAng < sp.x) return 0;
        atten *= saturate((cosAng - sp.x) * sp.y);
    }
    float4 col = rdF4(L + 32);
    const int cookie = int(sp.w);
    if (cookie >= 0 && cookie < 8 && (z12raysFrame.Load(Z12RAYS_COOKIES) & (1u << cookie)) != 0) {
        float2 cuv;
        if (sp.z > 0.5) {
            const float4 pc = rdF4(L + 96) * P.x + rdF4(L + 112) * P.y + rdF4(L + 128) * P.z + rdF4(L + 144);
            cuv = pc.xy / pc.w * 0.5 + 0.5;
            cuv.y = 1 - cuv.y;
        } else cuv = (rdF3(L + 96) * -l.x + rdF3(L + 112) * -l.y + rdF3(L + 128) * -l.z).xy;
        const float3 tint = z12raysTex[Z12RAYS_COOKIE_SLOT + cookie].SampleLevel(z12raysSampler, saturate(cuv), 0).rgb;
        atten *= max(tint.r, max(tint.g, tint.b));
        col.rgb *= tint;
    }
    return atten > 0 ? col.rgb * (atten * col.a * exposure * sceneLitFogHgPhase(dot(rayDir, l), g)) : 0;
}

// the part of the ray eye + d t, t in [t0, t1], inside a spot light's cone (apex c, axis a, cos of the half angle cosA): the
// boundaries where the ray crosses the cone's surface split the span; the hull of the parts inside the forward cone is kept.
// False if no part is inside
bool clipToCone(float3 eye, float3 d, float3 c, float3 a, float cosA, inout float t0, inout float t1) {
    const float3 v = eye - c;
    const float va = dot(v, a), da = dot(d, a), c2 = cosA * cosA;
    const float A = da * da - c2, B = 2.0 * (va * da - c2 * dot(v, d)), C = va * va - c2 * dot(v, v);
    float b[4] = { t0, t1, t1, t1 };
    uint nb = 2;
    if (abs(A) > 1e-8) {
        const float disc = B * B - 4.0 * A * C;
        if (disc >= 0) {
            const float sq = sqrt(disc);
            const float r0 = (-B - sq) / (2.0 * A), r1 = (-B + sq) / (2.0 * A);
            if (r0 > t0 && r0 < t1) b[nb++] = r0;
            if (r1 > t0 && r1 < t1) b[nb++] = r1;
        }
    } else if (abs(B) > 1e-8) { const float r = -C / B; if (r > t0 && r < t1) b[nb++] = r; }
    for (uint i = 1; i < nb; i++) for (uint j = i; j > 0 && b[j] < b[j - 1]; j--) { const float x = b[j]; b[j] = b[j - 1]; b[j - 1] = x; }
    float lo = 1e30, hi = -1e30;
    for (uint i = 0; i + 1 < nb; i++) {
        const float m = 0.5 * (b[i] + b[i + 1]);
        const float3 q = v + d * m;
        if (dot(q, a) > 0 && dot(q, a) * dot(q, a) >= c2 * dot(q, q)) { lo = min(lo, b[i]); hi = max(hi, b[i + 1]); }
    }
    if (hi <= lo) return false;
    t0 = lo; t1 = hi;
    return true;
}

// the engine's local lights scattered by the fog along the view ray (eye -> eye + rayDir * len), as in-scattered radiance
// per unit of the ray's in-scattered fraction (the caller multiplies by it and by the fog's albedo). Of the first 16 lights of
// the selection, the 8 with the most light along this ray (their inverse-square falloff integrated over the part of the ray
// they can light: inside the range sphere, and the cone for spot lights). The selection orders by the distance of each
// light's sphere from the camera, so every light around the camera ties at the front in no fixed order: in a lit street at
// night the first 8 were a different few from frame to frame, halos and the car's own beams coming and going. Each of the 8
// is sampled at one distance drawn equiangularly for it (pdf ~ 1 / distance^2 to the light: the falloff cancels, so a sample
// beside a lamp is no brighter than any other; drawn in proportion to the fog's in-scattering instead, such samples were rare
// and huge: blocky bright specks over the night sky), dimmed by the fog between it and the lamp, and gets one shadow ray,
// ending short of the lamp, unless its share of the pixel is under 0.1 % of white (after exposure). The fog's extinction at
// a sample is the transmittance's slope there. (One light per pixel, drawn in proportion to its unshadowed share, left a
// coarse grain over a lamp-lit street in thick fog: neighbouring pixels drew different lamps. Every light costs about 1 ms
// more in thick fog.) u: the stratified random number for the distance (rotated by the golden ratio from light to light);
// albedoLum: the fog's albedo luminance (the skip test)
float3 localFogLight(float3 eye, float3 rayDir, float len, float fogAmount, float g, float exposure, float u, float albedoLum) {
    const uint64_t list = frameAddr(Z12RAYS_LIGHT_LIST), sel = frameAddr(Z12RAYS_LIGHT_SEL);
    if (list == 0 || sel == 0 || fogAmount <= 0) return 0;
    const uint n = min(rdU(sel), 16u);
    float w[16], seg0[16], seg1[16];
    for (uint k = 0; k < n; k++) {   // each light's part of the ray and its unshadowed weight along it
        const uint64_t L = list + uint64_t(rdU(sel + 16 + k * 4)) * 160;
        const float3 c = rdF3(L) - eye;
        const float delta = dot(c, rayDir), D = max(length(c - rayDir * delta), 0.05);
        const float R2 = 1.0 / max(rdF(L + 28), 1e-8);   // (invRadiusSq: the engine's attenuation reaches 0 at its radius)
        const float half = sqrt(max(R2 - D * D, 0.0));
        seg0[k] = max(delta - half, 0.0); seg1[k] = min(delta + half, len);
        w[k] = 0;
        if (seg1[k] <= seg0[k]) continue;
        const float4 sp = rdF4(L + 48);   // (spot: and inside its cone; the cone's soft edge and the cookie stay in the sample)
        if (sp.z > 0.5 && !clipToCone(eye, rayDir, rdF3(L), rdF3(L + 16), sp.x, seg0[k], seg1[k])) continue;
        const float4 col = rdF4(L + 32);
        w[k] = max(dot(col.rgb, float3(0.2126, 0.7152, 0.0722)) * col.a * (atan((seg1[k] - delta) / D) - atan((seg0[k] - delta) / D)) / D, 0.0);
    }
    // an upper bound on a light's share of this pixel, from its weight: the falloff integral (in w) x the brightest the phase
    // function gets x the ray's mean extinction x exposure x albedo (no shadow, window, cookie). Once the strongest light left is
    // under 0.05 % of white, nothing left shows: in thin haze (clear weather) most pixels stop here before any work
    const float bound = max(sceneLitFogHgPhase(1.0, g), sceneLitFogHgPhase(-1.0, g)) * (-log(max(1.0 - fogAmount, 1e-6)) / max(len, 1e-3)) * exposure * albedoLum;   // (the phase's peak: forward for g > 0, back for g < 0)
    float3 sum = 0;
    for (uint m = 0; m < 8; m++) {
        uint k = 16u; float best = 0;
        for (uint j = 0; j < n; j++) if (w[j] > best) { best = w[j]; k = j; }
        if (k == 16u || best * bound < 0.0005) break;
        w[k] = 0;
        const uint64_t L = list + uint64_t(rdU(sel + 16 + k * 4)) * 160;
        const float3 lpos = rdF3(L), c = lpos - eye;
        const float delta = dot(c, rayDir), D = max(length(c - rayDir * delta), 0.05);
        const float ta = atan((seg0[k] - delta) / D), tb = atan((seg1[k] - delta) / D);
        if (tb - ta <= 1e-6) continue;
        const float t = clamp(delta + D * tan(lerp(ta, tb, frac(u + float(m) * 0.618034))), seg0[k], seg1[k]);
        const float pdf = D / ((tb - ta) * (D * D + (t - delta) * (t - delta)));
        const float3 P = eye + rayDir * t;
        float3 l; float dist;
        const float3 rad = lampFogRadiance(L, P, rayDir, g, exposure, l, dist);
        if (all(rad <= 0)) continue;
        const float h = max(0.25, t * 0.01);
        const float t0 = max(t - h, 0.0), t1 = min(t + h, len);
        const float sigmaT = max(saturate(computeSceneFog(eye, eye + rayDir * t0, fogData.x, fogData.z)) - saturate(computeSceneFog(eye, eye + rayDir * t1, fogData.x, fogData.z)), 0.0)
                           / max(t1 - t0, 1e-4);   // (the in-scattering density at t: extinction x transmittance from the eye)
        if (sigmaT <= 0) continue;
        const float3 e = rad * (sigmaT / pdf) * saturate(computeSceneFog(P, lpos, fogData.x, fogData.z));   // (the fog between the lamp and the sample dims it too)
        if (dot(e, float3(0.2126, 0.7152, 0.0722)) * albedoLum < 0.001) continue;   // (under 0.1 % of white in the pixel: no ray)
        if (occluded(P, l, max(dist - lampGap(dist, rdF(L + 72) > 0 && rdF(L + 92) == 0), 0.05))) continue;
        sum += e;
    }
    return sum / fogAmount;
}

groupshared float4 sFogVis[8][8];
groupshared float2 sFogDW[8][8];   // (the pixel's depth, and 1 where it traced a sample this frame)

// Z12RAYS's fog this frame (uniform: the switch and the scene's readiness); off, the game's pass runs as it is
bool z12raysFogOn() { return z12raysFrame.Load(Z12RAYS_FOG_RT) != 0 && (z12raysFrame.Load(Z12RAYS_VALID) & 3u) != 0; }

// The height fog's in-scattering with the sun's ray-traced visibility along the view ray and the local lights' light (the
// game's: the full sun everywhere, no local lights). Every thread of the group calls it (a group barrier inside), inside
// the image or not. inScatter: the game's height-fog in-scattering in, Z12RAYS's out. True when a debug view has written the
// pixel (the pass ends there).
bool z12raysFogPass(bool inside, uint2 storePos, uint2 gtid, float depth, float3 worldPos, SceneLitFogParams litParams,
                float heightTransmittance, inout float3 inScatter) {
    const uint mode = z12raysFrame.Load(Z12RAYS_FOG_RT);
    // the sun's share of the height fog's in-scattering, and its visibility along the ray: half the pixels trace (a
    // checkerboard alternating per frame), the others take their horizontal neighbour's sample (TAA averages both)
    const float fogAmount = 1.0 - heightTransmittance;
    const bool fogThere = inside && fogAmount > 0.002;
    const bool fogLit = fogThere && dot(litParams.sunRadiance, 1) > 0;
    const uint frame = z12raysFrame.Load(Z12RAYS_FRAME_NO);
    const bool tracer = ((storePos.x + storePos.y + frame) & 1u) == 0;
    float vis = 1.0;
    float3 local = 0;   // the local lights' fog light at the sample (x albedo, phase), per unit of in-scattered fraction
    if (fogThere && tracer) {
        // the point where the in-scattering seen so far reaches xi of the total: T(eye, x) = 1 - xi (1 - T)
        const float xi = z12raysFogXi(storePos, frame);
        const float target = 1.0 - xi * fogAmount;
        float lo = 0.0, hi = 1.0;
        [unroll] for (uint i = 0; i < 10; i++) {   // (the fog thickens with distance: T falls monotonically along the ray)
            const float mid = 0.5 * (lo + hi);
            const float tm = saturate(computeSceneFog(eyePosWorld, lerp(eyePosWorld, worldPos, mid), fogData.x, fogData.z));
            if (tm > target) lo = mid; else hi = mid;
        }
        const float u = 0.5 * (lo + hi);
        const float3 p = lerp(eyePosWorld, worldPos, u);
        const float sunExp = dot(max(litParams.sunRadiance, 0.0), float3(0.2126, 0.7152, 0.0722)) * emissiveParams().exposure;
        const float3 sunDir = gameFogSunDirection;
        if (fogLit && mode != 5 && sunExp >= asfloat(z12raysFrame.Load(Z12RAYS_SUN_DIM)) && dot(sunDir, sunDir) > 1e-12)   // (rt_fog 5: no sun rays; a sun
            vis = fogSunVisible(p, normalize(sunDir), u * length(worldPos - eyePosWorld)) ? 1.0 : 0.0;           //  too dim to matter, moonlight: none, as the sun mask)
        if (mode != 4) {   // (rt_fog 4: no local lights in the fog. Every fog pixel: a per-pixel threshold on the fog in front of
                           // the surface, 5 %, drew a hard ring on the road around the camera where it was crossed once the
                           // car's own lights lit the fog; the 0.1 % rule in localFogLight skips the rays that would not show)
            const EmissiveParams ep = emissiveParams();
            const float len = length(worldPos - eyePosWorld);
            const float3 alb = max(litParams.albedo, 0.0);
            local = alb * localFogLight(eyePosWorld, (worldPos - eyePosWorld) / max(len, 1e-4), len, fogAmount, litParams.phaseG,
                                        ep.exposure, frac(xi + 0.5), dot(alb, float3(0.2126, 0.7152, 0.0722)));
        }
    }
    sFogVis[gtid.y][gtid.x] = float4(local, vis);
    sFogDW[gtid.y][gtid.x] = float2(depth, fogThere && tracer ? 1.0 : 0.0);
    GroupMemoryBarrierWithGroupSync();
    if (!fogThere) return false;
    // each pixel takes the traced samples of the 4 x 4 window around it (kept inside the group, so every pixel has a whole
    // window: all 8 strata), those at a similar depth: one sample a pixel is a coin toss wherever the ray passes both sunlit
    // and shaded fog (through branches, over shaded ground). Shafts are broad: a few pixels of averaging take nothing from them
    float4 acc = 0; float wsum = 0;
    const float tol = max(depth * 0.05, 1e-4);
    const int2 q0 = clamp(int2(gtid) - 2, 0, 4);
    [unroll] for (int dy = 0; dy < 4; dy++)
    [unroll] for (int dx = 0; dx < 4; dx++) {
        const int2 q = q0 + int2(dx, dy);
        const float2 dw = sFogDW[q.y][q.x];
        const float w = dw.y * saturate(1.0 - abs(dw.x - depth) / tol);
        acc += w * sFogVis[q.y][q.x]; wsum += w;
    }
    if (wsum > 1e-3) { vis = acc.a / wsum; local = acc.rgb / wsum; }
    else if (!tracer) { const float4 o = sFogVis[gtid.y][gtid.x ^ 1u]; vis = o.a; local = o.rgb; }   // (the pair partner in the row traced this frame)
    inScatter += local * fogAmount;   // (expected local in-scattering: fraction scattered x the light at the drawn point)
    if (mode == 3) { pfxOut[storePos] = float4(local * fogAmount, 1); return true; }   // (debug: the local lights' fog light alone)
    if (fogLit) {
        if (mode == 2) { pfxOut[storePos] = float4(float3(1.0 - vis, vis, 0) * fogAmount * 8, 1); return true; }   // (debug: green lit, red shadowed)
        SceneLitFogParams sunOnly = litParams;
        sunOnly.ambientScale = 0;
        inScatter += computeSceneLitFogRadiance(worldPos - eyePosWorld, sunOnly) * fogAmount * (vis - 1.0);   // (the game's sun part, kept only where the sample sees the sun)
    }
    return false;
}
