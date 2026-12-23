// X-Ray Native Realistic: the night sky over the Zone. No city lights: thousands of stars, the Milky Way, and a sky that
// is never quite black (airglow and scattered starlight). Drawn over the weather's sky box, whose clouds hide it.
#ifndef XRN_NIGHT_SKY_H
#define XRN_NIGHT_SKY_H
#include "xrn_overcast.h"
#include "xrn_flash.h"

uniform float4 xrn_moon_at; // world direction of the moon, w: 1 while it is drawn
uniform float4 xrn_night; // cos, sin of the sky box's rotation, blend weight of its two textures, 0 day .. 1 night
TextureCube s_sky0;
TextureCube s_sky1;

// the painted sky in this world direction
float3 xrn_sky_box(float3 dir, float mip)
{
	float3 d = float3(dir.x * xrn_night.x - dir.z * xrn_night.y, dir.y, dir.x * xrn_night.y + dir.z * xrn_night.x);
	// the engine's box: its sides hold the texture's lower half too
	float3 box = d / max(max(abs(d.x), abs(d.z)), 1e-4f);
	float3 tc = box.y < 1.0f ? float3(box.x, box.y * 2.0f - 1.0f, box.z) : d;
	return lerp(s_sky0.SampleLevel(smp_rtlinear, tc, mip).rgb, s_sky1.SampleLevel(smp_rtlinear, tc, mip).rgb, xrn_night.z);
}

float xrn_sky_clouds(float3 dir, float mip) { return dot(xrn_sky_box(dir, mip), float3(0.3f, 0.59f, 0.11f)); }

// how much of the light from outside the clouds gets through in this world direction: at night the box shows clouds
// brighter than the gaps between them. A blurred level leaves out the dots painted into some of the textures.
float xrn_sky_gap(float3 dir)
{
	float cloud = smoothstep(0.06f, 0.2f, xrn_sky_clouds(dir, 4));
	return (1.0f - cloud) * (1.0f - smoothstep(0.2f, 0.8f, xrn_overcast.x)) * xrn_night.w;
}

// air masses on the way to a direction (Kasten and Young, 1989, in the sine of the altitude)
float xrn_air_mass(float up)
{
	return 1.0f / (max(up, 0.0f) + 0.025f * exp(-11.0f * max(up, 0.0f)));
}
#endif
