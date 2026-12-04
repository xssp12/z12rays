// Z12RAYS auto-exposure metering for BeamNG: replaces the exposure histogram pass (postFx/hdr/localExposureHistogram.cs) with
// the same bindings and the same output, so the game's own eye-adaptation model (percentile trimming, highlight protection,
// slow and fast adaptation) runs unchanged on it. Only the metering mask differs.
//
// The game weights pixels with a Gaussian of 0.3 x the screen size around its centre, which is almost flat: from the
// driver's seat the dark cabin fills half the frame and pulls the exposure up until the sunlit street outside, the thing
// the driver is looking at, is close to white. A real eye adapts to what it is looking at (the central ~20-30 degrees of
// the visual field set the adaptation state; the periphery adds glare but little adaptation). Here the mask is a Gaussian
// around the view centre in units of the image height (so the same angle at any aspect ratio), sigma = Z12RAYS_METER_SIGMA,
// plus a small floor (Z12RAYS_METER_FLOOR) so a bright periphery still counts: looking out of the windscreen the street is
// exposed as it would be from outside the car; looking at the dashboard, the dashboard is.
//
// Built from the player's own copy of the game's pass: tools/build-kernels.py renames its main to z12rays_meter_main and replaces
// its weight with z12raysMeterWeight below (everything else, including the output contract, is the game's), then this file
// includes the result.

#define Z12RAYS_METER_SIGMA 436   // float: mask sigma in image heights (frame constants)
#define Z12RAYS_METER_FLOOR 440   // float: mask floor weight (0..1)
[[vk::binding(6, 6)]] ByteAddressBuffer z12raysFrame : register(t5, space6);

// the metering weight of scene pixel p in an image of dims pixels: a Gaussian around the view centre in image heights
float z12raysMeterWeight(uint2 p, uint2 dims) {
    const float sigma = max(asfloat(z12raysFrame.Load(Z12RAYS_METER_SIGMA)), 1e-3);
    const float floorW = saturate(asfloat(z12raysFrame.Load(Z12RAYS_METER_FLOOR)));
    const float2 size = float2(dims);
    const float2 d = ((float2(p) + 0.5) / size - 0.5) * float2(size.x / max(size.y, 1.0), 1.0);   // offset from the centre
    return floorW + (1.0 - floorW) * exp(-dot(d, d) / (2.0 * sigma * sigma));
}

#include "game/localExposureHistogram.cs.hlsl"
