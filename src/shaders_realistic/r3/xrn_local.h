// X-Ray Native Realistic: point and spot lights built on the installed accum_base (normal, shadowed, projected).
// The variant file includes the installed shader with main renamed to xrn_mods_main; it lights every pixel our
// G-buffer did not write. Attenuation, shadows, projector maps and screen-space shadows are the installed set's,
// so light shapes match between our surfaces and theirs; the surface response is ours (xrn_light.h).
#if (defined(ATMOS_SHARED_H) || defined(SSFX_ENHANCED_SHADERS)) && !defined(MSAA_OPTIMIZATION)
#ifdef ATMOS_SHARED_H
float3 xrn_light_vec(float m, float3 pnt, float4 lpos) { return atmos_light_vec(m, pnt, lpos); }
float xrn_local_att(float3 d, float range_rsq, out float rsqr) { return plight_local_att_d(d, range_rsq, rsqr); }
float3 xrn_shadow_offset_n(float m, float3 pnt, float3 n) { return atmos_shadow_offset_n(m, pnt, n); }
#else
// Enhanced Shaders' conventions, so our surfaces fall off like the installed ones around them: vector to the
// light and the gamma-curved window (1 - r^2/R^2) of their light model; plain normal offset for shadows
float3 xrn_light_vec(float m, float3 pnt, float4 lpos) { return lpos.xyz - pnt; }
float xrn_local_att(float3 d, float range_rsq, out float rsqr)
{
	rsqr = max(dot(d, d), 0.1f);
	return SRGBToLinear(saturate(1.0f - rsqr * range_rsq));
}
float3 xrn_shadow_offset_n(float m, float3 pnt, float3 n) { return n; }
#endif
#include "xrn_light.h"

float4 main(p_volume I, float4 pos2d : SV_Position) : SV_Target
{
	float2 tc = I.tc.xy / I.tc.w;
	float4 material = s_xrn_material.SampleLevel(smp_nofilter, tc, 0);
	[branch] if (!xrn_owned(material))
		return xrn_mods_main(I, pos2d);

	gbuffer_data gbd = gbuffer_load_data(tc, pos2d.xy);
	xrn_surface_light s = xrn_surface_from_gbuffer(gbd, material);
	float rsqr;
	float3 ld = xrn_light_vec(gbd.mtl, gbd.P, Ldynamic_pos);
	float att = xrn_local_att(ld, Ldynamic_pos.w, rsqr);
	[branch] if (att <= 0.0f || dot(s.N, ld) <= 0.0f)
		return 0.0f;

	float3 offset = 0.0f;
#ifdef SSFX_SHADOWS
	float bias_int = (1.0f - saturate(dot(s.N, normalize(ld)))) * rsqr * Ldynamic_pos.w;
	offset = xrn_shadow_offset_n(gbd.mtl, gbd.P, s.N) * (0.025f + bias_int * ssfx_shadow_bias.x);
#endif
	float4 P4 = float4(gbd.P + offset, 1.0f);
	float4 PS = mul(m_shadow, P4);
	float sh = 1.0f;
#ifdef USE_SHADOW
	sh = shadow(PS);
#endif
	float4 lightmap = 1.0f;
#ifdef USE_LMAP
#ifdef USE_LMAPXFORM
	PS.x = dot(P4, m_lmap[0]);
	PS.y = dot(P4, m_lmap[1]);
#endif
	lightmap = s_lmap.SampleLevel(smp_rtlinear, PS.xy / PS.w, 0);
#endif
#ifdef SSFX_SSS
	if (sss_id > -1)
	{
		float2 half_offset = sss_id < 4 ? float2(0.0f, 0.0f) : float2(0.5f, 0.0f);
		sh *= s_ssfx_sss.SampleLevel(smp_rtlinear, tc * float2(0.5f, 1.0f) + half_offset, 0)[sss_id % 4];
	}
#endif
	[branch] if (sh <= 0.0f)
		return 0.0f;

	float3 spec;
	float3 lit = xrn_direct(s, normalize(ld), spec) * (att * sh);
	spec *= att * sh;
#ifdef SSFX_ENHANCED_SHADERS
	float3 lc = SRGBToLinear(Ldynamic_color.rgb) * SRGBToLinear(lightmap.rgb);
#else
	float3 lc = Ldynamic_color.rgb * lightmap.rgb;
#endif
	return xrn_light_out(lc, lit, spec);
}
#else
float4 main(p_volume I, float4 pos2d : SV_Position) : SV_Target { return xrn_mods_main(I, pos2d); }
#endif
