// X-Ray Native Realistic: the grey that heavy rain lays over all things (xrn_downpour.ps), also over what puddles mirror
#ifndef XRN_RAIN_AIR_H
#define XRN_RAIN_AIR_H
#include "xrn_tonemap.h"
uniform float4 xrn_downpour; // x: 0..1 how hard it rains, yz: wind that drives it (world x, z), m/s, w: 1 the eye is in the open

// per metre
float xrn_rain_grey(float amount) { return 0.014f * amount * sqrt(amount); }

// display values: far rain, and a drop before a dark wall
void xrn_rain_light(out float3 air, out float3 drop)
{
	float3 up = xrn_sky(float3(0.0f, 1.0f, 0.0f), XRN_ENV_MIPS);
	float eye = lerp(1.0f, XRN_NIGHT_EYE, xrn_is_night(dot(SRGBToLinear(up * env_color.rgb), LUMINANCE_VECTOR)));
	float3 light = (xrn_env_light(up, XRN_SKY_OPEN) + xrn_sun_on_ground() * (1.0f - xrn_sun_direct())) * eye;
	float scale = s_tonemap.Load(int3(0, 0, 0)).x;
	float4 low, high;
	xrn_tonemap(low, high, LinearTosRGB(light * 0.7f), scale);
	air = low.rgb;
	xrn_tonemap(low, high, LinearTosRGB(light * 1.35f), scale);
	drop = low.rgb;
}
#endif
