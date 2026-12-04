// Z12RAYS ray-traced fog lighting for BeamNG: replaces the height/aerial fog pass (postFx/fog.cs.hlsl: same bindings, same
// output). The game lights its homogeneous height fog with the full sun everywhere along the view ray (Henyey-Greenstein
// phase) plus the sky's zenith irradiance, so fog under trees, bridges and in tunnels glows as if in open sun and there are
// no shafts. Here the sun part is weighted by the sun's visibility along the ray: per pixel and frame one point is drawn
// with probability proportional to how much of the pixel's in-scattered light comes from there (the height fog's
// transmittance, inverted by bisection) and one ray tests the sun from it (alpha-tested leaves let light through, as the
// sun shadows do). Unshadowed, the expectation is exactly the game's fog; TAA averages the samples. Where the fog is thick,
// the engine's local lights scatter in it too from the same point (headlight beams, lamp halos), with a shadow ray to one
// of them; the game's fog has none. The sky's own in-scattering (aerial perspective from its LUT volume) and the ambient
// part stay as the game computes them.
//
// Built from the player's own copy of the game's pass: tools/build-kernels.py includes z12rays_rt_fog_lib.hlsli into it before its
// main, renames the main to z12rays_fog_main and calls z12raysFogPass after the height fog (every thread of the group, so threads
// outside the image no longer return before it), then this file includes the result.
#define sunDirection gameFogSunDirection   // (the fog constants' member; Z12RAYS's helper of that name reads the pass constants)
#include "game/fog.cs.hlsl"
