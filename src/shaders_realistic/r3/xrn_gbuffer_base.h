// X-Ray Native Realistic: G-buffer pixel shader of static geometry, models and tree branches.
// One source for every variant; the variant files set:
//   XRN_FLAT        no normal map (p_flat input)        XRN_AREF          alpha test
//   USE_LM_HEMI     hemi from the lightmap              USE_PARALLAX      offset parallax
//   USE_STEEPPARALLAX  parallax occlusion mapping       USE_TDETAIL       detail albedo
//   USE_TDETAIL_BUMP   detail normal map
// (the USE_* names are the engine's and the installed vertex shaders', they select the input fields).
#include "xrn_gbuffer.h"

#ifdef XRN_FLAT
#define XRN_IN p_flat
#else
#define XRN_IN p_bumped
#endif

#ifdef ATOC
// alpha-to-coverage pre-pass: the alpha only, eased like the engine expects
float4 main(XRN_IN I) : SV_Target
{
	float4 base = s_base.Sample(smp_base, I.tcdh.xy);
	base.w = (base.w - def_aref * 0.5f) / (1.0f - def_aref * 0.5f);
	return base;
}
#else

#ifndef XRN_FLAT
float xrn_height(float2 tc, float2 dx, float2 dy)
{
	return xrn_pbr_pack() ? s_bump.SampleGrad(smp_base, tc, dx, dy).b : s_bumpX.SampleGrad(smp_base, tc, dx, dy).a;
}

// view direction in tangent space (the eye-space frame M1..M3 is close to orthonormal: its transpose inverts it)
float3 xrn_view_ts(XRN_IN I)
{
	return normalize(mul(-I.position.xyz, float3x3(I.M1, I.M2, I.M3)));
}

float2 xrn_parallax(XRN_IN I, float2 tc)
{
	float3 V = xrn_view_ts(I);
	float2 dx = ddx(tc);
	float2 dy = ddy(tc);
#if defined(USE_STEEPPARALLAX)
	// occlusion mapping near the camera, the plain offset further away (same look, far cheaper)
	float dist = length(I.position.xyz);
	float fade = saturate(1.0f - (dist - 6.0f) / 14.0f);
	float depth = abs(parallax.x) * 2.0f;
	float2 shift = V.xy / max(V.z, 0.2f) * depth;
	float2 pom_tc = tc;
	[branch] if (fade > 0.0f)
	{
		int steps = (int)lerp(24.0f, 8.0f, saturate(V.z));
		float layer = 1.0f / steps;
		float2 dtc = shift * layer;
		float d = 0.0f;
		float surf = 1.0f - xrn_height(tc, dx, dy);
		float prev_d = 0.0f;
		float prev_surf = surf;
		float2 cur = tc;
		[loop] for (int i = 0; i < steps && d < surf; ++i)
		{
			prev_d = d;
			prev_surf = surf;
			cur -= dtc;
			d += layer;
			surf = 1.0f - xrn_height(cur, dx, dy);
		}
		// secant between the last two layers
		float a = surf - d;
		float b = prev_surf - prev_d;
		float t = saturate(a / min(a - b, -1e-4f));
		pom_tc = lerp(cur, cur + dtc, t);
	}
	float h = xrn_height(tc, dx, dy) * parallax.x + parallax.y;
	float2 offset_tc = tc + h * V.xy;
	return lerp(offset_tc, pom_tc, fade);
#else
	float h = xrn_height(tc, dx, dy) * parallax.x + parallax.y;
	return tc + h * V.xy;
#endif
}
#endif

xrn_gbuffer main(XRN_IN I)
{
	float2 tc = I.tcdh.xy;
#if defined(USE_TDETAIL)
	float2 tcd = I.tcdbump;
#endif
#if !defined(XRN_FLAT) && (defined(USE_PARALLAX) || defined(USE_STEEPPARALLAX))
	tc = xrn_parallax(I, tc);
#if defined(USE_TDETAIL)
	tcd = tc * dt_params.xy; // the detail follows the parallax shift
#endif
#endif

	float4 base = s_base.Sample(smp_base, tc);
	float dist = length(I.position.xyz);

#ifdef XRN_FLAT
	float3 N_eye = normalize(I.N);
	float gloss = def_gloss;
	float height = 0.5f;
	float ao = 1.0f;
	float metal = -1.0f;
#else
	float4 Nu = s_bump.Sample(smp_base, tc);
	float4 NuX = s_bumpX.Sample(smp_base, tc);
	float3 n;
	float gloss, height;
	float ao = 1.0f;
	float metal = -1.0f;
	[flatten] if (xrn_pbr_pack())
	{
		float2 nxy = Nu.xy * 2.0f - 1.0f;
		n = float3(nxy, sqrt(saturate(1.0f - dot(nxy, nxy))));
		ao = NuX.r;
		gloss = 1.0f - NuX.g;
		metal = NuX.b;
		height = Nu.b;
	}
	else
	{
		// normal (w, z, y) plus the error-correction map
		n = (Nu.wzy - 0.5f) + (NuX.xyz - 0.5f);
		gloss = Nu.x;
		height = NuX.a;
	}
#endif

#if defined(USE_TDETAIL)
	float4 detail = s_detail.Sample(smp_base, tcd);
	base.rgb *= detail.rgb * 2.0f;
#if defined(USE_TDETAIL_BUMP) && !defined(XRN_FLAT)
	float4 ND = s_detailBump.Sample(smp_base, tcd);
	float4 NDX = s_detailBumpX.Sample(smp_base, tcd);
	float3 dn = normalize((ND.wzy - 0.5f) + (NDX.xyz - 0.5f));
	// detail normals near the camera only: far away they only add shimmer
	float dfade = saturate(1.0f - (dist - 4.0f) / 20.0f);
	float3 nb = normalize(n);
	n = normalize(lerp(nb, xrn_rnm(nb, dn), dfade));
	gloss *= lerp(1.0f, ND.x * 2.0f, dfade);
#elif !defined(XRN_FLAT)
	gloss *= detail.w * 2.0f;
#endif
#endif

#ifndef XRN_FLAT
	float3 N_eye = normalize(mul(float3x3(I.M1, I.M2, I.M3), n));
#endif
	gloss = xrn_spec_aa(N_eye, saturate(gloss));

#ifdef XRN_AREF
	clip(base.w - def_aref);
#endif

	float ms = xmaterial;
#ifdef USE_LM_HEMI
	float4 lm = s_hemi.Sample(smp_rtlinear, I.lmh);
	float hemi = get_hemi(lm);
#ifdef USE_R2_STATIC_SUN
	ms = get_sun(lm);
#endif
#else
	float hemi = I.position.w;
#ifdef USE_R2_STATIC_SUN
	ms = I.tcdh.w;
#endif
#endif

#ifdef XRN_FLAT
	float cavity = 1.0f;
	float3 P = I.position.xyz;
#else
	float cavity = xrn_cavity(height) * ao;
	float3 P = I.position.xyz + N_eye * (height - 0.5f) * def_virtualh;
#endif
#ifdef XRN_FLAT
	float3 N_geo = N_eye;
#else
	float3 N_geo = normalize(float3(I.M1.z, I.M2.z, I.M3.z));
#endif
	xrn_wet(base.rgb, gloss, N_eye, N_geo, hemi, metal >= 0.0f ? metal : xrn_material.x, xrn_material.y);
	hemi *= cavity;

	xrn_gbuffer O = xrn_pack(N_eye, hemi, P, ms, base.rgb, gloss, cavity, metal);
#if XRN_GBUFFER_VELOCITY
	O.velocity = xrn_velocity(I.vel_curr, I.vel_prev, xrn_skinned_tag(I.vel_curr));
#endif
	return O;
}
#endif
