// X-Ray Native Realistic: lamps, fires and torches. The variant file sets USE_SHADOW, USE_LMAP (the lamp's projected
// picture) and USE_LMAPXFORM. Falloff: inverse square with a smooth end at the light's range (B. Karis, 2013).
#include "common.h"
#if __has_include("check_screenspace.h") // not there without Screen Space Shaders
#include "check_screenspace.h"
#endif
#include "lmodel.h"
#include "xrn_shadow.h"
#include "xrn_light.h"

#ifdef USE_LMAPXFORM
float4 m_lmap[2];
#endif
#ifndef USE_MSAA
int sss_id;
Texture2D s_ssfx_sss; // screen-space contact shadows: four lamps left, four right
#endif

float xrn_falloff(float r2_rel) // squared distance over squared range
{
	float window = saturate(1.0f - r2_rel * r2_rel);
	return XRN_LAMP_POWER * window * window / (1.0f + 10.0f * r2_rel);
}

// what the lamp's light does after its first wall: some 30 % come back from the walls, floor and ceiling and reach every
// side of what is in the room, shadows too. About a tenth of the direct light in a room as wide as the lamp reaches.
// The light probes (xrn_probes.h) do it properly for the lamps of the level, not for torches: a part of it stays.
#define XRN_LAMP_ROOM lerp(0.12f, 0.05f, saturate(xrn_probe_on.x))
uniform float4 xrn_probe_on;

float4 main(p_volume I, float4 pos2d : SV_Position) : SV_Target
{
	float2 tc = I.tc.xy / I.tc.w;
	xrn_surface_light s = xrn_surface(tc, pos2d.xy);
	float3 ld = Ldynamic_pos.xyz - s.P;
	float r2 = max(dot(ld, ld), 1e-4f);
	float att = xrn_falloff(r2 * Ldynamic_pos.w);
	float3 L = ld / sqrt(r2);
	[branch] if (att <= 0.0f)
		return 0.0f;
	float sh = xrn_lit(s, L) ? att : 0.0f;
	[branch] if (sh > 0.0f)
	{
#ifdef USE_SHADOW
	sh *= xrn_shadow_lamp(s.P, s.N, saturate(dot(s.N, L)), pos2d.xy);
#endif
#ifndef USE_MSAA
	if (sss_id > -1)
		sh *= s_ssfx_sss.SampleLevel(smp_rtlinear, tc * float2(0.5f, 1.0f) + float2(sss_id < 4 ? 0.0f : 0.5f, 0.0f), 0)[sss_id % 4];
#endif
	}
	float3 color = xrn_lamp_color(Ldynamic_color.rgb);
#ifdef USE_LMAP
	float4 P4 = float4(s.P, 1.0f);
	float4 PS = mul(m_shadow, P4);
#ifdef USE_LMAPXFORM
	PS.x = dot(P4, m_lmap[0]);
	PS.y = dot(P4, m_lmap[1]);
#endif
	color *= xrn_light_color(s_lmap.SampleLevel(smp_rtlinear, PS.xy / PS.w, 0).rgb);
#endif
	// only in the room of the lamp: nothing comes back outdoors, and nothing goes through walls
	float back = XRN_LAMP_ROOM * att * (1.0f - smoothstep(0.08f, 0.25f, s.hemi));
#ifdef USE_SHADOW
	[branch] if (back > 0.0f)
	{
		// what faces the lamp gets some of it by way of other walls, wherever the shadow of a counter or a beam falls
		float facing = dot(s.N, L);
		back *= lerp(0.3f * saturate(facing * 4.0f), 1.0f, xrn_lamp_reach(s.P, facing, pos2d.xy));
	}
#else
	back *= smoothstep(-0.2f, 0.2f, dot(s.N, L));
#endif
	float3 room = s.diffuse * (back * s.cavity);
	[branch] if (sh <= 0.0f)
		return xrn_light_out(color, room, 0.0f);
	float3 spec;
	float3 lit = xrn_direct(s, L, spec);
	return xrn_light_out(color, lit * sh + room, spec * sh);
}
