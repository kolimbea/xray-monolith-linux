// X-Ray Native Realistic: ambient light of the weather's sky for one surface.
//  - diffuse: the sky from the side the surface faces, and light coming back from the ground (sky and sun) for the
//    side that faces down; flat ambient made rooms and shaded walls look cut out
//  - specular: split sum (B. Karis, "Real shading in Unreal Engine 4", 2013) with specular occlusion from the ambient
//    occlusion (S. Lagarde, C. de Rousiers, "Moving Frostbite to PBR", 2014)
//  - coloured multi-bounce occlusion: Jimenez et al., "Practical real-time strategies for accurate indirect
//    occlusion", 2016
#ifndef XRN_SKY_H
#define XRN_SKY_H

#include "xrn_flash.h"
#include "xrn_overcast.h"

TextureCube env_s0;
TextureCube env_s1;
uniform float4 env_color; // rgb tint of the weather, w weight of env_s1

#ifdef XRN_LIGHT_H
uniform float4 xrn_mirror_on; // x: 1 reflections are drawn for this view
#endif
#define XRN_ENV_MIPS 5.0f
#define XRN_GROUND_ALBEDO float3(0.17f, 0.15f, 0.12f)
// what comes back from soil, brick and dirty walls is brown, but the eye that lives in this light takes a good part of it
// for white, as with the blue of the sky and the yellow of bulbs: skin, wood and paint keep their own colour
float3 xrn_eye_white(float3 light) { return lerp(dot(light, float3(0.2126f, 0.7152f, 0.0722f)).xxx, light, 0.5f); }

// the engine's sky cubes hold only the half above the horizon, stretched over the whole cube
float3 xrn_sky_dir(float3 d)
{
	d.y = max(d.y, 0.0f);
	float3 a = abs(d);
	d /= max(a.x, max(a.y, a.z));
	if (d.y < 0.999f)
		d.y = d.y * 2.0f - 1.0f;
	return d;
}

// the seen skies of the emissions at night have 5.5 times the light of their small copies (measured, linear)
#define XRN_BURNING_SKY 2.17f
float3 xrn_sky(float3 d, float mip)
{
	d = xrn_sky_dir(d);
	float3 sky = lerp(env_s0.SampleLevel(smp_rtlinear, d, mip).rgb, env_s1.SampleLevel(smp_rtlinear, d, mip).rgb, env_color.w);
	return sky * lerp(1.0f, XRN_BURNING_SKY, xrn_overcast.w);
}

// hemi is the share of the sky a point sees, and light adds up linearly: half the sky gives half the light. Under open
// sky the levels hold about 0.3. A white surface there would be as bright as the sky itself; the sky textures are
// painted brighter than the light around them, so it gets half of that: shade has some 10 % of the light of a sunlit
// place on a clear day, and at dusk the ground stays readable under a sky that is still bright.
#define XRN_SKY_OPEN 0.3f
// Under a shut sky there is no such gap: a white surface is as bright as the clouds above it.
#define XRN_SKY_LIGHT lerp(0.5f, 0.9f, saturate(xrn_overcast.x) * max(xrn_overcast.z, xrn_overcast.w))
float3 xrn_env_light(float3 sky, float hemi)
{
	float3 light = SRGBToLinear(sky * env_color.rgb);
	// the eye takes much of the blue of skylight for white: shade looks cool, not blue (partial chromatic adaptation)
	light = lerp(dot(light, float3(0.2126f, 0.7152f, 0.0722f)).xxx, light, 0.55f);
	light += SRGBToLinear(xrn_flash_dome());
	return light * (XRN_SKY_LIGHT * min(hemi / XRN_SKY_OPEN, 1.6f)) + SRGBToLinear(L_ambient.rgb);
}

float3 xrn_multibounce(float ao, float3 albedo)
{
	float3 a = 2.0404f * albedo - 0.3324f;
	float3 b = -4.7951f * albedo + 0.6417f;
	float3 c = 2.7552f * albedo + 0.6903f;
	return max(ao.xxx, ((ao * a + b) * ao + c) * ao);
}

#ifdef XRN_LIGHT_H
// the sun's light on open flat ground, and how much of it the clouds spread over the sky
float3 xrn_sun_on_ground() { return xrn_light_color(L_sun_color.rgb) * xrn_moonlight() * saturate(-normalize(L_sun_dir_w).y); }

// Light that came in through doors, windows and gaps and went on from wall to wall. hemi knows the direct sky only: a
// room where 5 % of the sky is seen gets about as much again from its own walls, and on a sunny day some 1-2 % of the
// light of the ground outside (100,000 lx in the sun, 500-1000 lx in a room with windows). Nothing in the open, where
// the ground's share is counted by itself, and nothing in a closed cellar.
float3 xrn_room_light(float hemi)
{
	float open = saturate(hemi / XRN_SKY_OPEN);
	float3 sky = SRGBToLinear(xrn_sky(float3(0.0f, 1.0f, 0.0f), XRN_ENV_MIPS) * env_color.rgb);
	sky = lerp(dot(sky, float3(0.2126f, 0.7152f, 0.0722f)).xxx, sky, 0.55f) * XRN_SKY_LIGHT;
	return (sky * (0.3f * pow(open, 0.6f)) + xrn_sun_on_ground() * XRN_GROUND_ALBEDO * pow(open, 0.75f)) * (1.0f - open);
}

// bounce: light reflected by what is around (xrn_bounce.h), a = 1 where it is known. probes: 1 where it holds the light
// of walls and ground out of the picture too (xrn_probes.h), so there is nothing to guess
float3 xrn_ambient(xrn_surface_light s, float hemi, float ao, float4 bounce, float probes)
{
	float3 N = normalize(mul((float3x3)m_inv_V, s.N));
	float3 V = normalize(mul((float3x3)m_inv_V, s.V));
	bounce.rgb = xrn_eye_white(bounce.rgb);
	float nv = max(dot(N, V), 1e-3f);

	float3 dome = xrn_sky(normalize(N + float3(0.0f, 0.6f, 0.0f)), XRN_ENV_MIPS);
	float3 through_clouds = xrn_sun_on_ground() * ((1.0f - xrn_sun_direct()) * min(hemi / XRN_SKY_OPEN, 1.3f));
	float3 from_sky = xrn_env_light(dome, hemi) + through_clouds;
	float outdoors = smoothstep(0.05f, 0.25f, hemi);
	float3 sun = xrn_sun_on_ground() * (xrn_sun_direct() * outdoors);
	float3 from_ground = XRN_GROUND_ALBEDO * (xrn_env_light(xrn_sky(float3(0.0f, 1.0f, 0.0f), XRN_ENV_MIPS), hemi) + through_clouds + sun)
	                     + SRGBToLinear(L_ambient.rgb) * 0.6f;
	from_ground *= 1.0f - 0.5f * bounce.a * outdoors; // the ground in view is in the reflected light already
	from_ground = lerp(from_ground, SRGBToLinear(L_ambient.rgb) * 0.6f, probes);
	from_ground = xrn_eye_white(from_ground);
	float3 room = xrn_eye_white(xrn_room_light(hemi)) * (1.0f - probes);
	// walls get the sky's part, what leans over the ground loses it bit by bit: a step would draw a line round every barrel
	float3 irradiance = lerp(from_ground, from_sky, saturate(0.5f + 0.5f * N.y) * 0.75f + 0.25f * smoothstep(-0.4f, 0.05f, N.y)) + room;

	// leaves and grass are thin: the light of the far side comes through, greener and weaker (a leaf reflects about 10 %
	// of visible light and lets 5-10 % through), so a crown under a grey sky is no black cut-out
	[branch] if (s.transmit > 0.0f)
	{
		float3 far_side = lerp(from_ground, xrn_env_light(xrn_sky(normalize(float3(-N.x, abs(N.y) + 0.6f, -N.z)), XRN_ENV_MIPS), hemi) + through_clouds,
		                       saturate(0.5f - 0.5f * N.y) * 0.75f + 0.25f * smoothstep(0.4f, -0.05f, N.y));
		irradiance += far_side * float3(0.95f, 1.1f, 0.55f) * (1.3f * s.transmit);
	}

	float2 ab = xrn_env_brdf(nv, s.rough);
	float3 ess = s.f0 * ab.x + ab.y;
	float3 energy = 1.0f + s.f0 * (1.0f / max(ab.x + ab.y, 1e-3f) - 1.0f);
	float3 diff = s.diffuse * (1.0f - ess) * (irradiance * lerp(xrn_multibounce(ao, s.diffuse), ao.xxx, bounce.a) + bounce.rgb);

	float3 R = reflect(-V, N);
	R = normalize(lerp(R, N, s.alpha * 0.5f)); // the lobe of a rough surface leans to the normal
	float3 refl = xrn_env_light(xrn_sky(R, s.rough * XRN_ENV_MIPS), hemi) + through_clouds;
	refl = lerp(from_ground + bounce.rgb * probes, refl, smoothstep(-0.25f, 0.1f, R.y)) + room;
	float spec_occ = saturate(pow(nv + ao, exp2(-16.0f * s.alpha - 1.0f)) - 1.0f + ao);
	// crumbs, pores and blades hide each other from the low sky: rough ground and foliage keep their colour instead of
	// a grey veil at a flat view (specular occlusion by the relief that the normal does not show)
	spec_occ *= lerp(1.0f, s.cavity * s.cavity * 0.55f, smoothstep(0.35f, 0.75f, s.rough)) * (s.transmit > 0.0f ? 0.45f : 1.0f);
	// standing water gets its mirror from the pass for reflections (ssfx_ssr_gloss.ps): here it would be there twice
	float water = smoothstep(0.07f, 0.04f, s.rough);
	// so does the shore of a puddle and what else shines with rain, by the same measure as there, or it stands out as a
	// pale line. Not metal, leaves and the player's own gear: that pass gives them less or nothing
	float soaked = saturate(rain_params.y * 4.0f) * smoothstep(0.05f, 0.2f, hemi) * (s.transmit > 0.0f ? 0.0f : 1.0f);
	soaked *= step(1.2f, length(s.P)) * saturate(1.0f - (max(s.f0.r, max(s.f0.g, s.f0.b)) - 0.04f) * 10.0f);
	water = xrn_mirror_on.x * max(water, soaked * smoothstep(0.45f, 0.08f, s.rough));
	return diff + lerp(bounce.rgb, refl, spec_occ) * ess * energy * (1.0f - water);
}
#endif
#endif
