// Z12RAYS ray-traced sun shadows for BeamNG's forward-lit surfaces: translucent materials (glass), the forward materials of the
// planar water reflection, water, particles (smoke). Their shadow-map lookups (PSSM cascades + the player-vehicle map) become
// rays through Z12RAYS's scene while it is valid; the game's lookup otherwise (no scene yet, rt_translucent=0 in the frame
// constants). tools/build-forward.py compiles the game's own sources (copies patched at each lookup) with Z12RAYS_RT_FORWARD, the same
// defines and register shifts as the game, then gives every game resource the game's binding; the RT core swaps the game's
// pipeline for one with this shader and binds set 5 (the game's bindless set) and set 6 (Z12RAYS's, this frame's slot).
#ifndef Z12RAYS_RT_FORWARD_HLSLI
#define Z12RAYS_RT_FORWARD_HLSLI
#pragma push_macro("sunDirection")   // (water declares a uniform of that name: Z12RAYS's helper is renamed in this header)
#undef sunDirection
#define sunDirection z12raysSunDirection
#include "z12rays_rt_common.hlsli"

#define Z12RAYS_FWD       412   // uint: forward shadows (0 the game's shadow maps, 1 ray traced, 2/3 debug: see z12raysFwdDebug)
#define Z12RAYS_FWD_RAYS  416   // uint: sun rays per pixel (1..4) on translucent surfaces and water
#define Z12RAYS_FWD_LOCAL 420   // uint: local-light shadow rays per forward pixel at most (0: none, as the game: its forward lights cast no shadows)

bool z12raysFwdActive() {
    return z12raysFrame.Load(Z12RAYS_FWD) != 0 && (z12raysFrame.Load(Z12RAYS_VALID) & 3u) != 0 && frameAddr(Z12RAYS_PASS) != 0
        && z12raysFrame.Load(Z12RAYS_EYE_OFF) != 0xFFFFFFFFu;
}


float z12raysFwdDebug(float vis) {   // (2: traced surfaces at half contrast; 3: traced surfaces fully shadowed, to see which are)
    const uint m = z12raysFrame.Load(Z12RAYS_FWD);
    return m == 2u ? 0.5 + 0.5 * vis : m == 3u ? 0.0 : vis;
}

// the sun's disc around toSun: an orthonormal frame (T, B) and the disc point for xi in [0,1)^2
float3 z12raysFwdDiscDir(float3 toSun, float2 xi, float cone) {
    const float sgn = toSun.z >= 0 ? 1.0 : -1.0;
    const float aa = -1.0 / (sgn + toSun.z), bb = toSun.x * toSun.y * aa;
    const float3 T = float3(1 + sgn * toSun.x * toSun.x * aa, sgn * bb, -sgn * toSun.x), B = float3(bb, sgn + toSun.y * toSun.y * aa, -toSun.y);
    const float r = cone * sqrt(xi.x), phi = 6.28318531 * xi.y;
    return normalize(toSun + T * (r * cos(phi)) + B * (r * sin(phi)));
}

// sun visibility at a surface point (absolute world position; n: a surface normal, either side: the ray starts on the sun's
// side of the surface, offset as the screen's sun shadows do), from `rays` points of the sun's disc stratified over the
// frames (R2 walk from per-pixel noise): penumbrae widen with the gap to the caster as on screen; TAA averages the frames.
// The screen's rules (occluded()): clear alpha-tested texels and vehicle glass pass light, the static world's translucent
// surfaces block it, terrain met from below or in a hole is skipped, deep foliage counts as blocked.
float z12raysFwdSurfaceVis(float3 pos, float3 n, float2 pix) {
    const float3 toSun = sunDirection(frameAddr(Z12RAYS_PASS));
    const float dist = length(pos - z12raysCameraPos());
    float3 sn = dot(n, n) > 1e-8 ? normalize(n) : toSun;
    if (dot(sn, toSun) < 0) sn = -sn;
    const float3 origin = pos + sn * (0.015 + dist * 0.0012) + toSun * (0.01 + dist * 0.0005);
    const uint rays = clamp(z12raysFrame.Load(Z12RAYS_FWD_RAYS), 1u, 4u);
    const float cone = asfloat(z12raysFrame.Load(Z12RAYS_SUN_CONE));
    const uint frame = z12raysFrame.Load(Z12RAYS_FRAME_NO);
    const float2 xi = z12raysStrat3(uint2(pix), frame);   // (stratified over 3 x 3 pixels and the frames; see z12raysStrat3)
    float lit = 0;
    // a vehicle seen from more than 8 m: no shadow from moving geometry within a hand's width of the start. Traffic cars are
    // their low levels of detail in the scene, and the smooth surface the game shades lies inside their facets by more than the
    // offset: rows of dark teeth over a rear bumper near the sun's terminator, shifting as the car drove ahead of the camera.
    // (Its own car up close keeps every self-shadow; a car's real ones, body over wheels and spoiler over bumper, lie farther.)
    g_dynSkipT = dist > 8.0 ? 0.08 + dist * 0.004 : 0.0;
    [loop] for (uint k = 0; k < rays; k++) {
        const float2 xk = frac(xi + float2(k & 1u, k >> 1) * 0.5);
        lit += occluded(origin, z12raysFwdDiscDir(toSun, xk, cone), 20000.0) ? 0.0 : 1.0;
    }
    g_dynSkipT = 0.0;
    return z12raysFwdDebug(lit / float(rays));
}

// sun visibility at a point in the air (a particle): one ray to the disc's centre (stable per vertex; the vertex shader
// interpolates it across the billboard)
float z12raysFwdPointVis(float3 pos) {
    const float3 toSun = sunDirection(frameAddr(Z12RAYS_PASS));
    const float dist = length(pos - z12raysCameraPos());
    return z12raysFwdDebug(occluded(pos + toSun * (0.05 + dist * 0.0005), toSun, 20000.0) ? 0.0 : 1.0);
}
// visibility of a local light's emitter (a random point of its sphere, sourceRadius, else 3 cm) from a forward surface point:
// the screen's lamp-shadow rules (occluded(); the ray ends lampGap short of the lamp: its own housing)
float z12raysFwdLocalVis(float3 P, float3 n, float3 lightPos, float sourceRadius, float2 pix, uint k, bool shortGap) {
    const float rs = sourceRadius > 0.0 ? min(sourceRadius, 0.5) : 0.03;
    const uint frame = z12raysFrame.Load(Z12RAYS_FRAME_NO);
    const float2 xi = z12raysStrat3(uint2(pix) + uint2(k, 2u * k), frame + 7919u * k);
    float3 toL = lightPos - P;
    float3 sn = dot(n, n) > 1e-8 ? normalize(n) : normalize(toL);
    if (dot(sn, toL) < 0) sn = -sn;
    const float3 o = P + sn * (0.01 + length(P - z12raysCameraPos()) * 0.0012);
    const float3 l = normalize(lightPos - o);   // (a point of the emitter's disc facing the surface)
    const float sg = l.z >= 0 ? 1.0 : -1.0;
    const float aa = -1.0 / (sg + l.z), bb = l.x * l.y * aa;
    const float3 T = float3(1 + sg * l.x * l.x * aa, sg * bb, -sg * l.x), B = float3(bb, sg + l.y * l.y * aa, -l.y);
    const float r = rs * sqrt(xi.x), phi = 6.28318531 * xi.y;
    float3 d = lightPos + T * (r * cos(phi)) + B * (r * sin(phi)) - o;
    const float len = length(d);
    d /= max(len, 1e-6);
    const float tmax = len - lampGap(len, shortGap);
    if (tmax <= 0.03) return 1.0;
    return occluded(o, d, tmax) ? 0.0 : 1.0;
}
// a mirror's reflection, ray traced: car mirrors show the game's cubemap captured around the car (the car's centre as the
// viewpoint, coarse faces updated in turns, the car itself missing). One ray from the mirror's surface along the reflection,
// through glass and clear texels as the reflection pass looks, the hit lit as that pass lights the hits it shades itself
// (sun with its ray-traced shadow, sky, local lights, bounce light from the world cache, emission), textures at the pixel's
// footprint. False where the ray meets nothing (the caller keeps the cubemap: the sky) or no scene is ready.
#define Z12RAYS_MIRRORS 432   // uint: 1 = ray-traced mirrors (2: without the traced clear coat of car paint seen in them, A/B)
// the game's own lit pixel for a world point seen last frame (its HDR scene history, reprojected with the view the AO pass
// published this frame; the stored depth must match): what the main view shows there, every light and the game's AO
bool z12raysFwdLitPixel(float3 world, out float3 L) {
    L = 0;
    const uint o = Z12RAYS_LIT_VIEW_AT();
    if (z12raysFrame.Load(Z12RAYS_LIT) == 0 || z12raysSamples.Load(o + 80) != z12raysFrame.Load(Z12RAYS_FRAME_NO)) return false;
    const float4x4 m = float4x4(asfloat(z12raysSamples.Load4(o)), asfloat(z12raysSamples.Load4(o + 16)), asfloat(z12raysSamples.Load4(o + 32)), asfloat(z12raysSamples.Load4(o + 48)));
    const float4 pc = mul(m, float4(world - asfloat(z12raysSamples.Load3(o + 96)) + asfloat(z12raysSamples.Load4(o + 64)).xyz, 1.0));   // (the view's own camera)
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
// a mirror: the engine's focused mirror materials, and (dynamic mirrors off: no focus vectors) any polished metal in a forward
// pass with a cubemap (BeamNG's mirror materials: translucent without blending, metallic, roughness 0 or 0.102)
bool z12raysFwdIsMirror(float roughness, float3 specColor) { return roughness <= 0.12 && dot(specColor, float3(0.2126, 0.7152, 0.0722)) >= 0.5; }

#define Z12RAYS_GLASS 464   // uint: 1 = ray-traced reflections on smooth forward glass (car and building windows)
#define Z12RAYS_MIRROR_Q 472   // uint bits (car mirrors and glass): 1 the ray cone from the reflected direction's change per pixel,
                           // 2 four local-light shadow picks per mirror hit, 4 the light cache blended between cells, 8 A/B stripes
                           // (odd 64-px columns without bits 1-4, the same scene side by side while driving)
// the reflected direction's change per pixel (radians), set by the shader from screen derivatives before the call: a door
// mirror is convex (or focused), its rays fan out ~2x faster than the camera's pixels, and a cone of the camera's pixel
// picked texture mips too fine for it (sparkling asphalt and concrete in the mirror while driving)
static float g_fwdPixSpread = 0;
static bool g_fwdTraced = false;
// (debug, rt_mirror_quality bit 16: every pixel the reflection hooks reach, painted by the branch it takes)
bool z12raysFwdBranchView() { return (z12raysFrame.Load(Z12RAYS_MIRROR_Q) & 16u) != 0; }   // (this pixel's reflection was traced: the shader leaves the screen AO and SSR off it)
float z12raysFwdSpread(float3 r) { const float3 dx = ddx(r), dy = ddy(r); const float s = sqrt(max(dot(dx, dx), dot(dy, dy))); return isfinite(s) ? s : 0.0; }
// smooth glass in a forward pass (not a mirror): its reflection is a sharp picture of the scene, where the game shows its
// cubemap captured around the car (the sky and coarse faces; from inside, the windscreen reflected the sky over the street)
bool z12raysFwdIsGlass(float roughness) { return roughness <= 0.2 && z12raysFwdActive() && z12raysFrame.Load(Z12RAYS_GLASS) != 0; }
// Z12RAYS_GLASS bits past 1: 2 one ray per 2 x 2 pixels (below), 4 a glass ray's hit is the game's own pixel wherever the main view
// showed it last frame (any surface, not only rough ones), 8 A/B stripes (odd 64-px columns: every pixel traces, none of the
// savings here), 16 by day lamps light glass hits only where they see neither sun nor sky (g_locNightOnly), 32 the first hit only (no looking
// through glass, clear texels and road decal layers), 64 no fog over the reflection, 128 glass rays end at 100 m, 256
// (measurement) hits flat grey: the trace alone, 512 the sun's visibility at static hits from the light cache (no shadow ray)
uint z12raysFwdGlassBits(float2 pix) {
    const uint gm = z12raysFrame.Load(Z12RAYS_GLASS);
    return (gm & 8u) && ((uint(pix.x) >> 6) & 1u) ? 1u : gm;
}
//
// glass traced in 2 x 2 blocks: one pixel of each block traces the reflection, a different one each frame (TL, BR, TR, BL in
// turn), and the block's other glass pixels take its result; TAA averages the four over frames. The reflection is faint (4 % head
// on, ~15 % at a windscreen's slant) and the trace with its hit shading was ~7 ms from the driver's seat. Quad operations: these
// run where the game's shader took screen derivatives (the block together). A pixel the alpha test killed answers nothing
// meaningful: each pixel sends a token of its position and frame, and a neighbour whose token is wrong counts as absent, so the
// live pixels agree on the pick and never take a killed one's registers
struct FwdQuad { uint me; uint pick; bool share; uint2 p; };   // (pick 4: no pixel of the block wants glass)
uint z12raysQuadTok(uint2 p) {
    uint h = p.x * 0x8DA6B343u ^ p.y * 0xD8163841u ^ z12raysFrame.Load(Z12RAYS_FRAME_NO) * 0xCB1AB31Fu;
    h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12;
    return h & ~1u;
}
FwdQuad z12raysFwdGlassQuad(bool want, float2 pix) {
    FwdQuad q;
    const uint2 p = uint2(pix);
    q.me = (p.x & 1u) | ((p.y & 1u) << 1);
    q.p = p;
    q.share = (z12raysFwdGlassBits(pix) & 2u) != 0;
    const uint v = z12raysQuadTok(p) | (want ? 1u : 0u);   // (the swaps run either way: the block stays together)
    const uint vx = QuadReadAcrossX(v), vy = QuadReadAcrossY(v), vd = QuadReadAcrossDiagonal(v);
    uint wants = (want ? 1u : 0u) << q.me;
    if (vx == (z12raysQuadTok(p ^ uint2(1, 0)) | 1u)) wants |= 1u << (q.me ^ 1u);
    if (vy == (z12raysQuadTok(p ^ uint2(0, 1)) | 1u)) wants |= 1u << (q.me ^ 2u);
    if (vd == (z12raysQuadTok(p ^ uint2(1, 1)) | 1u)) wants |= 1u << (q.me ^ 3u);
    const uint start = (0x9Cu >> (2u * (z12raysFrame.Load(Z12RAYS_FRAME_NO) & 3u))) & 3u;   // (0, 3, 1, 2: diagonal neighbours in turn)
    q.pick = 4u;
    [unroll] for (uint k = 0; k < 4; k++) { const uint l = (start + k) & 3u; if (q.pick == 4u && ((wants >> l) & 1u)) q.pick = l; }
    return q;
}
// whether this pixel traces its glass reflection (want: it is smooth glass)
bool z12raysFwdGlassTraces(FwdQuad q, bool want) { return q.share ? q.pick == q.me : want; }
// after the trace, where the block is together again: a glass pixel that did not trace takes the block's ray (its radiance and
// whether it hit; the caller weights it with its own Fresnel term)
void z12raysFwdGlassTake(FwdQuad q, bool want, inout float3 refl, inout bool ok) {
    const float3 rx = QuadReadAcrossX(refl), ry = QuadReadAcrossY(refl), rd = QuadReadAcrossDiagonal(refl);
    const uint o = z12raysQuadTok(q.p) | (ok ? 1u : 0u);   // (the tracer's token too: a lane that did not rejoin the block reads as absent)
    const uint ox = QuadReadAcrossX(o), oy = QuadReadAcrossY(o), od = QuadReadAcrossDiagonal(o);
    if (!q.share || !want || q.pick > 3u || q.pick == q.me) return;
    const uint rel = q.pick ^ q.me;
    refl = rel == 1u ? rx : rel == 2u ? ry : rd;
    ok = (rel == 1u ? ox : rel == 2u ? oy : od) == (z12raysQuadTok(q.p ^ uint2(rel & 1u, rel >> 1)) | 1u) && all(isfinite(refl)) && all(refl >= 0);
}

// one reflection ray from a forward surface (glass = false: a mirror; true: a window), the hit lit as the reflection pass
// lights the hits it shades itself; a mirror also traces its hit's clear coat (car paint) instead of the sky SH there
bool z12raysFwdReflection(float3 pos, float3 n, float3 dir, float2 pix, bool glass, out float3 radiance) {
    radiance = 0;
    const uint gb = glass ? z12raysFwdGlassBits(pix) : 0u;   // (glass: what it saves, Z12RAYS_GLASS bits)
    const float dist = length(pos - z12raysCameraPos());
    if (glass && dist > 250.0) return false;   // (far windows: the cubemap; their reflection is a few pixels)
    if (dot(n, dir) < 0) n = -n;
    const float3 o = pos + n * (0.004 + dist * 0.0005);
    uint mq = z12raysFrame.Load(Z12RAYS_MIRROR_Q);
    if ((mq & 8u) && ((uint(pix.x) >> 6) & 1u)) mq = 0;   // (A/B while driving: odd 64-px columns without the improvements, same scene)
    g_coneW0 = 0.0005 * dist; g_coneSpread = 0.0005;   // (about one pixel of the camera's view)
    if ((mq & 1u) && g_fwdPixSpread > 0) g_coneSpread = clamp(g_fwdPixSpread, 0.0005, 0.05);   // (the mirror's own fan of rays)
    g_skyRays = glass ? 1 : 4;   // (only TAA averages a mirror: one sky ray a hit left grain where the sky is partly hidden)
    g_locPicks = !glass && (mq & 2u) ? 4u : 1u;
    g_cacheSmooth = (mq & 4u) != 0;
    // lamps light the hit unshadowed, as in the reflection pass: their shadow rays (reservoir picks, a new pick every frame) had
    // no denoiser here, and windows, the windscreen's dotted band and the mirrors flickered at night with the game paused
    // (the cabin: 0.085 stops frame to frame against 0.03 without these reflections)
    g_locShadowRays = false;
    const float maxT = glass ? min(asfloat(z12raysFrame.Load(Z12RAYS_MAX_T)), (gb & 128u) ? 100.0 : 400.0) : asfloat(z12raysFrame.Load(Z12RAYS_MAX_T));
    float t; uint inst, prim; float2 bary;
    if (!traceClosest(o, dir, 0.0, maxT, t, inst, prim, bary)) return false;
    const EmissiveParams ep = emissiveParams();
    bool backside = false;
    float tTotal = t;
    float3 decAlb = 0; float decW = 1;   // road decal stacks the ray passed: their colour so far, the share left for what is under them
    float stackEnd = -1; bool stackTop = false;   // (how far the last stack reaches; the hit is a stack's top layer, covering wholly)
    const uint steps = (gb & 32u) ? 0u : 12u;
    if (gb & 32u) backside = vehicleBackFace(inst, prim, bary, dir);   // (the first hit only: still the inside of a car's body)
    [loop] for (uint step = 0, skip = 0; step < steps && skip < 6; step++) {   // (glass, translucent and alpha-tested surfaces: look through them)
        if (vehicleBackFace(inst, prim, bary, dir)) { backside = true; break; }
        const bool dec = inst == 0 && triDecal(inst, prim);
        if (dec && tTotal <= stackEnd) { }   // (a layer of the stack blended already: through, not counted)
        else if (dec) {   // road decals: the layers lying here, blended in the game's order
            const DecalStack st = roadDecalStack(o, dir, tTotal, ep);
            stackEnd = st.end;
            decAlb += decW * st.alb; decW *= st.w;
            if (decW <= 0.02) { prim = st.prim; bary = st.bary; tTotal = st.t; stackTop = true; break; }
            skip++;
        }
        else {
            const Surface hs = hitSurface(inst, prim, bary, dir, tTotal, ep, false);
            const float op = hs.opacity;
            if (inst == 0 && op > 0.0 && op < 1.0 && staticOverlay(o, dir, tTotal, hs.geoNormal)) { decAlb += decW * op * hs.albedo; decW *= 1.0 - op; }   // (an overlay: blended)
            else if (op >= 0.5 || (inst == 0 && op > 0.0)) break;   // (static glass: building windows are shells, seen through they were black)
            skip++;
        }
        float t2;
        if (maxT - tTotal <= 0.01 || !traceClosest(o + dir * (tTotal + 0.002), dir, 0.0, maxT - tTotal, t2, inst, prim, bary)) return false;
        tTotal += t2 + 0.002;
    }
    if (gb & 256u) { radiance = float3(0.5, 0.5, 0.5) * ep.exposure; return true; }   // (measurement: the trace alone)
    Surface s = hitSurface(inst, prim, bary, dir, tTotal, ep, true);
    // (the stack over what lies under it; the game's own pixel, where the main view had it, has its decals already)
    s.albedo = stackTop ? decAlb / max(1 - decW, 1e-3) : decAlb + decW * s.albedo;
    if (backside) backsideSurface(s, dir);
    const float3 hp = o + dir * tTotal;
    float3 lit;   // rough, non-metal, non-glowing surfaces the main view showed last frame: the game's own pixel (as the bounce light)
    const uint seed = (uint(pix.x) * 1973u + uint(pix.y) * 9277u + z12raysFrame.Load(Z12RAYS_FRAME_NO) * 26699u) | 1u;
    bool usedLit = false;
    // (glass, Z12RAYS_GLASS bit 4: any surface the main view showed; its view-dependent part is the camera's, faint in a window)
    const bool anyLit = (gb & 4u) != 0;
    if (!backside && dot(s.emissive, 1) <= 1e-4 && (anyLit || (s.roughness > 0.35 && s.metallic < 0.5 && s.clearCoat < 0.3)) && z12raysFwdLitPixel(hp, lit)) { radiance = lit; usedLit = true; }
    else {
        g_coatEnvW = 0;
        g_locNightOnly = (gb & 16u) != 0;
        const HitShade h = shadeHit(s, hp, dir, ep, seed, true, !glass, (gb & 512u) != 0);
        radiance = h.model + h.loc;
        // car paint seen in a mirror: its clear coat reflects the street, not the blurred sky (the flank went pink at a slant).
        // One ray along the coat's mirror direction; its hit is the game's pixel when the main view had it, else shaded
        // without local lights; a miss is the sky, which the SH term already is. Vehicles only (road decals carry a coat
        // value too: traced, the road behind the car in the mirror turned into a wet-looking reflection of the sky)
        if (!glass && !backside && inst != 0 && z12raysFrame.Load(Z12RAYS_MIRRORS) == 1 && g_coatEnvW > 0.02 && s.coatRoughness < 0.2) {
            const float3 cOut = g_coatEnvOut;
            const float cW = g_coatEnvW;
            // the coat's mirror direction from the smooth normal (the base layer's normal map lies under the coat), kept above
            // the panel: at the slant a door mirror sees the flank at, the mapped normal sent rays into the body, whose inside
            // they hit (dark spots in a regular pattern, "polka dots")
            float3 r2 = reflect(dir, s.smoothNormal);
            const float below = dot(s.geoNormal, r2);
            if (below < 0.03) r2 = normalize(r2 + s.geoNormal * (0.03 - below));
            const float3 o2 = hp + s.geoNormal * 0.02;
            float t2; uint i2, p2; float2 b2;
            bool hit2 = traceClosest(o2, r2, 0.0, maxT, t2, i2, p2, b2);
            if (hit2 && t2 < 0.08 && i2 != 0) {   // (the panel's own facets: in concave parts of a flexmesh they rise over the offset)
                float t3;
                hit2 = traceClosest(o2 + r2 * (t2 + 0.005), r2, 0.0, maxT, t3, i2, p2, b2);
                t2 += t3 + 0.005;
            }
            if (hit2) {
                const float3 hp2 = o2 + r2 * t2;
                float3 l2;
                if (!z12raysFwdLitPixel(hp2, l2)) {
                    g_skyRays = 1;
                    const Surface s2 = hitSurface(i2, p2, b2, r2, t2, ep, true);
                    l2 = shadeHit(s2, hp2, r2, ep, seed * 747796405u + 1u, false).model;
                }
                radiance += cW * l2 - cOut;
                radiance = max(radiance, 0);
            }
        }
        const uint dbgm = z12raysFrame.Load(Z12RAYS_DEBUG);   // (debug bit 30: the sun term alone; 31: the sky term alone (diffuse + environment); both: the bounce light alone x8)
        if ((dbgm >> 30) == 1u) radiance = h.sunTerm * frameF4(Z12RAYS_KS).rgb;
        if ((dbgm >> 30) == 2u) radiance = h.amb * frameF4(Z12RAYS_KA).rgb;
        if ((dbgm >> 30) == 3u) radiance = h.bounce * 8.0;
    }
    // the air between the reflecting surface and what it shows: the game's scene-lit fog over that segment (its forward
    // materials apply it from the camera to themselves only; a far building in a mirror was as crisp as a near one). The
    // game's own pixel (last frame's scene) is left as it is
#ifdef Z12RAYS_FWD_HAZE   // (material shaders: water and particles have no material fog parameters)
    if (!usedLit && (gb & 64u) == 0) radiance = applySceneLitFog(radiance, computeSceneLitFog(o, o + dir * tTotal, fogData.x, fogData.z, makeMaterialLitFogParams()));
#endif
    if (z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 23)) radiance = glass ? float3(0, 8, 8) : float3(8, 0, 8);   // (debug: the mirrors traced here magenta, windows cyan)
    if (z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 27)) radiance = (s.normal * 0.5 + 0.5) * 2.0;      // (debug: the hit's shading normal)
    if (z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 28)) radiance = (s.geoNormal * 0.5 + 0.5) * 2.0;   // (debug: its triangle's normal)
    if (z12raysFrame.Load(Z12RAYS_DEBUG) & (1u << 26))   // (debug: what the mirror ray hit: vehicle red, terrain green, static mesh or a covering road decal stack blue, tinted yellow by road decals partly covering it; bright = the game's pixel)
        radiance = (stackTop ? float3(0, 0, 2) : lerp(inst != 0 ? float3(2, 0, 0) : (s.kind & 3u) >= 2u ? float3(0, 2, 0) : float3(0, 0, 2), float3(2, 2, 0), 1 - decW)) * (z12raysFwdLitPixel(hp, lit) ? 2.0 : 0.5);   // (blue: road decals covering it whole; yellow: partly, over what lies under)
    return all(isfinite(radiance));
}
bool z12raysFwdMirrorsOn() { return z12raysFwdActive() && z12raysFrame.Load(Z12RAYS_MIRRORS) != 0; }
bool z12raysFwdMirror(float3 pos, float3 n, float3 dir, float2 pix, out float3 radiance) {
    radiance = 0;
    if (!z12raysFwdActive() || z12raysFrame.Load(Z12RAYS_MIRRORS) == 0) return false;
    return z12raysFwdReflection(pos, n, dir, pix, false, radiance);
}
bool z12raysFwdGlass(float3 pos, float3 n, float3 dir, float2 pix, out float3 radiance) {
    radiance = 0;
    return z12raysFwdReflection(pos, n, dir, pix, true, radiance);
}

#pragma pop_macro("sunDirection")
#endif
