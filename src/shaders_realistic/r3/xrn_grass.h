// X-Ray Native Realistic: grass. The installed vertex shader stays (wind, benders, interaction); its outputs:
//   M1.z M2.z M3.z  terrain normal, eye space     M1.x  fade-in by distance
//   sss_extra.z     random per blade              sss_extra.w  height above the root, m
// Alpha test with coverage kept in the mips: B. Golus, "Anti-aliased alpha test", 2017.
#define XRN_AREF
#ifndef XRN_GRASS_FADE
#define XRN_GRASS_FADE I.M1.x
#endif
#include "xrn_gbuffer.h"

uniform float4 ssfx_floravariation; // tint amount in x (the engine's option, as in the installed grass)

float xrn_ign(float2 p) { return frac(52.9829189f * frac(dot(p, float2(0.06711056f, 0.00583715f)))); }

xrn_gbuffer main(p_bumped I, float4 pos2d : SV_Position)
{
#ifndef XRN_COVERAGE
	clip(XRN_GRASS_FADE - 0.02f - 0.96f * xrn_ign(floor(pos2d.xy)));
#endif

	float2 tc = I.tcdh.xy;
	float2 dx = ddx(tc), dy = ddy(tc);
	float4 base = s_base.Sample(smp_base, tc);
	// most of a blade's rectangle is air: it goes before the other textures are read
	uint w, h;
	s_base.GetDimensions(w, h);
	float2 px = float2(w, h) * float2(length(dx), length(dy));
	float mip = max(0.0f, log2(max(max(px.x, px.y), 1.0f)));
#ifdef XRN_COVERAGE
	float width = fwidth(base.w); // before any pixel is left out: next to those it is undefined
	clip(XRN_GRASS_FADE - 0.02f - 0.96f * xrn_ign(floor(pos2d.xy)));
	uint covers = xrn_covered(base.w * (1.0f + mip * 0.2f) - def_aref, width * (1.0f + mip * 0.2f), xrn_dots(pos2d.xy + 7.0f));
#else
	clip(base.w * (1.0f + mip * 0.2f) - def_aref);
#endif
	float4 bump = s_bump.SampleGrad(smp_base, tc, dx, dy);
	float3 n = bump.wzy - 0.5f;
	float dry_gloss = 0.28f, ao = 1.0f;
	[branch] if (xrn_pbr_pack())
	{
		float4 pack = s_bumpX.SampleGrad(smp_base, tc, dx, dy); // ao, roughness, metal, thickness
		n = float3(bump.xy - 0.5f, 0.5f);
		ao = pack.r;
		dry_gloss = 1.0f - pack.g;
	}
#if XRN_GBUFFER_VELOCITY
	float H = I.sss_extra.w, blade_id = I.sss_extra.z;
#else
	float H = 0.25f, blade_id = 0.0f; // stock grass vertices do not tell the height
#endif
	float3 up = normalize(float3(I.M1.z, I.M2.z, I.M3.z));
	// the blade's own relief over the ground normal: a field reads as one soft surface with life in it
	float3 N = normalize(up + mul((float3x3)m_WV, float3(n.x, 0.0f, n.y)) * 0.9f);

	float3 albedo = base.rgb;
	float t = blade_id * 6.2832f;
	albedo *= 1.0f + ssfx_floravariation.x * 0.8f * float3(sin(t), 0.6f * sin(t + 1.1f), 0.5f * sin(t + 2.4f));

	// light reaches the roots through the blades above them
	float open = saturate(H / 0.35f);
	float cavity = lerp(0.4f, 1.0f, open) * ao;
	float hemi = I.position.w;

	float gloss = dry_gloss;

	float ms = xmaterial;
#ifdef USE_R2_STATIC_SUN
	ms = I.tcdh.w;
#endif
	xrn_gbuffer O = xrn_pack(N, hemi * cavity, I.position.xyz, ms, saturate(albedo), gloss, cavity, 0.0f);
#if XRN_MATERIAL_RT
	O.material = float4(0.0f, 0.3f, 6.0f / 7.0f, cavity);
#endif
#if XRN_GBUFFER_VELOCITY
	// z -0.5: the installed screen-space passes' flora code; w: moving blades keep little history, roots all of it
	O.velocity = xrn_velocity(I.vel_curr, I.vel_prev, -0.5f);
	O.velocity.w = H < 0.05f ? 0.0f : -1.0f;
#endif
#ifdef XRN_COVERAGE
	O.covers = covers;
#endif
	return O;
}
