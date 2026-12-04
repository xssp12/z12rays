// Z12RAYS global exposure for BeamNG: replaces postFx/hdr/localExposureGlobalExposure.cs (same bindings, same output: exposure,
// metered luminance, long EV, short EV) to change how far night closes the picture down.
//
// The game's eye model (kept here as it is): the histogram (Z12RAYS's centre-weighted metering) trimmed to its 30..90th
// percentiles, dark pixels (scene log2 luminance -14..-4) faded out of it, the mean log luminance of the rest brought to the
// target luminance, highlight protection (when the 97th percentile would land past 2x the target once exposed, up to 2 EV
// of the excess is taken back), then a slow and a fast adaptation layer. At night this exposes the lit patches, not the
// scene, and the street lamps and headlights in view are the 97th percentile, so protection closes another ~2 EV: a night
// street's mid-tones end up ~4 EV (16x) darker on screen than a day street's. That is about what a perceptual key model
// predicts for an observer whose eye has dark-adapted to the scene (Krawczyk et al. 2005: key 0.03 at 0.01 cd/m^2 against
// 0.53 in daylight). The player is not that observer: they look at a display in a lit room, adapted to the room, so the
// display's dark end shows as near black and a night street reads as a few lit spots in black. Games that get night right
// (Cyberpunk 2077's Night City) keep it readable: the mid-tones a little under a day scene's, the blacks deep, and lights
// allowed to bloom and clip instead of closing the exposure.
//
// Two changes, both by the scene's metered luminance (scene units, cd/m^2; so they follow the light, not the clock):
//  - night bias (Z12RAYS_EXP_NIGHT EV): an exposure compensation that rises from 0 at Z12RAYS_EXP_NIGHT_HI to its full value at
//    Z12RAYS_EXP_NIGHT_LO (log2 cd/m^2, smooth in between; defaults 8 and 0.06 cd/m^2, 2.5 EV): day, dusk and a tunnel by day
//    (metered 30+ cd/m^2) are as before, a lit night street (0.24) opens ~2 EV, a dark forest road (0.11) ~2.3 EV;
//  - lights, not glare (Z12RAYS_EXP_PROTECT): highlight protection fades out over the same range (at night the brightest
//    percentile is lamps; their excess is theirs to clip and bloom, as an eye's glare, not a reason to dim the street).
// Debug bit 16: thread 0 writes the metered scene luminance, the bias, the protection and the target EV for the log.
//
// Built from the player's own copy of the game's pass: tools/build-kernels.py applies the changes above to it (its main
// becomes z12rays_exposure_main) and writes it to the build's game/ folder, which this file includes after the declarations
// the changes use.

[[vk::binding(6, 6)]] ByteAddressBuffer z12raysFrame : register(t5, space6);
[[vk::binding(7, 6)]] RWByteAddressBuffer z12raysSamples : register(u0, space6);

#define Z12RAYS_DEBUG_AT      292u
#define Z12RAYS_SAMPLE_CAP_AT 228u
#define Z12RAYS_EXP_NIGHT     512u   // float: night exposure bias at full night (EV; 0 = the game's model)
#define Z12RAYS_EXP_NIGHT_LO  516u   // float: scene log2 luminance (cd/m^2) where the bias is full
#define Z12RAYS_EXP_NIGHT_HI  520u   // float: scene log2 luminance where the bias starts
#define Z12RAYS_EXP_PROTECT   524u   // float: how much of the highlight protection fades at full night (0..1)

#include "game/localExposureGlobalExposure.cs.hlsl"
