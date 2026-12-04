// Z12RAYS ray-traced reflections for BeamNG: replaces the FFX SSSR intersection pass (same bindings, same outputs).
// Built against the game's own shader sources (include path = the BeamNG install). The original pass is included
// with its entry point renamed, so every resource declaration and helper is the game's; z12rays_main below traces the
// reflection ray through Z12RAYS's acceleration structure instead of the hierarchical depth march.
//
// Hit radiance: if the hit point was visible last frame, the game's own lit pixel (exactly like the original pass);
// otherwise the hit surface's material (bindless base colour texture x factor), lit by the sun (ray-traced shadow),
// the sky SH and the local lights in the engine's own units (its sun record and exposure; the module only checks the fit
// against the hits that do have a lit pixel).
#define main z12rays_unused_ffx_intersect_main
#include "shaders/common/postFx/sssr/include/Intersect.hlsl"
#undef main

#include "z12rays_rt_common.hlsli"

// history radiance of a world point (the game's lit frame), as the original pass does for its hits: if the point is
// visible in the current frame, follow the game's motion vectors back (moving objects, the car interior); otherwise
// reproject it as static geometry
bool historyRadiance(float3 hitWorld, out float3 radiance) {
    radiance = 0;
    if (g_scene_history_valid == 0) return false;
    const uint2 size = g_scene_dimensions;
    {
        float4 cc = mul(g_proj, float4(mul(g_view, float4(hitWorld, 1)).xyz, 1));
        if (cc.w > 0) {
            float2 uv = cc.xy / cc.w * float2(0.5, -0.5) + 0.5;
            if (all(uv >= 0) && all(uv < 1)) {
                uint2 hitPixel = uint2(uv * size);
                float hitDepth = FFX_SSSR_LoadDepth(hitPixel, 0);
                float expected = cc.z / cc.w;
                if (abs(hitDepth - expected) <= max(abs(expected) * 0.01, 1e-5)) {   // visible now
                    float2 prevUv = uv + g_hit_motion.Load(int3(hitPixel, 0)) - g_jitter_uv;
                    if (all(prevUv >= 0) && all(prevUv < 1)) {
                        uint2 prevPixel = uint2(prevUv * size);
                        float2 slope;
                        float oldDepth = LoadSceneHistoryDepth(prevUv, prevPixel, int2(size), slope);
                        float tol = max(abs(hitDepth) * 0.02, 2e-5);
                        if (!FFX_SSSR_IsSkyDepth(oldDepth) && abs(oldDepth - hitDepth) <= tol * 2) {
                            float4 h = SampleSceneHistoryRadiance(prevUv, prevUv, oldDepth, slope, tol * 2, int2(size));
                            if (h.a >= 0.5) { radiance = h.rgb * g_scene_exposure_scale; return true; }
                        }
                    }
                }
            }
        }
    }
    float4 pc = mul(g_prev_view_proj, float4(hitWorld, 1));
    if (pc.w <= 0) return false;
    float2 prevUv = pc.xy / pc.w * float2(0.5, -0.5) + 0.5;
    if (any(prevUv < 0) || any(prevUv >= 1)) return false;
    float expectedDepth = pc.z / pc.w;
    uint2 prevPixel = uint2(prevUv * size);
    float2 slope;
    float oldDepth = LoadSceneHistoryDepth(prevUv, prevPixel, int2(size), slope);
    float tolerance = max(abs(expectedDepth) * 0.02, 2e-5);
    if (abs(oldDepth - expectedDepth) > tolerance) return false;   // occluded or off the old frame
    float4 h = SampleSceneHistoryRadiance(prevUv, prevUv, oldDepth, slope, tolerance, int2(size));
    if (h.a < 0.5) return false;
    radiance = h.rgb * g_scene_exposure_scale;
    return true;
}

// a triangle's geometric normal, facing the ray
float3 triGeoNormal(uint inst, uint prim, float3 rayDir) {
    const uint pb = prim * 48u;
    const float3 p0 = asfloat(inst == 0 ? z12raysPosStatic.Load3(pb) : z12raysPosDynamic.Load3(pb));
    const float3 p1 = asfloat(inst == 0 ? z12raysPosStatic.Load3(pb + 16) : z12raysPosDynamic.Load3(pb + 16));
    const float3 p2 = asfloat(inst == 0 ? z12raysPosStatic.Load3(pb + 32) : z12raysPosDynamic.Load3(pb + 32));
    const float3 n = normalize(cross(p1 - p0, p2 - p0));
    return dot(n, rayDir) > 0 ? -n : n;
}

// one reflection ray for pixel `coords` of the trace buffer: its sample and ray length (primary: the classified ray, the
// only one that feeds the calibration and checks)
void tracePixel(uint2 coords, uint ray_index, bool primary, out float4 new_sample, out float world_ray_length) {
    // the pixel's surface, through the game's SSSR helpers: trace-buffer and scene UVs, normal, GGX alpha, depth
    const int3 texel = int3(coords, 0);
    float2 uv = (float2(coords) + 0.5) * g_inv_buffer_dimensions;
    float2 scene_uv = sssrTraceToSceneUv(uv, g_scene_dimensions, g_buffer_dimensions);
    float roughness = sssrSurfaceAlpha16(g_roughness.Load(texel));
    float3 world_space_normal = decodeNormalXY(sssrUnpackSurface(g_normal.Load(texel)).xy);
    float z = g_origin_depth.Load(texel);
    // geometric specular antialiasing (Tokuyoshi & Kaplanyan 2019): the lobe widened by the shading normal's change to the next
    // pixel in x and y (same surface only), kernel variance 1/4 pixel, the added alpha^2 capped at 0.18. A glossy normal-mapped
    // surface (a car's headliner strip) reflected a bright screen and the headlit road through the windscreen as sparkle that
    // moved with the camera's sub-pixel jitter: 0.25-0.34 stops of frame-to-frame change with the game paused at night
    if (z12raysFrame.Load(Z12RAYS_SPEC_AA) != 0) {
        uint bw, bh; g_normal.GetDimensions(bw, bh);
        const int2 cx = int2(min(coords.x + 1u, bw - 1u), coords.y), cy = int2(coords.x, min(coords.y + 1u, bh - 1u));
        const float tolZ = max(abs(z) * 0.02, 1e-7);
        const float3 nx = decodeNormalXY(sssrUnpackSurface(g_normal.Load(int3(cx, 0))).xy);
        const float3 ny = decodeNormalXY(sssrUnpackSurface(g_normal.Load(int3(cy, 0))).xy);
        const float3 dx = abs(g_origin_depth.Load(int3(cx, 0)) - z) < tolZ ? nx - world_space_normal : 0;
        const float3 dy = abs(g_origin_depth.Load(int3(cy, 0)) - z) < tolZ ? ny - world_space_normal : 0;
        const float k = min(0.5 * (dot(dx, dx) + dot(dy, dy)), 0.18);
        roughness = sqrt(saturate(roughness * roughness + k));
    }
    float3 view_space_ray = FFX_SSSR_ScreenSpaceToViewSpace(float3(scene_uv, z));
    float3 view_space_ray_direction = normalize(view_space_ray);
    float3 view_space_surface_normal = mul(g_view, float4(world_space_normal, 0)).xyz;
    // near-mirror surfaces (alpha below Z12RAYS's threshold, e.g. clear-coat paint, glass, water) get the exact mirror ray: no
    // GGX noise for the denoiser to blur away
    float3 view_space_reflected_direction = roughness < asfloat(z12raysFrame.Load(Z12RAYS_MIRROR_ALPHA))
        ? reflect(view_space_ray_direction, view_space_surface_normal)
        : SampleReflectionVector(view_space_ray_direction, view_space_surface_normal, roughness, coords);

    // world-space ray (g_inv_view is absolute: the scene is built in absolute world coordinates)
    float3 origin = mul(g_inv_view, float4(view_space_ray, 1)).xyz;
    float3 dir = normalize(mul(g_inv_view, float4(view_space_reflected_direction, 0)).xyz);
    float viewDist = length(view_space_ray);
    origin += world_space_normal * (0.01 + viewDist * 0.0005);   // leave the surface (depth precision grows with distance)

    // the pixel's ray cone (texture detail at the hits): one trace-buffer pixel of the camera's view, as wide at the reflecting
    // surface as the pixel is there, growing at the same angle (a flat reflector; a curved one widens it, not modelled)
    const float pixelAngle = 2.0 / (abs(g_proj[1][1]) * float(g_buffer_dimensions.y));
    g_coneW0 = pixelAngle * viewDist;
    g_coneSpread = (z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 21)) ? 0.0 : pixelAngle;   // (debug bit 21: the old distance mip)
    g_anisoAllowed = false;   // (anisotropic footprints only for the hits shaded below: g_anisoAllowed)
    const uint mode = z12raysFrame.Load(Z12RAYS_MODE);
    new_sample = 0;
    world_ray_length = 0;
    float t; uint inst, prim; float2 bary;
    bool hit = (z12raysFrame.Load(Z12RAYS_VALID) & 3u) != 0 && traceClosest(origin, dir, 0.0, asfloat(z12raysFrame.Load(Z12RAYS_MAX_T)), t, inst, prim, bary);
    Surface surf;
    float tTotal = t;
    const EmissiveParams ep = emissiveParams();
    bool backside = false;   // (the inside of a vehicle shell: opaque, dark)
    uint skip = 0, steps = 0;
    float3 decAlb = 0; float decW = 1;   // road decal stacks the ray passed: their colour so far, the share left for what is under them
    float stackEnd = -1; bool stackTop = false;   // (how far the last stack reaches; the hit is a stack's top layer, covering wholly)
    bool decalLit = false;   // (the ray stopped on a road decal the game's lit frame shows: that pixel has the stack in it)
    float3 litDecal = 0;
    [loop] for (; hit && skip < 6 && steps < 12; steps++) {   // glass, translucent and alpha-tested surfaces: look through them (not unrolled: 12 copies of the traces and decal stacks were ~2 ms slower)
        const bool dec = inst == 0 && triDecal(inst, prim);
        if (dec && tTotal <= stackEnd) { }   // (a layer of the stack blended already: through, not counted)
        else if (dec && mode != 1 && mode != 2 && historyRadiance(origin + dir * tTotal, litDecal)) {
            // a road decal on screen: the game's lit pixel there is the whole stack over the road a few cm under it, and the
            // shading below reuses it, so the ray stops here. Blending the stack (a second traversal, up to 8 material reads)
            // for every such ray cost 3.4 ms of 16 in a forest; it is for the hits that are shaded
            surf.geoNormal = triGeoNormal(inst, prim, dir); surf.opacity = 1.0; decalLit = true;
            break;
        }
        else if (dec) {   // road decals: the layers lying here, blended in the game's order
            g_anisoAllowed = true;   // (this hit is shaded: no lit pixel)
            const DecalStack st = roadDecalStack(origin, dir, tTotal, ep);
            g_anisoAllowed = false;
            stackEnd = st.end;
            decAlb += decW * st.alb; decW *= st.w;
            if (decW <= 0.02) { prim = st.prim; bary = st.bary; tTotal = st.t; stackTop = true; surf = hitSurface(inst, prim, bary, dir, tTotal, ep, false); surf.opacity = 1.0; break; }
            skip++;
        }
        else {
            surf = hitSurface(inst, prim, bary, dir, tTotal, ep, false);
            if (vehicleBackFace(inst, prim, bary, dir)) { backside = true; backsideSurface(surf, dir); break; }
            // (the static world's glass is a surface here: building windows are shells without interiors, seen through they
            // were black; vehicle glass and clear alpha-tested texels are looked through; a static overlay blends: staticOverlay)
            if (inst == 0 && surf.opacity > 0.0 && surf.opacity < 1.0 && staticOverlay(origin, dir, tTotal, surf.geoNormal)) {
                decAlb += decW * surf.opacity * surf.albedo; decW *= 1.0 - surf.opacity;
            }
            else if (surf.opacity >= 0.5 || (inst == 0 && surf.opacity > 0.0)) break;
            skip++;
        }
        float3 o2 = origin + dir * (tTotal + 0.002);
        float t2;
        const float tLeft = asfloat(z12raysFrame.Load(Z12RAYS_MAX_T)) - tTotal;
        hit = tLeft > 0.01 && traceClosest(o2, dir, 0.0, tLeft, t2, inst, prim, bary);   // (TMax above TMin, as the spec requires)
        if (hit) tTotal += t2 + 0.002;
    }
    // past the last look-through, the surface the ray reached counts as solid (it went to the sky before: dense foliage
    // reflected sky); a miss is the sky
    if (hit && !stackTop && (skip == 6 || steps == 12)) { surf = hitSurface(inst, prim, bary, dir, tTotal, ep, false); surf.opacity = 1.0; }
    if (hit && surf.opacity < 0.5 && !(inst == 0 && surf.opacity > 0.0)) hit = false;
    t = tTotal;
    {   // (debug: rt_debug_flags bit 28 + x/y in 1/1000 of the screen at bits 8 / 18: this pixel's primary reflection ray)
        const uint dbgp = z12raysFrame.Load(Z12RAYS_DEBUG);
        const uint o = 16 + z12raysFrame.Load(Z12RAYS_SAMPLE_CAP) * 36 + 1024 * 12;   // (the AO probe's slot)
        bool probeThis = (dbgp & (1u << 28)) && primary && all(abs(scene_uv - float2(float((dbgp >> 8) & 1023u), float((dbgp >> 18) & 1023u)) / 1000.0) < 1.5 * g_inv_buffer_dimensions);
        // (bit 29 without 28: the first ray per frame in the roof / rear-glass area of the chase view that hits static geometry
        // more than 2.5 m above its origin: what overhead objects reflect on the car)
        if (!(dbgp & (1u << 28)) && (dbgp & (1u << 29)) && primary && hit && inst == 0 && dir.z * t > 2.5
            && all(scene_uv > float2(0.38, 0.42)) && all(scene_uv < float2(0.62, 0.72))) {
            uint prev; const uint fno1 = z12raysFrame.Load(Z12RAYS_FRAME_NO) + 1u;
            z12raysSamples.InterlockedMax(o + 192, fno1, prev);
            probeThis = prev < fno1;
        }
        if (probeThis) {
            const uint pb = prim * 48u;
            const float3 q0 = hit ? asfloat((inst == 0 ? z12raysPosStatic.Load4(pb) : z12raysPosDynamic.Load4(pb)).xyz) : 0;
            const float3 q1 = hit ? asfloat((inst == 0 ? z12raysPosStatic.Load4(pb + 16) : z12raysPosDynamic.Load4(pb + 16)).xyz) : 0;
            const float3 q2 = hit ? asfloat((inst == 0 ? z12raysPosStatic.Load4(pb + 32) : z12raysPosDynamic.Load4(pb + 32)).xyz) : 0;
            const uint4 rec = hit ? (inst == 0 ? z12raysTriStatic.Load4(prim * 48u) : z12raysTriDynamic.Load4(prim * 48u)) : 0;
            z12raysSamples.Store4(o, asuint(float4(origin, hit ? t : -1)));
            z12raysSamples.Store4(o + 16, asuint(float4(q0, float(inst))));
            float tu; uint iu, pu; float2 bu;   // and straight up from the same point: what is above it
            const bool up = traceClosest(origin, float3(0, 0, 1), 0.0, 5000.0, tu, iu, pu, bu);
            const uint4 ru = up ? (iu == 0 ? z12raysTriStatic.Load4(pu * 48u) : z12raysTriDynamic.Load4(pu * 48u)) : 0;
            const uint hslot = hit ? (inst == 0 ? z12raysTriStatic.Load(prim * 48u + 24) : z12raysTriDynamic.Load(prim * 48u + 24)) : 0;
            z12raysSamples.Store4(o + 32, asuint(float4(up ? tu : -1, float(hslot), hit && terrainHole(inst, prim, bary, dir) ? 1 : 0, float(prim))));
            z12raysSamples.Store4(o + 48, asuint(float4(q2, float(rec.y >> 24))));
            if ((dbgp & 32u) == 0) {   // (the GI probe's slot when that is off: what the ray's surface decoded to)
                Surface sf = surf; if (hit) sf = hitSurface(inst, prim, bary, dir, t, ep, true);
                z12raysSamples.Store4(o + 128, asuint(float4(hit ? sf.albedo : -1, hit ? float(sf.kind) : -1)));
                z12raysSamples.Store4(o + 144, asuint(float4(dir, hit ? surf.opacity : -1)));
                z12raysSamples.Store4(o + 160, asuint(float4(hit ? sf.emissive : 0, hit ? sf.roughness : -1)));
                z12raysSamples.Store4(o + 176, uint4(rec.x, rec.y, rec.z, z12raysFrame.Load(Z12RAYS_FRAME_NO)));
                z12raysSamples.Store(o + 200, asuint(roughness));   // (the origin pixel's GGX alpha)
            }
        }
    }
    if (hit) {
        float3 hitWorld = origin + dir * t;
        float3 hist;
        const bool haveHist = !backside && mode != 1 && mode != 2 && (decalLit || historyRadiance(hitWorld, hist));
        if (decalLit) hist = litDecal;
        float3 radiance = 0;
        bool shaded = false;
        // material shading where there is no lit pixel to reuse, and on 1 in 64 of the others (the calibration samples)
        // (not a decal the ray stopped on for its lit pixel: its stack is not blended, the sample would hold its own colour)
        if (mode != 3 && mode != 4 && (!haveHist || (primary && (ray_index & 63u) == 0 && !decalLit) || mode >= 5)) {
            g_anisoAllowed = true;
            Surface s = hitSurface(inst, prim, bary, dir, t, ep, true);
            g_anisoAllowed = false;
            s.albedo = stackTop ? decAlb / max(1 - decW, 1e-3) : decAlb + decW * s.albedo;   // (road decal stacks over it; a lit pixel reused has them already)
            if (backside) backsideSurface(s, dir);
            g_locShadowRays = (z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 30)) != 0;   // (reflection hits: lamps unshadowed; debug bit 30: with their shadow rays)
            // the world light cache between cells (trilinear), and 2 sky rays where it has nothing: the nearest cell's value next
            // to a missing cell's one random sky ray tiled a reflected bridge underside into hard-edged 25 cm blobs (a glossy
            // roof under a bridge: dark cells, bright gaps). rt_refl_cache_smooth 0: the old nearest-cell lookup
            g_cacheSmooth = z12raysFrame.Load(Z12RAYS_REFL_SMOOTH) != 0;
            g_skyRays = g_cacheSmooth ? 2u : 1u;
            const HitShade hs = shadeHit(s, hitWorld, dir, ep, (coords.x * 1973u + coords.y * 9277u + g_frame_index * 26699u) | 1u, mode != 2, true, z12raysFrame.Load(Z12RAYS_REFL_SUNCACHE) != 0);
            const float3 sunTerm = hs.sunTerm, amb = hs.amb, emis = hs.emis, loc = hs.loc, locDiff = hs.locDiff, model = hs.model;
            radiance = mode == 2 ? s.albedo : mode == 5 ? loc : model + loc;
            if (mode == 6) {   // debug: game / Z12RAYS local light where a lit pixel exists and local light dominates (blue < 0.5, green ~1, red > 2)
                radiance = float3(0.02, 0.02, 0.02);
                if (haveHist && dot(locDiff, 1) > 0.3 * dot(hist, 1)) {
                    const float k = dot(hist - model, 1) / max(dot(locDiff, 1), 1e-9);
                    radiance = k < 0.5 ? float3(0, 0, 2) : k < 0.8 ? float3(0, 1, 2) : k < 1.25 ? float3(0, 2, 0) : k < 2 ? float3(2, 2, 0) : float3(2, 0, 0);
                }
            }
            shaded = true;
            // local-light check: where a lit pixel exists and local light dominates, (history - the rest of the model)
            // against the local term (the module fits their ratio: 1 = the engine's units)
            // (and the same for emission: where it dominates, history - the rest against it; a = -emission marks those)
            // (diffuse only, on rough surfaces: the lit pixel's specular is for the camera's view, ours for the ray's)
            const bool locDom = s.roughness > 0.6 && s.metallic < 0.2 && s.clearCoat < 0.05 && dot(locDiff, 1) > 0.3 * dot(hist, 1) && dot(emis, 1) < 1e-4;
            const bool emisDom = dot(emis, 1) > 0.5 * dot(hist, 1) && dot(loc, 1) < 0.1 * dot(emis, 1);
            if (haveHist && (primary && (ray_index & 63u) == 0) && (locDom || emisDom)) {
                uint i;
                z12raysSamples.InterlockedAdd(12, 1, i);
                if (i < 1024) {
                    const float3 w = float3(0.2126, 0.7152, 0.0722);
                    const float2 ab = locDom ? float2(dot(locDiff, w), dot(hist - model, w)) : float2(-dot(emis, w), dot(hist - (model - emis) - loc, w));
                    z12raysSamples.Store3(16 + z12raysFrame.Load(Z12RAYS_SAMPLE_CAP) * 36 + i * 12, uint3(asuint(ab), s.kind));
                }
            }
            // calibration sample: history = ks * sunTerm + ka * amb (hits lit by neither emission nor local lights)
            if (haveHist && all(emis < 1e-4) && dot(loc, 1) <= 0.02 * dot(hist, 1)) {
                uint i;
                z12raysSamples.InterlockedAdd(0, 1, i);
                if (i < z12raysFrame.Load(Z12RAYS_SAMPLE_CAP)) {
                    uint b = 16 + i * 36;
                    const bool dbgAlb = (z12raysFrame.Load(Z12RAYS_DEBUG) & 2048u) != 0;   // (debug: albedo and metallic/roughness/opacity in place of the terms)
                    z12raysSamples.Store3(b, asuint(dbgAlb ? s.albedo : sunTerm));
                    z12raysSamples.Store3(b + 12, asuint(dbgAlb ? float3(s.metallic, s.roughness, s.opacity) : amb));
                    z12raysSamples.Store3(b + 24, (asuint(hist) & uint3(~0u, ~0u, ~15u)) | uint3(0, 0, s.kind & 15u));   // (the material kind in the low bits of blue, for the check statistics)
                }
            }
        }
        if (haveHist && mode != 5 && mode != 6) radiance = hist;   // the game's own lighting wherever it exists (mode 5: local light term only)
        if (mode == 4) { radiance = haveHist ? float3(4, 0, 0) : float3(0, 4, 0); shaded = true; }   // debug: red = last frame's lit pixel, green = material
        if (mode == 8) {   // debug: the hit triangle's longest edge (red < 10 m, yellow < 100 m, green < 1 km, blue beyond)
            const uint pb = prim * 48u;
            const float3 p0 = asfloat((inst == 0 ? z12raysPosStatic.Load4(pb) : z12raysPosDynamic.Load4(pb)).xyz);
            const float3 p1 = asfloat((inst == 0 ? z12raysPosStatic.Load4(pb + 16) : z12raysPosDynamic.Load4(pb + 16)).xyz);
            const float3 p2 = asfloat((inst == 0 ? z12raysPosStatic.Load4(pb + 32) : z12raysPosDynamic.Load4(pb + 32)).xyz);
            const float e = sqrt(max(dot(p1 - p0, p1 - p0), max(dot(p2 - p1, p2 - p1), dot(p0 - p2, p0 - p2))));
            radiance = e < 10 ? float3(4, 0, 0) : e < 100 ? float3(4, 4, 0) : e < 1000 ? float3(0, 4, 0) : float3(0, 0, 4);
            shaded = true;
        }
        if (mode == 9) {   // debug: what the ray hit: vehicle with vertex normals (green) / without (red), vehicle back face (yellow), static world (blue)
            const uint wn = inst != 0 ? z12raysPosDynamic.Load(prim * 48u + 12) : 1u;
            radiance = inst == 0 ? float3(0, 0, 4) : wn == 0 ? float3(4, 0, 0) : float3(0, 4, 0);
            shaded = true;
        }
        if (mode == 7) {   // debug: hit distance (red < 10 m, yellow < 100 m, green < 1 km, blue beyond) and up/down (dark = the hit faces down)
            radiance = t < 10 ? float3(4, 0, 0) : t < 100 ? float3(4, 4, 0) : t < 1000 ? float3(0, 4, 0) : float3(0, 0, 4);
            if (surf.geoNormal.z < -0.2) radiance *= 0.25;
            shaded = true;
        }
        if (haveHist || shaded) {
            new_sample = float4(sanitizeRadiance(radiance), 1);
            world_ray_length = clamp(t, 0.001, 65504.0);
        }
    } else if (g_scene_history_valid != 0) {
        // sky: as the original pass (sky pixels of the last frame in that direction)
        float2 sky_uv = ProjectSkyDirection(view_space_reflected_direction);
        if (all(sky_uv >= 0)) {
            new_sample = sanitizeReflection(SampleSkyHistory(view_space_reflected_direction, sky_uv, int2(g_scene_dimensions)));
            world_ray_length = new_sample.a > 0 ? -1.0 : 0.0;
            if (mode == 4) new_sample = float4(0, 0, 4, 1);   // debug: blue = sky
        }
    }
}

[numthreads(8, 8, 1)]
void z12rays_main(uint group_index : SV_GroupIndex, uint3 group_id : SV_GroupID) {
    uint ray_index = FFX_SSSR_FlattenGroupId(group_id) * 64 + group_index;
    if (ray_index >= g_ray_counter[1]) return;
    uint2 coords;
    bool copy_horizontal, copy_vertical, copy_diagonal;
    UnpackRayCoords(g_ray_list[ray_index], coords, copy_horizontal, copy_vertical, copy_diagonal);
    if (ray_index == 0) {   // SSSR settings readback (Z12RAYS's samples buffer tail +64): trace/scene size, rays per quad, ray count
        const uint o = 16 + z12raysFrame.Load(Z12RAYS_SAMPLE_CAP) * 36 + 1024 * 12 + 64;
        z12raysSamples.Store4(o, uint4(g_buffer_dimensions, g_scene_dimensions));
        z12raysSamples.Store4(o + 16, uint4(g_samples_per_quad, g_temporal_variance_guided_tracing_enabled, g_ray_counter[1], g_max_traversal_intersections));
        z12raysSamples.Store4(o + 32, asuint(float4(g_roughness_threshold, g_temporal_stability_factor, g_temporal_variance_threshold, g_depth_buffer_thickness)));
        {   float3 sc; const uint64_t ps = z12raysViewPass();
            const bool ok = ps != 0 && engineSun(ps, sunDirection(ps), sc);
            z12raysSamples.Store4(o + 48, asuint(float4(sc, ok ? 1.0 : 0.0))); }
    }
    if (ray_index == 0) {   // for the calibration: this frame's exposure and sky SH DC (luminance), samples header [1], [2]
        uint64_t pass0 = z12raysViewPass();
        const uint eo = z12raysFrame.Load(Z12RAYS_EMIS_OFF);
        z12raysSamples.Store(4, asuint(pass0 != 0 && eo != 0xFFFFFFFFu ? rdF(pass0 + eo) : -1.0));
        z12raysSamples.Store(8, asuint(pass0 != 0 ? dot(rdF3(pass0 + z12raysFrame.Load(Z12RAYS_SH_OFF)), float3(0.2126, 0.7152, 0.0722)) : -1.0));
    }
    // perfect mirrors (GGX alpha exactly 0: the car's rear-view and side mirrors) keep the game's own screen-space ray: their
    // material shows the separately rendered mirror image as a metal tint lit by the environment, which a traced reflection
    // (of the same road behind) would darken a second time
    // (debug bit 22: traced like any near-mirror: true mirrors where the game renders no mirror views and they show the cubemap)
    if (sssrSurfaceAlpha16(g_roughness.Load(int3(coords, 0))) <= 0.0 && (z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 22)) == 0) { z12rays_unused_ffx_intersect_main(group_index, group_id); return; }
    // the pixels the game would fill from this ray (one ray per 2x2 quad on glossy surfaces): each gets its own ray from
    // its own depth, normal and roughness (full-resolution reflections). rt_reflect_per_pixel 2: every such pixel (glossy too:
    // four independent GGX samples a quad instead of one copied, so the denoiser needs a quarter of the history and the
    // reflections follow motion and lighting ~4x faster); 1: near-mirrors only; 0: the game's copies
    const uint perPixel = z12raysFrame.Load(Z12RAYS_PER_PIXEL);
    const uint2 copy_target = coords ^ 0b1;
    const uint2 px[4] = { coords, uint2(copy_target.x, coords.y), uint2(coords.x, copy_target.y), copy_target };
    const bool want[4] = { true, copy_horizontal, copy_vertical, copy_diagonal };
    float4 first_sample = 0;
    float first_length = 0;
    [loop] for (uint k = 0; k < 4; k++) {
        if (!want[k]) continue;
        float4 smp = first_sample;
        float len = first_length;
        if (k == 0 || (perPixel != 0 && all(px[k] < g_buffer_dimensions)
                       && (perPixel >= 2 || sssrSurfaceAlpha16(g_roughness.Load(int3(px[k], 0))) < 4.0 * asfloat(z12raysFrame.Load(Z12RAYS_MIRROR_ALPHA))))) tracePixel(px[k], ray_index, k == 0, smp, len);
        if (k == 0) { first_sample = smp; first_length = len; }
        g_intersection_output[px[k]] = smp;
        g_ray_length[px[k]] = len;
    }
}
