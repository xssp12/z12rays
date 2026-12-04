// Z12RAYS ray-traced sun shadows for BeamNG: replaces the screen-space sun shadow mask pass (sunShadowMask.cs.hlsl: same
// bindings, same outputs). The game's pass evaluates the PSSM cascades (and its player-vehicle map) once per pixel into a
// single-channel mask plus the PCSS kernel radius; its bilateral blur then smooths the mask with that radius and the sun
// light (vectorLightP) multiplies by it. Here every pixel traces the sun through Z12RAYS's acceleration structure instead:
// one ray per pixel and frame toward a random point of the sun's disc (two inside penumbrae, where the 3 x 3
// neighbourhood disagrees) (its real angular size, so penumbrae widen with
// the gap between caster and receiver), alpha-tested surfaces passing light where their texture is clear, vehicle glass
// passing it, terrain met from below or inside a hole skipped. No cascades: shadows reach
// as far as the scene does. The radius output is the penumbra half-width in pixels from the nearest blocker in the
// pixel's 3 x 3 neighbourhood, so the game's blur resolves the per-pixel sampling inside penumbrae and leaves contact
// shadows sharp; TAA averages the frames.
#define main z12rays_game_sunmask_main
#include "shaders/common/postFx/sunShadowMask/sunShadowMask.cs.hlsl"
#undef main

#include "z12rays_rt_common.hlsli"

static uint g_sbInst = 0, g_sbPrim = 0, g_sbSteps = 0;   // the blocker found and the traversals it took (for the blocker recorder)
// nearest blocker toward the sun (-1: none), by closest-hit steps (debug bit 25: the A/B reference). Timed against the one
// traversal below in a tunnel (once the blocker recorder no longer dominated): 1.0-1.2 vs 0.8-0.9 ms
float sunBlockerClosest(float3 o, float3 d, EmissiveParams ep) {
    float tmin = 0.0;
    const float tmax = 20000.0;
    [loop] for (uint i = 0; i < 8; i++) {
        float t; uint inst, prim; float2 bary;
        g_sbSteps++;
        if (!traceClosest(o, d, tmin, tmax, t, inst, prim, bary)) return -1;
        // vehicles: glass lets the sun in (opacity below 0.5); the static world: only clear alpha-tested texels and terrain
        // holes pass it (building windows are shells without interiors: light through them would leak into the street)
        if (blocksLight(inst, prim, bary, d, t, ep)) { g_sbInst = inst; g_sbPrim = prim; return t; }
        tmin = t + 0.005;
    }
    return tmin;   // (still inside layers of foliage after 8 see-through texels: count it as blocked, no sparkles of sun inside shadows)
}

// a blocker toward the sun (-1: none) and its distance: the first opaque one the traversal accepts (not always the nearest;
// the penumbra width takes the nearest of the 3 x 3 neighbourhood). Every candidate's opacity tested in the one traversal:
// in a forest the closest-hit steps walked a ray through layer after layer of leaf cards, a full traversal each
float sunBlocker(float3 o, float3 d, EmissiveParams ep) {
    g_sbInst = 0xFFFFFFFFu;
    if (z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 25)) return sunBlockerClosest(o, d, ep);   // (debug bit 25: closest-hit steps, the A/B reference)
    g_sbSteps = 1;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;   // (no opacity flag: the instances say, as in occluded)
    RayDesc r; r.Origin = o; r.Direction = d; r.TMin = 0.0; r.TMax = 20000.0;
    q.TraceRayInline(z12raysScene, RAY_FLAG_NONE, 0xFF, r);
    uint seeThrough = 0;
    // far terrain (Z12RAYS_SUN_TERRAIN): the scene's distant terrain is a coarse 32 m mesh, and a low sun or moon behind a ridge put
    // whole landscapes into its shadow in one frame (the game hands the light from the sun to the moon at dusk: a new
    // direction at once), a flash the game's own shadow maps, which end long before, never show. Trees, buildings and cars
    // there still cast theirs
    const float terrMax = asfloat(z12raysFrame.Load(Z12RAYS_SUN_TERRAIN));
    while (q.Proceed()) {
        if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE) continue;
        const uint ci = Z12RAYS_CAND_INST(q), cp = Z12RAYS_CAND_PRIM(q);
        const float ct = q.CandidateTriangleRayT();
        if (terrMax > 0 && ct > terrMax && triCategory(ci, cp) == 4u) continue;
        if (blocksLight(ci, cp, q.CandidateTriangleBarycentrics(), d, ct, ep) || ++seeThrough >= 8)
            q.CommitNonOpaqueTriangleHit();   // (8 see-through texels: layers of foliage, blocked)
    }
    if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return -1.0;
    g_sbInst = Z12RAYS_HIT_INST(q); g_sbPrim = Z12RAYS_HIT_PRIM(q);
    return q.CommittedRayT();
}

// blocker recorder (always on, sampled: see the call): per recorded frame, for the vehicles' (dynamic) and the world's
// (static) triangles apart, the longest triangle edge that blocked a sun ray here and that triangle (its distance, record,
// corners, the pixel), the blocked and traced pixel counts, and how many pixels a triangle no car part can be (> 24 m) or a
// sky-sized one (> 300 m) blocked. The module logs it and clears it (samples buffer +512). One reproduction names the
// object behind a shadow artefact.
#define Z12RAYS_SUNREC_AT() (16u + z12raysFrame.Load(Z12RAYS_SAMPLE_CAP) * 36u + 1024u * 12u + 512u)
void sunRecord(bool traced, bool blocked, uint2 pix, float t, uint inst, uint prim) {
    const uint o = Z12RAYS_SUNREC_AT();
    const uint nt = WaveActiveCountBits(traced), nb = WaveActiveCountBits(blocked);
    const uint nSteps = WaveActiveSum(traced ? g_sbSteps : 0u);   // (closest-hit traversals of the first ray, all pixels of the wave)
    float e = -1.0; float3 a = 0, b = 0, c = 0;
    if (blocked && inst != 0xFFFFFFFFu) {
        const uint pb = prim * 48u;
        a = asfloat((inst == 0 ? z12raysPosStatic.Load4(pb) : z12raysPosDynamic.Load4(pb)).xyz);
        b = asfloat((inst == 0 ? z12raysPosStatic.Load4(pb + 16) : z12raysPosDynamic.Load4(pb + 16)).xyz);
        c = asfloat((inst == 0 ? z12raysPosStatic.Load4(pb + 32) : z12raysPosDynamic.Load4(pb + 32)).xyz);
        e = max(max(distance(a, b), distance(b, c)), distance(c, a));
    }
    const bool dyn = inst == 1u;
    const uint nBigDyn = WaveActiveCountBits(blocked && dyn && e > 24.0), nSky = WaveActiveCountBits(blocked && e > 300.0);
    if (WaveIsFirstLane()) {
        if (nt) z12raysSamples.InterlockedAdd(o + 12, nt);
        if (nb) z12raysSamples.InterlockedAdd(o + 8, nb);
        if (nBigDyn) z12raysSamples.InterlockedAdd(o + 16, nBigDyn);
        if (nSky) z12raysSamples.InterlockedAdd(o + 20, nSky);
        if (nSteps) z12raysSamples.InterlockedAdd(o + 24, nSteps);
    }
    {   // (blocked pixels by blocker distance: within 1 m, 1-10 m, 10-100 m, farther: a self-hit or a nearby object vs distant terrain)
        const uint c0 = WaveActiveCountBits(blocked && t < 1.0), c1 = WaveActiveCountBits(blocked && t >= 1.0 && t < 10.0);
        const uint c2 = WaveActiveCountBits(blocked && t >= 10.0 && t < 100.0), c3 = WaveActiveCountBits(blocked && t >= 100.0);
        if (WaveIsFirstLane()) {
            if (c0) z12raysSamples.InterlockedAdd(o + 160, c0);
            if (c1) z12raysSamples.InterlockedAdd(o + 164, c1);
            if (c2) z12raysSamples.InterlockedAdd(o + 168, c2);
            if (c3) z12raysSamples.InterlockedAdd(o + 172, c3);
        }
    }
    [unroll] for (uint k = 0; k < 2; k++) {   // 0: dynamic, 1: static
        const bool mine = blocked && e >= 0 && (dyn == (k == 0));
        const float me = mine ? e : -1.0;
        const float wmax = WaveActiveMax(me);
        if (wmax < 0 || me != wmax) continue;
        if (WaveActiveCountBits(true) == 0) continue;
        uint prev;
        z12raysSamples.InterlockedMax(o + k * 4, asuint(me), prev);
        if (asuint(me) <= prev) continue;
        const uint d0 = o + 32 + k * 64;
        const uint4 rec = inst == 0 ? z12raysTriStatic.Load4(prim * 48u) : z12raysTriDynamic.Load4(prim * 48u);
        z12raysSamples.Store4(d0, uint4(asuint(t), prim, pix.x | (pix.y << 16), asuint(me)));
        z12raysSamples.Store4(d0 + 16, rec);
        z12raysSamples.Store4(d0 + 32, asuint(float4(a, b.x)));
        z12raysSamples.Store4(d0 + 48, asuint(float4(b.yz, c.xy)));
    }
}


groupshared float sBlock[8][8];
groupshared float2 sPen[8][8];   // (a penumbra pixel's mask and pixel size; mask < 0: not in a penumbra)

void z12raysWrite(uint2 pix, float mask, float2 radiusPx) {   // (the PCSS variant also stores the blur radius in pixels)
#ifdef PCSS_ENABLE
    outRadius[pix] = radiusPx;
#endif
    outMask[pix] = mask;
}

[numthreads(8, 8, 1)]
void z12rays_sunmask_main(uint3 tid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID) {
    const uint mode = z12raysFrame.Load(Z12RAYS_SUN_SHADOW);
    uint64_t pass = frameAddr(Z12RAYS_PASS);
    const uint eyeOff = z12raysFrame.Load(Z12RAYS_EYE_OFF);
    if (mode == 0 || (z12raysFrame.Load(Z12RAYS_VALID) & 3u) == 0 || pass == 0 || eyeOff == 0xFFFFFFFFu) {   // (uniform: no scene yet, the game's pass)
        z12rays_game_sunmask_main(tid);
        return;
    }
    // the eye of the view this pass shades (z12raysPassForView): its rays start at this pass's positions + that eye. No candidate
    // matching (err > 0.02 NDC): the last eye that matched (a frame's shadows a little off), never another view's eye
    float viewErr; uint viewIdx;
    const uint64_t vp = z12raysPassForView(screenToWorldPos0, viewErr, viewIdx);
    const bool viewOk = vp != 0 && viewErr < 0.02;
    if (viewOk) pass = vp;
    g_viewPass = pass;   // (the helpers' camera: this pass's matched view)
    {   // a sun too dim to matter (moonlight: ~1e-5 of the day's once exposed): no rays, unshadowed. Its shadows lit next to
        // nothing at night (headlights, street lamps), cost 1-3 ms, and a low moon behind hills shadowed whole landscapes
        float3 sc; const bool es = engineSun(pass, -lightDirection, sc);
        const float sunExp = es ? dot(sc, float3(0.2126, 0.7152, 0.0722)) * emissiveParams().exposure : 1e9;
        if (sunExp < asfloat(z12raysFrame.Load(Z12RAYS_SUN_DIM))) {
            if (tid.x < (uint)rtSize.x && tid.y < (uint)rtSize.y) z12raysWrite(tid.xy, 1.0, float2(0, 0));
            return;
        }
    }
    const uint dg = Z12RAYS_SUN_DIAG_AT();
    if (all(tid.xy == 0u)) {
        z12raysSamples.Store4(dg, uint4(viewIdx, asuint(viewErr), min(z12raysFrame.Load(Z12RAYS_PASS_NCAND), 4u), viewOk ? 1u : 0u));
    }
    const uint2 pix = tid.xy;
    const bool inside = pix.x < (uint)rtSize.x && pix.y < (uint)rtSize.y;
    float mask = 1.0, blocker = -1.0, pixelW = 1.0;
    bool trace = false;
    float3 origin = 0, toSun = -lightDirection, T = 0, B = 0;
    float2 xi = 0;
    const float cone = asfloat(z12raysFrame.Load(Z12RAYS_SUN_CONE));
    float ndcDepth = 0;
    if (inside) {
        ndcDepth = prepassDepth.Load(int3(pix, 0));
#ifdef BNG_USE_REVERSED_DEPTH_BUFFER
        const bool isSky = ndcDepth <= 0.0;
#else
        const bool isSky = ndcDepth >= 1.0;
#endif
        if (!isSky) {
            const float2 uv = (float2(pix) + 0.5) * rtSize.zw;
            const float4 worldH = mul(screenToWorldPos0, float4(maskUvToNdc(uv), ndcDepth, 1));
            const float3 rel = worldH.xyz / worldH.w;   // (camera-relative)
            const float4 rt0 = prepassRT0.Load(int3(pix, 0));
            const float3 normal = decodeNormalXY(rt0.xy);
            const float subsurface = rt0.w;
            if (dot(normal, toSun) <= 0.0 && subsurface <= 0.0) mask = 0.0;   // facing away, no subsurface: unlit regardless (as the game)
            else {
                float shadowDotNL;
                float2 pixelWorld;
                const float3 sn = maskShadowNormal(pix, worldH, rel, ndcDepth, normal, shadowDotNL, pixelWorld);   // (oriented toward the sun)
                pixelW = max(min(pixelWorld.x, pixelWorld.y), 1e-5);
                const uint ro = z12raysFrame.Load(Z12RAYS_REM_OFF);
                float3 cam = rdF3(pass + eyeOff) + (ro != 0xFFFFFFFFu ? rdF3(pass + ro) : 0);
                if (!viewOk && z12raysSamples.Load(dg + 28) == 1u) cam = asfloat(z12raysSamples.Load3(dg + 16));   // (the last matching view's eye)
                const float dist = length(rel);
                origin = rel + cam + sn * (0.015 + dist * 0.0012) + toSun * (0.01 + dist * 0.0005);
                // a point of the sun's disc: stratified over each 3 x 3 pixels (the penumbra filter's window) and the frames
                const uint frame = z12raysFrame.Load(Z12RAYS_FRAME_NO);
                xi = z12raysStrat3(pix, frame);
                const float sgn = toSun.z >= 0 ? 1.0 : -1.0;
                const float aa = -1.0 / (sgn + toSun.z), bb = toSun.x * toSun.y * aa;
                T = float3(1 + sgn * toSun.x * toSun.x * aa, sgn * bb, -sgn * toSun.x); B = float3(bb, sgn + toSun.y * toSun.y * aa, -toSun.y);
                const float r = cone * sqrt(xi.x), phi = 6.28318531 * xi.y;
                const float3 d = normalize(toSun + T * (r * cos(phi)) + B * (r * sin(phi)));
                g_sbSteps = 0;
                blocker = sunBlocker(origin, d, emissiveParams());
                mask = blocker >= 0 ? 0.0 : 1.0;
                trace = true;
            }
        }
    }
    // the recorder samples: one 8x8 group in 16 (a pattern that walks over the screen) on one frame in 16. Recording every
    // group every frame (tens of thousands of waves' atomics on the same few counters, a triangle's corners read for each
    // blocked pixel) cost 55-76 ms a frame in a tunnel, where every pixel is blocked: the game ran at ~10 fps there
    {   const uint fr = z12raysFrame.Load(Z12RAYS_FRAME_NO);
        const uint2 grp = tid.xy >> 3;
        const bool recGroup = (fr & 15u) == 0u && ((grp.x + grp.y * 7u + (fr >> 4)) & 15u) == 0u;   // (uniform across the group)
        if (recGroup && (z12raysFrame.Load(Z12RAYS_DEBUG) & 512u) == 0) sunRecord(trace, trace && blocker >= 0, pix, blocker, g_sbInst, g_sbPrim); }   // (debug bit 9: recorder off)
    if (all(tid.xy == 0u) && viewOk) {
        const uint ro2 = z12raysFrame.Load(Z12RAYS_REM_OFF);
        const float3 eye = rdF3(pass + eyeOff) + (ro2 != 0xFFFFFFFFu ? rdF3(pass + ro2) : 0);
        z12raysSamples.Store3(dg + 16, asuint(eye)); z12raysSamples.Store(dg + 28, 1u);
    }
    // every frame, one pixel in 16 x 16: traced / blocked / blocked by something past 100 m / within 10 m (the module watches the
    // blocked share for a frame-to-frame jump: whole-screen sun flicker, logged and dumped with the black box)
    if (trace && (pix.x & 15u) == 8u && (pix.y & 15u) == 8u) {
        const uint o = Z12RAYS_SUNREC_AT();
        z12raysSamples.InterlockedAdd(o + 176, 1u);
        if (blocker >= 0) {
            z12raysSamples.InterlockedAdd(o + 180, 1u);
            if (blocker > 100.0) z12raysSamples.InterlockedAdd(o + 184, 1u);
            else if (blocker < 10.0) z12raysSamples.InterlockedAdd(o + 188, 1u);
        }
    }
    sBlock[gtid.y][gtid.x] = trace ? blocker : -2.0;
    GroupMemoryBarrierWithGroupSync();
    float2 radiusPx = 0;
    bool pen = false;
    if (inside && trace) {   // penumbra half-width from the nearest blocker around (lit pixels inside a penumbra get the blur too)
        float tb = blocker >= 0 ? blocker : 1e30;
        bool anyLit = blocker < 0, anyBlocked = blocker >= 0;
        [unroll] for (int y = -1; y <= 1; y++)
        [unroll] for (int x = -1; x <= 1; x++) {
            const int2 q = int2(gtid.xy) + int2(x, y);
            if (all(q >= 0) && all(q < 8)) {
                const float b = sBlock[q.y][q.x];
                if (b >= 0) { tb = min(tb, b); anyBlocked = true; } else if (b > -1.5) anyLit = true;   // (-1: traced and lit; -2: not traced)
            }
        }
        if (tb < 1e29) radiusPx = min(tb * cone / pixelW, 64.0).xx;
        if (anyLit && anyBlocked) {   // inside a penumbra: one more point of the disc, the opposite stratum (the game's blur and
                                      // TAA average the rest; three more cost a forest, dappled everywhere, 4 rays a pixel)
            const EmissiveParams ep = emissiveParams();
            const uint extra = (z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 25)) ? 3u : 1u;
            float lit = mask;
            [loop] for (uint k = 1; k <= extra; k++) {
                const float2 xk = frac(xi + (extra == 1u ? float2(0.5, 0.5) : float2(k & 1u, k >> 1) * 0.5));
                const float r = cone * sqrt(xk.x), phi = 6.28318531 * xk.y;
                const float3 d = normalize(toSun + T * (r * cos(phi)) + B * (r * sin(phi)));
                lit += sunBlocker(origin, d, ep) >= 0 ? 0.0 : 1.0;
            }
            mask = lit / float(extra + 1u);
            pen = true;
        }
    }
    // penumbra pixels take the mean of the penumbra pixels around them (3 x 3, at a similar pixel size: the same surface): two
    // disc points a pixel (interleaved gradient noise) under the game's blur left a frosted, shimmering edge on long low-sun
    // shadows (guardrail posts across a verge) and a fine diagonal pattern in distant soft shadows
    sPen[gtid.y][gtid.x] = float2(pen ? mask : -1.0, pixelW);
    GroupMemoryBarrierWithGroupSync();
    if (!inside) return;
    if (pen && (z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 25)) == 0) {
        float acc = 0, n = 0;
        const int2 q0 = clamp(int2(gtid.xy) - 1, 0, 5);   // (inside the group: a whole window, all 9 strata)
        [unroll] for (int y2 = 0; y2 < 3; y2++)
        [unroll] for (int x2 = 0; x2 < 3; x2++) {
            const int2 q = q0 + int2(x2, y2);
            if (any(q < 0) || any(q > 7)) continue;
            const float2 o = sPen[q.y][q.x];
            if (o.x >= 0 && abs(o.y - pixelW) < 0.2 * pixelW) { acc += o.x; n += 1; }
        }
        if (n > 0) mask = acc / n;
    }
    if (mode == 2) { z12raysWrite(pix, trace ? 0.5 + 0.5 * mask : mask, radiusPx); return; }   // (debug: traced pixels at half contrast)
    if (mode == 3) {   // (debug: the first ray's blocker distance: black < 1 m, 0.33 < 10 m, 0.66 < 100 m, 0.9 beyond, 1 unblocked)
        z12raysWrite(pix, !trace || blocker < 0 ? 1.0 : blocker < 1.0 ? 0.0 : blocker < 10.0 ? 0.33 : blocker < 100.0 ? 0.66 : 0.9, radiusPx); return;
    }
    z12raysWrite(pix, mask, radiusPx);
}
