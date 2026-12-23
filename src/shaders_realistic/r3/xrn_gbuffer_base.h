// X-Ray Native Realistic: G-buffer pixel shader of static geometry, models and tree branches.
// One source for every variant; the variant files set:
//   XRN_FLAT        no normal map (p_flat input)        XRN_AREF          alpha test
//   USE_LM_HEMI     hemi from the lightmap              USE_PARALLAX      offset parallax
//   USE_STEEPPARALLAX  parallax occlusion mapping       USE_TDETAIL       detail albedo
//   USE_TDETAIL_BUMP   detail normal map            XRN_FOLIAGE       tree and bush leaves
//   XRN_HUD            weapon, hands and other first-person models
// (the USE_* names are the engine's and the installed vertex shaders', they select the input fields).
#include "xrn_gbuffer.h"

uniform float4 xrn_tree_shown; // x: 1 whole .. 0 gone (engine: FTreeVisual::Render)
#ifdef XRN_HUD
#include "xrn_rain.h"
uniform float4 ssfx_hud_drops_1; // y: how wet the player's gear is now (the engine's scripts: rain and cover)
#endif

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

uniform float4 xrn_quality; // x: how far relief is traced (r__realistic_quality: 0 none, 0.5, 1)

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
	float fade = xrn_quality.x > 0.0f ? saturate(1.0f - (dist - 6.0f * xrn_quality.x) / (14.0f * xrn_quality.x)) : 0.0f;
	float depth = abs(parallax.x);
	float2 shift = V.xy / max(V.z, 0.3f) * depth;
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
		// halve the last layer three times, then the secant: without it slopes seen at a low angle show the layers as steps
		float2 above = cur + dtc;
		[unroll] for (int k = 0; k < 3; ++k)
		{
			float2 mid = (cur + above) * 0.5f;
			float mid_d = (d + prev_d) * 0.5f;
			float mid_surf = 1.0f - xrn_height(mid, dx, dy);
			bool under = mid_d >= mid_surf;
			cur = under ? mid : cur;
			d = under ? mid_d : d;
			surf = under ? mid_surf : surf;
			above = under ? above : mid;
			prev_d = under ? prev_d : mid_d;
			prev_surf = under ? prev_surf : mid_surf;
		}
		float a = surf - d;
		float b = prev_surf - prev_d;
		float t = saturate(a / min(a - b, -1e-4f));
		pom_tc = lerp(cur, above, t);
	}
	float h = xrn_height(tc, dx, dy) * parallax.x + parallax.y;
	float2 offset_tc = tc + h * V.xy;
	return lerp(offset_tc, pom_tc, fade);
#else
	// it only shifts the coordinates a little: that needs no anisotropic filter, the most costly read there is
	float mip = s_bump.CalculateLevelOfDetail(smp_base, tc);
	float h = (xrn_pbr_pack() ? s_bump.SampleLevel(smp_base, tc, mip).b : s_bumpX.SampleLevel(smp_base, tc, mip).a) * parallax.x + parallax.y;
	return tc + h * V.xy;
#endif
}
#endif

// Most of a card of leaves is air. It goes before the other textures are read; what is read after that brings its own
// derivatives (next to a pixel that is gone they are undefined)
#if defined(XRN_FOLIAGE) && defined(XRN_AREF) && !defined(XRN_COVERAGE)
#define XRN_AIR_FIRST
#endif

xrn_gbuffer main(XRN_IN I)
{
	float2 tc = I.tcdh.xy;
#if defined(USE_TDETAIL)
	float2 tcd = I.tcdbump;
#ifdef XRN_AIR_FIRST
	const float4 tcd_d = float4(ddx(tcd), ddy(tcd));
#endif
#endif
#if !defined(XRN_FLAT) && (defined(USE_PARALLAX) || defined(USE_STEEPPARALLAX))
	// the shifted coordinates jump at the edges of the relief: with their own derivatives the sampler took a far too
	// small mip there (blurred seams), so the surface's derivatives select the mip
	const float2 tc_dx = ddx(tc);
	const float2 tc_dy = ddy(tc);
	tc = xrn_parallax(I, tc);
#define XRN_SAMPLE(t) t.SampleGrad(smp_base, tc, tc_dx, tc_dy)
#if defined(USE_TDETAIL)
	tcd = tc * dt_params.xy; // the detail follows the parallax shift
#endif
#endif

#ifndef XRN_SAMPLE
#ifdef XRN_AIR_FIRST
	const float2 tc_dx = ddx(tc);
	const float2 tc_dy = ddy(tc);
#define XRN_SAMPLE(t) t.SampleGrad(smp_base, tc, tc_dx, tc_dy)
#else
#define XRN_SAMPLE(t) t.Sample(smp_base, tc)
#endif
#endif
	float4 base = XRN_SAMPLE(s_base);
#ifdef XRN_AIR_FIRST
	clip(xrn_tree_shown.x - 1.0f + xrn_dots((I.position.xy / I.position.z + pos_decompression_params.xy) / pos_decompression_params.zw)); // far away its picture takes over (lod.ps)
	clip(base.w - def_aref);
#endif
#ifdef XRN_COVERAGE
	float alpha_width = fwidth(base.w);
#endif
	float dist = length(I.position.xyz);

#ifdef XRN_FLAT
	float3 N_eye = normalize(I.N);
	float gloss = def_gloss;
	float height = 0.5f;
	float ao = 1.0f;
	float metal = -1.0f;
#else
	float4 Nu = XRN_SAMPLE(s_bump);
	float4 NuX = XRN_SAMPLE(s_bumpX);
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
#ifdef XRN_AIR_FIRST
#define XRN_SAMPLE_D(t) t.SampleGrad(smp_base, tcd, tcd_d.xy, tcd_d.zw)
#else
#define XRN_SAMPLE_D(t) t.Sample(smp_base, tcd)
#endif
	float4 detail = XRN_SAMPLE_D(s_detail);
	base.rgb *= detail.rgb * 2.0f;
#if defined(USE_TDETAIL_BUMP) && !defined(XRN_FLAT)
	float4 ND = XRN_SAMPLE_D(s_detailBump);
	float4 NDX = XRN_SAMPLE_D(s_detailBumpX);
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
	gloss = saturate(gloss);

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
#ifdef XRN_HUD
	// weapon textures mix steel, polymer and wood in one map: the bare, shiny and colourless parts are the metal
	if (metal < 0.0f)
	{
		float hi = max(base.r, max(base.g, base.b)), lo = min(base.r, min(base.g, base.b));
		metal = xrn_material.x * smoothstep(0.2f, 0.5f, gloss) * (1.0f - smoothstep(0.15f, 0.4f, (hi - lo) / max(hi, 0.05f)));
	}
#if !defined(XRN_FLAT) && XRN_GBUFFER_VELOCITY // the screen-space shaders' vertices carry the drops' coordinates
	float gear_wet = saturate(ssfx_hud_drops_1.y);
	[branch] if (gear_wet > 0.01f)
	{
		float3 bead = xrn_beads(I.RDrops.xyz, gear_wet);
		bead *= saturate(I.RDrops.w * 1.5f); // faces turned up
		gloss = lerp(gloss, max(gloss, 0.6f), gear_wet * 0.6f);
		gloss = lerp(gloss, 0.95f, saturate(bead.z));
		N_eye = normalize(N_eye + mul(float3x3(I.M1, I.M2, I.M3), float3(bead.xy, 0.0f)) * saturate(bead.z));
	}
#endif
#endif
	// after the water film: it raises the gloss to 0.92, and unfiltered that sparkled on every wet normal map
#ifndef XRN_AIR_FIRST // leaves are never that smooth, see below
	gloss = xrn_spec_aa(N_eye, gloss);
#endif
#if defined(XRN_AREF) && !defined(XRN_AIR_FIRST)
#if defined(XRN_FOLIAGE) || defined(XRN_TREE_FADE)
	clip(xrn_tree_shown.x - 1.0f + xrn_dots((I.position.xy / I.position.z + pos_decompression_params.xy) / pos_decompression_params.zw)); // far away its picture takes over (lod.ps)
#endif
#ifdef XRN_COVERAGE
	uint covers = xrn_covered(base.w - def_aref, alpha_width, xrn_dots((I.position.xy / I.position.z + pos_decompression_params.xy) / pos_decompression_params.zw + 7.0f));
#else
	clip(base.w - def_aref); // after the derivatives above: they are undefined next to a killed pixel
#endif
#endif
	hemi *= cavity;

#ifdef XRN_FOLIAGE
	// leaves are waxy at most, and a far crown is many leaves in one pixel, each turned its own way: no sparkling dots
	gloss = min(gloss, lerp(0.4f, 0.2f, saturate(length(P) / 25.0f)));
#endif
	xrn_gbuffer O = xrn_pack(N_eye, hemi, P, ms, base.rgb, gloss, cavity, metal);
#if XRN_MATERIAL_RT && defined(XRN_FOLIAGE)
	O.material = float4(0.0f, 0.3f, 6.0f / 7.0f, cavity);
#endif
#if XRN_GBUFFER_VELOCITY
	// z: the installed screen-space passes' material code (1 first person, -0.5 flora, -0.7 skinned)
#if defined(XRN_HUD)
	O.velocity = xrn_velocity(I.vel_curr, I.vel_prev, 1.0f);
#elif defined(XRN_FOLIAGE)
	O.velocity = xrn_velocity(I.vel_curr, I.vel_prev, -0.5f);
	O.velocity.w = -1.0f; // moving leaves keep little history
#else
	O.velocity = xrn_velocity(I.vel_curr, I.vel_prev, xrn_skinned_tag(I.vel_curr));
#endif
#endif
#ifdef XRN_COVERAGE
	O.covers = covers;
#endif
	return O;
}
#endif
