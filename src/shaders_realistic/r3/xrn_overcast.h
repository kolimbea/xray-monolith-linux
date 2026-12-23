// X-Ray Native Realistic: the sun behind clouds. Clouds do not swallow its light, they scatter it: the share taken from
// the direct sun comes back from the whole sky (xrn_sky.h), so grey days have soft faint shadows and no black shade.
#ifndef XRN_OVERCAST_H
#define XRN_OVERCAST_H
uniform float4 xrn_overcast; // x: 0 clear sky .. 1 shut, y: 1 = moonlight, z: 1 = day outdoors (engine: weather, clock),
                             // w: 1 = the burning sky of an emission at night
#define XRN_SUN_THROUGH_CLOUDS 0.2f
// 1 at night: the eye sees shapes without colour. A sky as dark as at night is not enough by day, under a storm
float xrn_is_night(float sky_lum) { return (1.0f - smoothstep(0.004f, 0.03f, sky_lum)) * (1.0f - max(xrn_overcast.z, xrn_overcast.w)); }
#define XRN_NIGHT_EYE 0.35f
// only out of doors: in a room the eyes are used to its lamps, whatever the hour
float xrn_night_outdoors(float hemi) { return smoothstep(0.01f, 0.1f, hemi); }
float xrn_sun_direct() { return lerp(1.0f, XRN_SUN_THROUGH_CLOUDS, saturate(xrn_overcast.x)); }
// the weathers' moon is a sixth of their sun, the real one a 400,000th: shapes and shadows show in it, no more
float xrn_moonlight() { return lerp(1.0f, 0.4f, xrn_overcast.y); }
#endif
