// The ray-traced local-light shadows of Z12RAYS's cluster shading (see z12rays_rt_shade.hlsl), included into the game's
// cluster_shade.cs.hlsl by tools/build-kernels.py before its main. The game's light loop runs as it is, except that the game's
// shadow map is read only where the mode wants it (z12raysUseGameShadow); each light it adds is noted (z12raysLocalLight: the
// strongest, and the rest by a weighted pick), and after the loop the hidden part of what was noted comes off (z12raysLocalEnd),
// found with one ray to the strongest light and one to the pick. (The lighting 1.5 specular colour target is assumed: the
// game's Vulkan build defines BNG_LIGHTING_1_5.)
#include "z12rays_rt_common.hlsli"

// visibility of a point of the light's emitter from P: opaque hits block (alpha-tested texels and glass let light through;
// terrain from below / holes skipped), nothing within lampGap of the light counts (the lamp's own housing, bulb, lens)
float localVisibility(float3 P, float3 Ng, float camDist, ClusterLight L, float3 lightDir, uint2 pix, uint k, uint frame) {
    const float rs = L.sourceRadius > 0.0 ? min(L.sourceRadius, 0.5) : 0.03;
    // (the emitter point: 3 x 3 stratified per pixel and frame, the strongest light and the pick on different strata; interleaved
    // gradient noise here, like the sun's and the fog's before, would draw diagonal lines through penumbrae in motion)
    const float2 xi = z12raysStrat3(pix + uint2(k, 2u * k), frame + 7919u * k);
    const float sg = lightDir.z >= 0 ? 1.0 : -1.0;
    const float aa = -1.0 / (sg + lightDir.z), bb = lightDir.x * lightDir.y * aa;
    const float3 T = float3(1 + sg * lightDir.x * lightDir.x * aa, sg * bb, -sg * lightDir.x), B = float3(bb, sg + lightDir.y * lightDir.y * aa, -lightDir.y);
    const float r = rs * sqrt(xi.x), phi = 6.28318531 * xi.y;
    const float3 target = L.positionWS + T * (r * cos(phi)) + B * (r * sin(phi));
    const float3 o = P + Ng * (0.01 + camDist * 0.0012);
    float3 d = target - o;
    const float len = length(d);
    d /= max(len, 1e-6);
    const float tmax = len - lampGap(len, L.shadowViewCount > 0.5 && L.ownerId == 0);   // (the lamp's own fixture: street-lamp heads put the light inside a housing up to ~1 m; game-shadowed lamps 15 cm)
    if (tmax <= 0.02) return 1.0;
    const EmissiveParams ep = (EmissiveParams)0;
    float tmin = 0.0;
    bool ordered = false;   // (the first query takes any hit: none, or a blocking one, settles it. A see-through one does not: the
                            // hit found first is not the nearest, and stepping past it skipped whatever blocked nearer (a car under a
                            // tunnel lamp lost its shadow when the lamp's grating was found first). From then on, nearest first)
    [loop] for (uint i = 0; i < 6; i++) {
        float t; uint inst, prim; float2 bary;
        RayDesc rd; rd.Origin = o; rd.Direction = d; rd.TMin = tmin; rd.TMax = tmax;
        if (!ordered) {
            RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> q;
            q.TraceRayInline(z12raysScene, RAY_FLAG_NONE, 0xFF, rd);
            q.Proceed();
            if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return 1.0;
            t = q.CommittedRayT(); inst = Z12RAYS_HIT_INST(q); prim = Z12RAYS_HIT_PRIM(q); bary = q.CommittedTriangleBarycentrics();
        } else {
            RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
            q.TraceRayInline(z12raysScene, RAY_FLAG_NONE, 0xFF, rd);
            q.Proceed();
            if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) return 1.0;
            t = q.CommittedRayT(); inst = Z12RAYS_HIT_INST(q); prim = Z12RAYS_HIT_PRIM(q); bary = q.CommittedTriangleBarycentrics();
        }
        // within 1 m of the lamp only solid things shadow it (Z12RAYS_LAMP_GRATE): a tunnel's cable-tray grating hangs just under its
        // ceiling lamps, and since the short gap for the game's shadow-mapped world lamps (lampGap: kept for sign lamps behind
        // their panels) the grating striped the road and walls with hard black bars the game, whose shadow maps start past it,
        // never shows. Alpha-tested meshes (gratings, fences, leaves) that close to the lamp let it through
        const Surface hs = hitSurface(inst, prim, bary, d, t, ep, false);
        const bool grate = (hs.kind & 16u) != 0 && len - t < 1.0 && z12raysFrame.Load(Z12RAYS_LAMP_GRATE) != 0;
        if (!grate && !terrainHole(inst, prim, bary, d) && hs.opacity >= 0.5) return 0.0;
        if (!ordered) { ordered = true; continue; }   // (again from the same start, nearest first)
        tmin = t + 0.005;
    }
    return 0.0;
}

struct Z12raysLocalShadows {
    uint mode, maxRays, frame;
    float3 geoN;       // the surface's geometric normal (shadow rays start off it), on the visible side
    float camDist;
    float3 c0D, c0SC; float c0S, w0; uint i0;   // the strongest candidate
    float3 rD, rSC; float rS, restW; uint pk;   // the other candidates (sums) and the pick from them
    float3 pD, pSC; float pS, pw;               // the pick's own terms and weight
    uint rng, engineN, litN;
};

// rt_local_shadows: 0 the game's pass; 1 the game's shadow maps where it has them, rays for the rest; 2 rays for every light
Z12raysLocalShadows z12raysLocalBegin(uint2 pix, float3 receiverDx, float3 receiverDy, float3 normalWS, float3 wsEye, float3 viewPos) {
    Z12raysLocalShadows s = (Z12raysLocalShadows)0;
    s.mode = (z12raysFrame.Load(Z12RAYS_VALID) & 3u) != 0 ? min(z12raysFrame.Load(Z12RAYS_LOCAL_SHADOW), 2u) : 0u;
    s.maxRays = z12raysFrame.Load(Z12RAYS_LOCAL_RAYS);
    s.frame = z12raysFrame.Load(Z12RAYS_FRAME_NO);
    float3 n = cross(receiverDx, receiverDy);   // (the receiver steps the game takes from the depth neighbours)
    n = dot(n, n) > 1e-12 ? normalize(n) : normalWS;
    s.geoN = dot(n, wsEye) < 0 ? -n : n;
    s.camDist = length(viewPos);
    s.i0 = s.pk = 0xFFFFFFFFu;
    s.rng = (pix.x * 1973u + pix.y * 9277u + s.frame * 26699u) | 1u;
    return s;
}

bool z12raysUseGameShadow(Z12raysLocalShadows s) { return s.mode != 2u; }

// visibility: which lights get the pixel's maxRays shadow rays. Taking the first lights in cluster order (the rest
// unshadowed) shadowed a different set of lamps in each cluster: in a tunnel, blocks with stair-step edges along the
// cluster grid, lighter or darker than their neighbours. Now every light that adds a visible amount here (> 0.3 % of
// white after exposure) is a candidate: the strongest gets a ray; the rest's hidden part is estimated by one pick in
// proportion to their light (a weighted reservoir: the pick's own terms, hidden or not, over its probability; noise only
// where some of the rest are hidden, which TAA averages). Mode 2 (default) reads no game shadow map
// (lights with one are candidates like the rest); mode 1 keeps the game's map for those lights. Below the threshold a
// light stays as the game added it (mode 2: unshadowed; mode 1: with its map, if it has one)
void z12raysLocalLight(inout Z12raysLocalShadows s, uint lightIdx, ClusterLight L, float shadowStrength, float3 cD, float cS, float3 cSC, float amount) {
    const bool engineShadow = disableShadows == 0 && L.shadowViewCount >= 0.5 && shadowStrength > 0.0;
    s.engineN += engineShadow ? 1u : 0u; s.litN++;
    if (s.mode == 0u || (engineShadow && s.mode == 1u) || s.maxRays == 0u || amount <= 0.003) return;   // (decided: as the game added it)
    // a ray candidate: the strongest so far takes the ray; the one it displaces joins the rest
    float3 xD = cD, xSC = cSC; float xS = cS, xw = amount; uint xi = lightIdx;
    if (amount > s.w0) {
        xD = s.c0D; xSC = s.c0SC; xS = s.c0S; xw = s.w0; xi = s.i0;
        s.c0D = cD; s.c0SC = cSC; s.c0S = cS; s.w0 = amount; s.i0 = lightIdx;
    }
    if (xi == 0xFFFFFFFFu) return;
    s.rD += xD; s.rS += xS; s.rSC += xSC; s.restW += xw;
    if (float(pcgNext(s.rng) >> 8) * (1.0 / 16777216.0) * s.restW < xw) { s.pk = xi; s.pD = xD; s.pS = xS; s.pSC = xSC; s.pw = xw; }
}

// the hidden part of the noted lights off the sums; true when a debug view has written the pixel instead
bool z12raysLocalEnd(inout Z12raysLocalShadows s, uint2 pix, float3 worldPos, inout float3 accumDiffuse, inout float accumSpecLum, inout float3 accumSpecColor) {
    uint rays = 0;
    float vis0 = 1.0, visR = 1.0;   // (the strongest's visibility; the pick's, with a second ray in the budget)
    bool pickRay = false;
    if (s.i0 != 0xFFFFFFFFu) {
        const ClusterLight L0 = clusterLights[s.i0];
        vis0 = localVisibility(worldPos, s.geoN, s.camDist, L0, normalize(L0.positionWS - worldPos), pix, 0u, s.frame);
        rays++;
    }
    if (s.maxRays > 1u && s.pk != 0xFFFFFFFFu) {
        const ClusterLight Lp = clusterLights[s.pk];
        visR = localVisibility(worldPos, s.geoN, s.camDist, Lp, normalize(Lp.positionWS - worldPos), pix, 1u, s.frame);
        rays++; pickRay = true;
    }
    if (s.mode != 0u && (z12raysFrame.Load(Z12RAYS_DEBUG) & 8192u)) {   // (debug: rays red, game-shadowed lights green, lights blue)
        lightinfoOut[pix] = float4(float(rays) * 0.5, float(s.engineN) * 0.5, float(s.litN) * 0.25, 0); return true;
    }
    // the rest's hidden part: the pick's own terms over its probability (pw / restW). Scaling the rest's whole sums by the
    // pick's visibility was exact only where each light's terms follow its weight (diffuse): a glossy road's highlight from a
    // visible lamp went with a hidden lamp's pick, and a hidden lamp's highlight stayed with a visible one's
    const float hid = pickRay && s.pw > 0.0 ? (1.0 - visR) * s.restW / s.pw : 0.0;   // (one ray: the rest unshadowed)
    accumDiffuse = max(accumDiffuse - s.c0D * (1.0 - vis0) - s.pD * hid, 0.0);
    accumSpecLum = max(accumSpecLum - s.c0S * (1.0 - vis0) - s.pS * hid, 0.0);
    accumSpecColor = max(accumSpecColor - s.c0SC * (1.0 - vis0) - s.pSC * hid, 0.0);
    return false;
}
