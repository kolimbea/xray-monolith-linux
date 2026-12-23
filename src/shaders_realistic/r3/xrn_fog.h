// xrn_fog.h: X-Ray Native Realistic distance and height fog (replaces SSS's SSFX_HEIGHT_FOG in combine_1).
// Exponential height fog with the analytic ray integral (I. Quilez, "Better fog", 2010; C. Wenzel, "Real-time
// atmospheric effects in games", SIGGRAPH 2006) and a Henyey-Greenstein forward lobe toward the sun.
// The weather keeps control: its fog distances set the extinction (2 % transmittance at its far distance, fog
// starting at its near distance) and its fog colour the in-scattered light.
#ifndef XRN_FOG_H
#define XRN_FOG_H

#define XRN_FOG_HALF 60.0  // metres over which the fog density halves upwards (thicker in valleys)
#define XRN_FOG_SUN 0.015   // strength of the sun's forward scattering in the fog
#define XRN_FOG_G 0.65     // Henyey-Greenstein asymmetry (haze aerosols scatter forward)
#define XRN_FOG_SKY_TINT 0.6 // how much the fog takes the hue of the sky near the horizon in its direction

#include "xrn_flash.h"

#ifdef XRN_SKY_H
// Hue of the sky near the horizon in the view direction, brightness kept: distant things fade into the sky that is really
// behind them (warm towards a low sun, cold away from it) instead of into one flat colour.
float3 xrn_fog_sky_hue(float3 view_w)
{
	float3 s = SRGBToLinear(xrn_sky(normalize(float3(view_w.x, max(view_w.y, 0.05), view_w.z)), 4.0));
	return lerp(1.0, s / max(dot(s, LUMINANCE_VECTOR), 1e-3), XRN_FOG_SKY_TINT * (1.0 - saturate(3.0 * xrn_flash.w))); // lightning has its own colour
}
#else
float3 xrn_fog_sky_hue(float3 view_w) { return 1.0; }
#endif

// transmittance of the fog between the eye and a point dist metres away at world height world_py
float xrn_fog_transmittance(float dist, float world_py)
{
	const float inv_range = max(fog_params.w, 1e-6);
	const float near_d = max(-fog_params.x / inv_range, 0.0);
	const float range = max((1.0 - fog_params.x) / inv_range - near_d, 1.0);
	// the weather's fog distances are tuned for a linear ramp, so the optical depth grows with the square of the
	// distance (clear near the eye, 2 % left at the far distance) instead of front-loading haze into the near field
	const float d = max(dist - near_d, 0.0) / range;
	// mean density along the ray relative to the eye's height (analytic integral of exp(-k h))
	const float k = 0.6931 / XRN_FOG_HALF;
	const float kd = k * clamp(world_py - eye_position.y, -2.0 / k, 40.0 / k);
	const float avg = abs(kd) > 1e-3 ? (1.0 - exp(-kd)) / kd : 1.0;
	return exp(-3.912 * d * d * avg); // ln 50
}

// P: view-space position, world_py: its world height; color: gamma-encoded radiance (combine_1). Returns the fog
// amount (1 - transmittance), which combine_1 also uses to blend the sky.
// open_sky: 0 indoors .. 1: the haze of a room is not lit by the sky
// sun: 0 where the scattered sunlight is counted by itself (xrn_air.h)
float xrn_height_fog(float3 P, float world_py, inout float3 color, float open_sky, float sun = 1.0)
{
	const float transmittance = xrn_fog_transmittance(length(P), world_py);
	// light scattered toward the eye: the weather's fog colour plus the sun's forward lobe
	const float3 view_w = normalize(mul(m_inv_V, float4(P, 0)).xyz);
	const float cos_t = dot(view_w, -L_sun_dir_w.xyz);
	const float g = XRN_FOG_G;
	const float hg = min((1.0 - g * g) / pow(max(1.0 + g * g - 2.0 * g * cos_t, 1e-4), 1.5), 4.0);
	// the weather's fog colour is haze in daylight: in a room it gets as little of that light as the room does. Farther
	// than a room is long most of the air before a dark opening is outside again.
	const float daylight = lerp(0.05, 1.0, max(open_sky, smoothstep(30.0, 80.0, length(P))));
	const float3 inscatter = daylight * (1.0 - 0.55 * saturate(xrn_flash.w)) * SRGBToLinear(fog_color.rgb) * lerp(1.0, xrn_fog_sky_hue(view_w), open_sky) + sun * open_sky * XRN_FOG_SUN * hg * SRGBToLinear(saturate(Ldynamic_color.rgb));
	// air scatters blue light most: what is left of a distant thing loses blue, and the haze before it is bluish
	const float3 t3 = pow(transmittance, lerp(1.0, float3(0.88, 1.0, 1.2), open_sky));
	color = LinearTosRGB(lerp(inscatter, SRGBToLinear(color), t3));
	return 1.0 - transmittance;
}
#endif
