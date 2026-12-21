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

#if defined(XRN_COMBINE) && defined(SSFX_READY) && !defined(ATMOS_SHARED_H)
// Hue of the sky toward the horizon in the view direction, luminance-normalised so the weather's fog brightness is
// kept: distant fog then blends into the sky behind it (warm toward a low sun, cold away from it) instead of one
// flat colour. Idea: Unreal Engine's "inscattering color cubemap" for exponential height fog (engine docs).
float3 xrn_fog_sky_hue(float3 view_w)
{
	const float3 d = normalize(float3(view_w.x, max(view_w.y, 0.05), view_w.z));
	float3 s = lerp(sky_s0.SampleLevel(smp_rtlinear, d, 5).rgb, sky_s1.SampleLevel(smp_rtlinear, d, 5).rgb, env_color.w);
	s = SRGBToLinear(s);
	return lerp(1.0, s / max(dot(s, LUMINANCE_VECTOR), 1e-3), XRN_FOG_SKY_TINT);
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
float xrn_height_fog(float3 P, float world_py, inout float3 color)
{
	const float transmittance = xrn_fog_transmittance(length(P), world_py);
	// light scattered toward the eye: the weather's fog colour plus the sun's forward lobe
	const float3 view_w = normalize(mul(m_inv_V, float4(P, 0)).xyz);
	const float cos_t = dot(view_w, -L_sun_dir_w.xyz);
	const float g = XRN_FOG_G;
	const float hg = min((1.0 - g * g) / pow(max(1.0 + g * g - 2.0 * g * cos_t, 1e-4), 1.5), 4.0);
	const float3 inscatter = SRGBToLinear(fog_color.rgb) * xrn_fog_sky_hue(view_w) + XRN_FOG_SUN * hg * SRGBToLinear(saturate(Ldynamic_color.rgb));
	color = LinearTosRGB(lerp(inscatter, SRGBToLinear(color), transmittance));
	return 1.0 - transmittance;
}
#endif
