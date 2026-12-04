// Z12RAYS tone mapping for BeamNG: replaces the HDR combine pass (postFx/hdr/combinePass.cs.hlsl, the BNG_COCONUT path: same
// bindings, same output) to change one thing, how strongly the picture adapts locally.
//
// The game renders pre-exposed (the global exposure is in the lighting) and its combine pass applies a local exposure
// from a bilateral grid of the scene's log luminance (localExposure.h.hlsl: base = edge-aware blur, detail = the rest; the
// base's contrast around middle grey is scaled, the detail kept), then bloom, the tone curve and the output encoding.
// A human eye adapts locally far more than one global exposure allows: from the driver's seat on a sunny day the sunlit
// street, the shaded facades and the dark cabin are all readable at once, while a single exposure leaves one of them
// white or black. Mode 2 sets the base contrast from Z12RAYS's constants (shadows and highlights compressed toward middle
// grey, detail at full or slightly raised strength), like the eye's local adaptation; mode 1 keeps the game's settings
// (for A/B; Z12RAYS's night vision still applies unless rt_tm_mesopic is 0). Debug bit 16: thread 0 writes the game's settings to the samples buffer for the log.
//
// Night vision (Z12RAYS_TM_MESOPIC): below a few cd/m^2 the eye's rods take over from the cones (mesopic, then scotopic vision
// under ~0.001 cd/m^2): colours fade, reds go dark before blues (Purkinje shift) and what is left looks bluish grey. The
// engine lights in photometric units (its sun is ~1e5 lux in the light buffer), so the scene luminance around a pixel is the
// combine pass's blurred log luminance divided by the exposure; the cones' share follows it (or the pixel's own luminance,
// when brighter: a small light is seen in colour) from 3 cd/m^2 (all cones) down to 0.003 (all rods). Rod signal: scotopic luminance from CIE XYZ (Larson et al. 1997: V = Y (1.33 (1 + (Y + Z) / X) -
// 1.68)), scaled to match photopic luminance for a neutral grey, tinted as rod vision is seen.
#define main z12rays_game_combine_main
#include "shaders/common/postFx/hdr/combinePass.cs.hlsl"
#undef main

#include "z12rays_rt_common.hlsli"

#define Z12RAYS_TONEMAP     444   // uint: 1 the game's local exposure settings, 2 Z12RAYS's (below)
#define Z12RAYS_TM_SHADOW   448   // float: base contrast below middle grey (1 = none; < 1 lifts shadows toward middle grey)
#define Z12RAYS_TM_HIGH     452   // float: base contrast above middle grey (< 1 compresses highlights)
#define Z12RAYS_TM_DETAIL   456   // float: detail strength (1 = as is)
#define Z12RAYS_TM_BLUR     460   // float: blend of the bilateral base toward the plain blurred one (0..1)
#define Z12RAYS_TM_MESOPIC  468   // uint: 1 = night vision (rods) below photopic light levels
#define Z12RAYS_TM_HUE      496   // float: saturated lights past the display's peak keep their colour (0 = the curve's bleaching, 1 = full)
#define Z12RAYS_TM_RED      504   // float: red signal lights (tail, brake, traffic) pulled to a real signal red (0 = as authored, 1 = full)
#define Z12RAYS_TM_PROBE    500   // uint: x | y << 16: debug bit 16 logs this pixel before and after the curve (0 = none)

// Signal red (Z12RAYS_TM_RED): a car's red lamps (tail, brake, fog), red traffic lights and the like are
// LEDs or filtered lamps whose colour lies outside Rec.709, where the game authors them: a vehicle's red signal colour must
// lie at CIE y <= 0.335, z <= 0.008 (ECE R48), x >= ~0.66, beyond Rec.709's red primary (0.64, 0.33); the game's tail lights
// are 0.59, 0.35, an orange red. Saturated colours in the red hue window (from a little purple of Rec.709 red to a little
// orange of it; amber turn signals and sodium lamps, ~20 degrees round toward yellow, stay out) are pulled toward the DCI-P3
// red primary (0.680, 0.320: a red LED's colour, in the signal box, inside an HDR display's gamut) at the same luminance,
// on HDR10 with the GT7 curve: in Rec.709 terms with negative green and blue (the curve works in Rec.2020, where it is
// positive; the output is encoded unclamped). Elsewhere (SDR, scRGB, other curves) toward Rec.709's red primary, the
// nearest red those outputs have.
float3 z12raysSignalRed(float3 rgb, float w, bool p3) {
    const float3 p = max(rgb, 0.0);
    const float m = max(p.r, max(p.g, p.b)), n = min(p.r, min(p.g, p.b));
    if (w <= 0.0 || m <= 0.0 || p.r < m) return rgb;   // (red must be the largest channel)
    const float X = dot(p, float3(0.4124, 0.3576, 0.1805)), Y = dot(p, float3(0.2126, 0.7152, 0.0722)), Z = dot(p, float3(0.0193, 0.1192, 0.9505));
    const float sum = max(X + Y + Z, 1e-9);
    const float ang = degrees(atan2(Y / sum - 0.3290, X / sum - 0.3127));   // hue angle round D65 in xy (Rec.709 red: 0, amber: ~20)
    const float k = w * smoothstep(0.7, 0.95, (m - n) / m) * smoothstep(-30.0, -20.0, ang) * (1.0 - smoothstep(8.0, 13.0, ang));
    return lerp(rgb, p3 ? float3(1.2249, -0.0419, -0.0196) * (Y / 0.2290) : float3(Y / 0.2126, 0, 0), k);   // (P3 red in linear Rec.709: luminance 0.2290)
}

// (debug, rt_debug_flags 64: the ray-traced scene's colour as the camera sees it, in place of the image. Each pixel's camera
// ray, from the view the AO pass published this frame, through the scene as the mirrors look (glass and clear texels passed,
// road decal stacks blended in the game's order): what the traced scene holds where the game draws, view for view)
float4x4 z12raysInverse(float4x4 m) {
    const float a00 = m[0][0], a01 = m[0][1], a02 = m[0][2], a03 = m[0][3], a10 = m[1][0], a11 = m[1][1], a12 = m[1][2], a13 = m[1][3];
    const float a20 = m[2][0], a21 = m[2][1], a22 = m[2][2], a23 = m[2][3], a30 = m[3][0], a31 = m[3][1], a32 = m[3][2], a33 = m[3][3];
    const float b00 = a00 * a11 - a01 * a10, b01 = a00 * a12 - a02 * a10, b02 = a00 * a13 - a03 * a10, b03 = a01 * a12 - a02 * a11;
    const float b04 = a01 * a13 - a03 * a11, b05 = a02 * a13 - a03 * a12, b06 = a20 * a31 - a21 * a30, b07 = a20 * a32 - a22 * a30;
    const float b08 = a20 * a33 - a23 * a30, b09 = a21 * a32 - a22 * a31, b10 = a21 * a33 - a23 * a31, b11 = a22 * a33 - a23 * a32;
    const float det = b00 * b11 - b01 * b10 + b02 * b09 + b03 * b08 - b04 * b07 + b05 * b06;
    const float4x4 r = float4x4(
        a11 * b11 - a12 * b10 + a13 * b09, a02 * b10 - a01 * b11 - a03 * b09, a31 * b05 - a32 * b04 + a33 * b03, a22 * b04 - a21 * b05 - a23 * b03,
        a12 * b08 - a10 * b11 - a13 * b07, a00 * b11 - a02 * b08 + a03 * b07, a32 * b02 - a30 * b05 - a33 * b01, a20 * b05 - a22 * b02 + a23 * b01,
        a10 * b10 - a11 * b08 + a13 * b06, a01 * b08 - a00 * b10 - a03 * b06, a30 * b04 - a31 * b02 + a33 * b00, a21 * b02 - a20 * b04 - a23 * b00,
        a11 * b07 - a10 * b09 - a12 * b06, a00 * b09 - a01 * b07 + a02 * b06, a31 * b01 - a30 * b03 - a32 * b00, a20 * b03 - a21 * b01 + a22 * b00);
    return r / det;
}
// (debug, with 64: a pixel's road decal stack to the module's log, the pixel at x / 256 and y / 256 of the screen in bits 12-19
// and 20-27: its layers topmost first, draw order (bit 30: narrow), coverage, visibility, colour; +1024 past the probe slot)
void z12raysDebugStackProbe(float3 origin, float3 dir) {
    const uint o = 16u + z12raysFrame.Load(Z12RAYS_SAMPLE_CAP) * 36u + 1024u * 12u + 1024u;
    float t; uint inst, prim; float2 bary;
    if (!traceClosest(origin, dir, 0.0, 5000.0, t, inst, prim, bary)) { z12raysSamples.Store(o, 0u); return; }
    if (inst != 0 || !triDecal(inst, prim)) {   // no road decal: every static surface within 1 m along the ray (overlays, the surface under
        uint sp[8]; float2 sb[8]; float st[8]; uint n = 0;   // them), 100 + their count; each: triangle, opacity, albedo luminance, metres past the first, road decal, kind
        RayQuery<RAY_FLAG_FORCE_NON_OPAQUE> q;
        RayDesc r; r.Origin = origin; r.Direction = dir; r.TMin = max(t - 0.01, 0.0); r.TMax = t + 1.0;
        q.TraceRayInline(z12raysScene, RAY_FLAG_NONE, 0xFF, r);
        while (q.Proceed()) {
            if (Z12RAYS_CAND_INST(q) != 0) continue;
            const float tc = q.CandidateTriangleRayT();
            if (n == 8 && st[7] <= tc) continue;
            uint i = min(n, 7u);
            [loop] while (i > 0 && st[i - 1] > tc) { sp[i] = sp[i - 1]; sb[i] = sb[i - 1]; st[i] = st[i - 1]; i--; }
            sp[i] = Z12RAYS_CAND_PRIM(q); sb[i] = q.CandidateTriangleBarycentrics(); st[i] = tc;
            n = min(n + 1, 8u);
        }
        z12raysSamples.Store(o, 100u + n);
        for (uint k = 0; k < n; k++) {
            const Surface sl = hitSurface(0, sp[k], sb[k], dir, st[k], (EmissiveParams)0, true);
            z12raysSamples.Store3(o + 4 + k * 24, uint3(sp[k], asuint(sl.opacity), asuint(dot(sl.albedo, float3(0.2126, 0.7152, 0.0722)))));
            z12raysSamples.Store3(o + 16 + k * 24, uint3(asuint(st[k] - t), triDecal(0, sp[k]) ? 1u : 0u, sl.kind));
        }
        return;
    }
    // every road decal surface within 1 m along the ray (not just the stack's 3 cm window), nearest first: how far below the
    // first hit, draw order, coverage, visibility, brightness, triangle
    uint lp[8]; float2 lb[8]; float lt[8]; uint lo[8]; uint n = 0;
    {
        RayQuery<RAY_FLAG_FORCE_NON_OPAQUE> q;
        RayDesc r; r.Origin = origin; r.Direction = dir; r.TMin = max(t - 0.01, 0.0); r.TMax = t + 1.0;
        q.TraceRayInline(z12raysScene, RAY_FLAG_NONE, 0xFF, r);
        while (q.Proceed()) {
            if (Z12RAYS_CAND_INST(q) != 0) continue;
            const uint p = Z12RAYS_CAND_PRIM(q);
            if (!triDecal(0, p)) continue;
            const float tc = q.CandidateTriangleRayT();
            if (n == 8 && lt[7] <= tc) continue;
            uint i = min(n, 7u);
            [loop] while (i > 0 && lt[i - 1] > tc) { lp[i] = lp[i - 1]; lb[i] = lb[i - 1]; lt[i] = lt[i - 1]; lo[i] = lo[i - 1]; i--; }
            lp[i] = p; lb[i] = q.CandidateTriangleBarycentrics(); lt[i] = tc; lo[i] = z12raysTriStatic.Load(p * 48u + 40);
            n = min(n + 1, 8u);
        }
    }
    z12raysSamples.Store(o, n);
    for (uint k = 0; k < n; k++) {
        g_decalBlend = true;
        const Surface sl = hitSurface(0, lp[k], lb[k], dir, lt[k], (EmissiveParams)0, true);
        g_decalProbe = 2u;
        const Surface sv = hitSurface(0, lp[k], lb[k], dir, lt[k], (EmissiveParams)0, true);
        g_decalProbe = 0u;
        g_decalBlend = false;
        if (((z12raysFrame.Load(Z12RAYS_DEBUG) >> 8) & 15u) >= 10u) {   // (sub-view 10: the material's own data instead; 11: its maps at full detail)
            g_decalProbe = ((z12raysFrame.Load(Z12RAYS_DEBUG) >> 8) & 15u) == 11u ? 5u : 4u;
            const Surface sm = hitSurface(0, lp[k], lb[k], dir, lt[k], (EmissiveParams)0, true);
            g_decalProbe = 0u;
            z12raysSamples.Store3(o + 4 + k * 24, uint3(lo[k], asuint(sm.opacity), uint(sm.emissive.x) | (uint(sm.emissive.y) << 12) | (uint(sm.emissive.z) << 22)));
            if (g_decalProbe == 0u && ((z12raysFrame.Load(Z12RAYS_DEBUG) >> 8) & 15u) == 11u) z12raysSamples.Store3(o + 16 + k * 24, uint3(asuint(sm.albedo.x), uint(sm.albedo.y), uint(sm.albedo.z)));
            else z12raysSamples.Store3(o + 16 + k * 24, uint3(asuint(dot(sm.albedo, float3(0.2126, 0.7152, 0.0722))), asuint(sm.metallic), asuint(sm.coatRoughness)));
            continue;
        }
        z12raysSamples.Store3(o + 4 + k * 24, uint3(lo[k], asuint(sl.opacity), asuint(sv.albedo.x)));
        z12raysSamples.Store3(o + 16 + k * 24, uint3(asuint(dot(sl.albedo, float3(0.2126, 0.7152, 0.0722))), asuint((lt[k] - t) * abs(dir.z)), z12raysTriStatic.Load(lp[k] * 48u + 44)));   // (the record's distance fade, raw)
    }
}
float3 z12raysDebugSceneView(float2 uv, bool probe) {
    const uint o = Z12RAYS_LIT_VIEW_AT();
    const float4x4 m = float4x4(asfloat(z12raysSamples.Load4(o)), asfloat(z12raysSamples.Load4(o + 16)), asfloat(z12raysSamples.Load4(o + 32)), asfloat(z12raysSamples.Load4(o + 48)));
    const float3 off = asfloat(z12raysSamples.Load4(o + 64)).xyz;
    const float4x4 inv = z12raysInverse(m);
    const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    const float4 pn = mul(inv, float4(ndc, 1.0, 1.0)), pf = mul(inv, float4(ndc, 0.01, 1.0));   // (reversed depth: 1 near)
    const float3 a = pn.xyz / pn.w, b = pf.xyz / pf.w;
    const float3 dir = normalize(b - a);
    const float3 origin = a - off + asfloat(z12raysSamples.Load3(o + 96));   // (the view's own camera)
    if (probe) z12raysDebugStackProbe(origin, dir);
    const float3 sky = float3(0.25, 0.35, 0.6);
    float t; uint inst, prim; float2 bary;
    if (!traceClosest(origin, dir, 0.0, 5000.0, t, inst, prim, bary)) return sky;
    const EmissiveParams ep = emissiveParams();
    // (sub-views, bits 8-11: 1 the road decal stack's coverage, 2 its top layer alone (magenta: clear), 3 how many layers it
    // has (1 red, 2 yellow, 3 green, 4 cyan, 5+ blue), 4 the top layer's draw order as a colour, 5 no road decals, 6 the top
    // layer's opacity, 7 the same without its visibility, 8 its visibility, 9 its UVs; with a probe pixel, 10 and 11 log the
    // layers' material data and their maps at full detail instead)
    const uint sub = (z12raysFrame.Load(Z12RAYS_DEBUG) >> 8) & 15u;
    if (sub >= 2u && sub != 5u && inst == 0 && triDecal(inst, prim)) {
        uint lp[8]; float2 lb[8]; float lt[8]; uint lo[8];
        const uint n = roadDecalLayers(origin, dir, t, lp, lb, lt, lo);
        if (sub == 3u) return n >= 5u ? float3(0, 0, 1) : n == 4u ? float3(0, 1, 1) : n == 3u ? float3(0, 1, 0) : n == 2u ? float3(1, 1, 0) : n == 1u ? float3(1, 0, 0) : (float3)0;
        if (n == 0u) return float3(0.2, 0, 0.2);
        g_decalBlend = true;
        g_decalProbe = sub == 7u ? 1u : sub == 8u ? 2u : sub == 9u ? 3u : 0u;
        const Surface s0 = hitSurface(0, lp[0], lb[0], dir, lt[0], ep, true);
        g_decalProbe = 0u;
        g_decalBlend = false;
        if (sub >= 7u) return sub == 7u ? (float3)s0.opacity : s0.albedo;
        if (sub == 4u) { const uint h = (lo[0] & 0x3FFFFFFFu) * 2654435761u; return float3(h & 255u, (h >> 8) & 255u, (h >> 16) & 255u) / 255.0 * ((lo[0] >> 30) & 1u ? 1.0 : 0.4); }
        if (sub == 6u) return (float3)s0.opacity;
        return s0.opacity > 0.02 ? s0.albedo : float3(1, 0, 1);
    }
    float tTotal = t;
    float3 decAlb = 0; float decW = 1; float stackEnd = -1; bool stackTop = false;
    [loop] for (uint step = 0, skip = 0; step < 12 && skip < 6; step++) {
        const bool dec = inst == 0 && triDecal(inst, prim);
        if (dec && tTotal <= stackEnd) { }
        else if (dec && sub == 5u) { }
        else if (dec) {
            const DecalStack st = roadDecalStack(origin, dir, tTotal, ep);
            stackEnd = st.end;
            decAlb += decW * st.alb; decW *= st.w;
            if (decW <= 0.02) { prim = st.prim; bary = st.bary; tTotal = st.t; stackTop = true; break; }
            skip++;
        }
        else {
            const Surface hs = hitSurface(inst, prim, bary, dir, tTotal, ep, false);
            const float op = hs.opacity;
            if (inst == 0 && op > 0.0 && op < 1.0 && staticOverlay(origin, dir, tTotal, hs.geoNormal)) { decAlb += decW * op * hs.albedo; decW *= 1.0 - op; }   // (an overlay: blended)
            else if (op >= 0.5 || (inst == 0 && op > 0.0)) break;
            skip++;
        }
        float t2;
        if (!traceClosest(origin + dir * (tTotal + 0.002), dir, 0.0, 5000.0, t2, inst, prim, bary)) return decAlb + decW * sky;
        tTotal += t2 + 0.002;
    }
    if (sub == 1u) return (float3)(1.0 - decW);
    const Surface s = hitSurface(inst, prim, bary, dir, tTotal, ep, true);
    return stackTop ? decAlb / max(1.0 - decW, 1e-3) : decAlb + decW * s.albedo;
}

[numthreads(8, 8, 1)]
void z12rays_tonemap_main(uint3 id : SV_DispatchThreadID) {
    const uint2 dim = getRtDimensions();
    if (any(id.xy >= dim)) return;
    if (all(id.xy == 0u) && (z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 16))) {   // (the game's settings, for the module's log)
        const uint o = 16u + z12raysFrame.Load(Z12RAYS_SAMPLE_CAP) * 36u + 1024u * 12u + 384u;
        z12raysSamples.Store4(o, asuint(float4(enabled, bloomScale, float(tonemapType), float(localExposureEnabled))));
        z12raysSamples.Store4(o + 16u, asuint(float4(localExposure.middleGray, localExposure.highlightScale, localExposure.shadowScale, localExposure.detailStrength)));
        z12raysSamples.Store4(o + 32u, asuint(float4(localExposure.blurredBlend, localExposure.highlightThreshold, localExposure.shadowThreshold, float(outputMode))));
        z12raysSamples.Store4(o + 48u, asuint(float4(hdrPaperWhiteNits, hdrPeakWhiteNits, localExposure.highlightThresholdStrength, localExposure.shadowThresholdStrength)));
    }
    float4 c = backbuffer[id.xy];
    if (enabled == 0.0f) { destTex[id.xy] = c; return; }
    const float2 uv = (float2(id.xy) + 0.5) / float2(dim);
    if (z12raysFrame.Load(Z12RAYS_DEBUG) & 64u) {   // (debug: the traced scene's colour from the camera; a probe pixel marked)
        const uint dbg = z12raysFrame.Load(Z12RAYS_DEBUG);
        const uint2 pp = uint2(float2((dbg >> 12) & 255u, (dbg >> 20) & 255u) / 256.0 * float2(dim));
        const bool probeOn = ((dbg >> 12) & 0xFFFFu) != 0u;
        c.rgb = z12raysDebugSceneView(uv, probeOn && all(id.xy == pp)) * 0.5;
        const int2 dp = abs(int2(id.xy) - int2(pp));
        if (probeOn && ((dp.x <= 1 && dp.y > 4 && dp.y < 24) || (dp.y <= 1 && dp.x > 4 && dp.x < 24))) c.rgb = float3(0, 4, 0);
    }

    LocalExposureSettings le = localExposure;
    if (z12raysFrame.Load(Z12RAYS_TONEMAP) == 2u) {
        le.shadowScale = asfloat(z12raysFrame.Load(Z12RAYS_TM_SHADOW));
        le.highlightScale = asfloat(z12raysFrame.Load(Z12RAYS_TM_HIGH));
        le.detailStrength = asfloat(z12raysFrame.Load(Z12RAYS_TM_DETAIL));
        le.blurredBlend = asfloat(z12raysFrame.Load(Z12RAYS_TM_BLUR));
        le.highlightThreshold = 0.0; le.shadowThreshold = 0.0;   // (the contrast applies from middle grey on, no dead zone)
    }
    if (localExposureEnabled != 0u && z12raysFrame.Load(Z12RAYS_TM_MESOPIC) != 0u) {   // night vision, on the scene as lit (before local exposure)
        const EmissiveParams ep = emissiveParams();
        const float lcd = exp2(localExposureBlurredLogLum.SampleLevel(samplerLinear, uv, 0).r) / max(ep.exposure, 1e-12);   // cd/m^2 around here
        // (the cones answer to the light where it falls: a lit instrument cluster or a lamp in a dark street is seen in colour
        // though its surroundings are dark; the blurred level alone turned a lit dashboard grey)
        const float lpx = dot(max(c.rgb, 0.0), float3(0.2126, 0.7152, 0.0722)) / max(ep.exposure, 1e-12);
        const float cones = smoothstep(-2.5, 0.5, log10(max(max(lcd, lpx), 1e-7)));
        if (cones < 1.0) {
            const float3 rgb = max(c.rgb, 0.0);
            const float X = dot(rgb, float3(0.4124, 0.3576, 0.1805)), Y = dot(rgb, float3(0.2126, 0.7152, 0.0722)), Z = dot(rgb, float3(0.0193, 0.1192, 0.9505));
            const float V = max(Y * (1.33 * (1.0 + (Y + Z) / max(X, 1e-9)) - 1.68), 0.0) / 2.31;   // (2.31: V / Y of equal-energy white)
            c.rgb = lerp(V * float3(1.05, 0.97, 1.27), c.rgb, cones);
        }
        if (all(id.xy == dim / 2u) && (z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 16))) {
            const uint o = 16u + z12raysFrame.Load(Z12RAYS_SAMPLE_CAP) * 36u + 1024u * 12u + 448u;
            z12raysSamples.Store4(o, asuint(float4(lcd, cones, ep.exposure, 0)));
        }
    }
    if (localExposureEnabled != 0u)
        c.rgb *= computeLocalExposure(c.rgb, uv, 1.0, le, localExposureBlurredLogLum, localExposureBilateralGrid, samplerLinear);
    const bool tm2 = z12raysFrame.Load(Z12RAYS_TONEMAP) == 2u;
    const float hue = tm2 ? asfloat(z12raysFrame.Load(Z12RAYS_TM_HUE)) : 0.0;
    const float red = tm2 ? asfloat(z12raysFrame.Load(Z12RAYS_TM_RED)) : 0.0;
    const bool p3 = outputMode == OutputMode_HDR10 && tonemapType == TonemapType_GT7;   // (P3 red: else Rec.709's)
    float3 bloom = bloomScale * bloomFinal.SampleLevel(samplerLinear, uv, 0).rgb;
    if (red > 0.0) bloom = z12raysSignalRed(bloom, red, p3);   // (a red lamp's glow takes its colour: bloom comes from bright sources only)
    c.rgb += bloom;
    const float3 cIn = c.rgb;
    // Saturated lights past the display's top (Z12RAYS_TM_HUE). A tail light at night is ~100x paper white once exposed; the GT7
    // curve takes each channel to its shoulder (40%) and fades the chroma of anything past the target luminance to grey
    // (60%), so a red lamp comes out as a white core with an orange rim, as on a clipping camera sensor. The eye sees it red:
    // a red LED barely excites the M and S cones however bright it is. Scaled toward the display's top along its own
    // colour, by its saturation, before the curve: grey, pale and warm-white lights (the sun, its glints, lamps) still go
    // white, deep colours stay deep (and so carry less luminance, as a red light has; it still reads bright: saturated
    // colours look brighter than their luminance).
    if (hue > 0.0 || red > 0.0) {
        const float3 p = max(c.rgb, 0.0);
        const float m = max(p.r, max(p.g, p.b)), n = min(p.r, min(p.g, p.b));
        const float top = outputMode != OutputMode_SDR ? hdrPeakWhiteNits / max(hdrPaperWhiteNits, 1.0) : (tonemapType == TonemapType_GT7 ? 2.5 : 1.0);   // the display's top, in input units (GT7's SDR target: 250 cd/m^2 at 100 per unit)
        const float ws = smoothstep(0.7, 0.95, m > 0.0 ? (m - n) / m : 0.0);
        if (m > top) c.rgb = p * pow(top / m, hue * ws);
        if (red > 0.0) c.rgb = z12raysSignalRed(c.rgb, red * smoothstep(0.25 * top, top, m), p3);   // (lit surfaces, below a quarter of the top, stay as authored)
    }
    c.rgb = tonemapDisplayLinear(c.rgb, tonemapType, outputMode, hdrPaperWhiteNits, hdrPeakWhiteNits);
    const uint probe = z12raysFrame.Load(Z12RAYS_TM_PROBE);
    if (probe != 0u && all(id.xy == uint2(probe & 0xFFFFu, probe >> 16)) && (z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 16))) {
        const uint o = 16u + z12raysFrame.Load(Z12RAYS_SAMPLE_CAP) * 36u + 1024u * 12u + 464u;
        z12raysSamples.Store4(o, asuint(float4(cIn, float(dim.x))));
        z12raysSamples.Store4(o + 16u, asuint(float4(c.rgb, float(dim.y))));
    }
    // (HDR10 with signal red: the curve's Rec.2020 output, in Rec.709 terms, is negative outside Rec.709; not clamped there)
    destTex[id.xy] = float4(bngEncodeOutputPrimaries(bngRec709ToOutputPrimaries(red > 0.0 && p3 ? c.rgb : max(c.rgb, 0.0), outputMode), outputMode, hdrPaperWhiteNits, hdrPeakWhiteNits), 1);
}
