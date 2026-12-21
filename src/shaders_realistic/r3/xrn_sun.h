// X-Ray Native Realistic: sun light pass (near and far cascades). The variant file includes the installed shader
// with main renamed to xrn_mods_main (literal #include: the engine's include scan does not expand macros); it
// lights every pixel our G-buffer did not write. Shadows (cascades, filtering, screen-space shadows) and the sun
// bounce are the installed set's functions, so the shadow edges match between our surfaces and theirs.

#if (defined(ATMOS_SHARED_H) || defined(SSFX_ENHANCED_SHADERS)) && !defined(USE_SUNFILTER) && !defined(MSAA_OPTIMIZATION)
#include "xrn_light.h"

Texture2D s_xrn_clouds0; // the current weather's cloud textures (engine: $user$xrn_clouds0/1)
Texture2D s_xrn_clouds1;
uniform float4 xrn_clouds; // strength, cover (procedural) or -1 - weather weight (dome textures), wind m/s x/z

// Shadows of clouds, in world space. The sky dome draws clouds by direction (projected, they would race over the
// ground at km/s), so the shadow layer has its own scale and moves with the weather's wind. Weathers with dome
// clouds shape it with their textures; GAMMA's weathers paint clouds into the skybox, there a value-noise fBm
// with the cover the engine derives from the weather.
#define XRN_CLOUD_HEIGHT 1200.0f // m
#define XRN_CLOUD_TILE (1.0f / 2400.0f) // one texture repeat per 2.4 km

float xrn_hash(float2 p)
{
	return frac(sin(dot(p, float2(127.1f, 311.7f))) * 43758.5453f);
}

float xrn_value_noise(float2 p)
{
	float2 i = floor(p);
	float2 f = frac(p);
	f = f * f * (3.0f - 2.0f * f);
	return lerp(lerp(xrn_hash(i), xrn_hash(i + float2(1, 0)), f.x),
	            lerp(xrn_hash(i + float2(0, 1)), xrn_hash(i + float2(1, 1)), f.x), f.y);
}

float xrn_cloud_shadow(float3 P_view)
{
	[branch] if (xrn_clouds.x <= 0.0f || xrn_clouds.y == 0.0f)
		return 1.0f;
	float3 Pw = mul(m_inv_V, float4(P_view, 1.0f));
	float3 to_sun = -normalize(L_sun_dir_w);
	float2 Pc = Pw.xz + to_sun.xz * (max(XRN_CLOUD_HEIGHT - Pw.y, 0.0f) / max(to_sun.y, 0.15f));
	float2 wind = xrn_clouds.zw * timers.x;
	float2 uv = (Pc - wind) * XRN_CLOUD_TILE;
	float cover;
	[branch] if (xrn_clouds.y < 0.0f)
	{
		float a0 = s_xrn_clouds0.SampleLevel(smp_base, uv, 2.0f).a;
		float a1 = s_xrn_clouds1.SampleLevel(smp_base, uv, 2.0f).a;
		cover = smoothstep(0.25f, 0.85f, lerp(a0, a1, saturate(-1.0f - xrn_clouds.y)));
	}
	else
	{
		// 3 octaves, ~1.2 km features; the threshold opens holes so that the covered fraction follows the cover
		float2 q = uv * 2.0f;
		float n = 0.55f * xrn_value_noise(q) + 0.3f * xrn_value_noise(q * 2.03f + 7.1f) + 0.15f * xrn_value_noise(q * 4.1f + 3.7f);
		float c = saturate(xrn_clouds.y);
		cover = smoothstep(1.0f - c - 0.12f, 1.0f - c + 0.12f, n);
	}
	return 1.0f - saturate(xrn_clouds.x) * cover;
}

// Sun light through leaves and grass (the installed sun shaders light foliage as opaque): a view-dependent
// back-light lobe plus wrapped back-face diffuse, after C. Barre-Brisebois, M. Bouchard, "Approximating
// Translucency for a Fast, Cheap and Convincing Subsurface Scattering Look", GDC 2011. Shadowed like the front.
#define XRN_FLORA_TRANSMIT 0.35f
float4 xrn_flora_transmission(v2p_volume I, float2 tc)
{
#ifndef MAT_FLORA_SENTINEL
	return 0.0f; // Enhanced Shaders already add subsurface light to foliage
#else
	gbuffer_data gbd = gbuffer_load_data(tc, I.hpos.xy);
	// Atmos tags foliage in the G-buffer with its own material code
	[branch] if (abs(gbd.mtl - MAT_FLORA_SENTINEL) > MAT_FLORA_SENTINEL_E)
		return 0.0f;
	float3 L = -normalize(Ldynamic_dir.xyz);
	float3 N = normalize(gbd.N);
	float3 V = -normalize(gbd.P);
	float3 Lt = L + N * 0.3f; // distortion: light bent through the thin leaf
	float back = pow(saturate(dot(V, -normalize(Lt))), 4.0f) + 0.25f * saturate(-dot(N, L));
	[branch] if (back <= 0.0f)
		return 0.0f;
	float4 P4 = float4(gbd.P, 1.0f);
	float sh = sunmask(P4) * shadow(mul(m_shadow, P4));
#ifdef SSFX_ENHANCED_SHADERS
	float3 lc = SRGBToLinear(Ldynamic_color.rgb);
	float3 alb = SRGBToLinear(gbd.C);
#else
	float3 lc = Ldynamic_color.rgb;
	float3 alb = gbd.C;
#endif
	return xrn_light_out(lc, alb * (XRN_FLORA_TRANSMIT * back * sh), 0.0f);
#endif
}

float4 xrn_sun_light(v2p_volume I)
{
	float2 tc = I.tc.xy / I.tc.w;
	float4 material = s_xrn_material.SampleLevel(smp_nofilter, tc, 0);
	[branch] if (!xrn_owned(material))
		return xrn_mods_main(I) + xrn_flora_transmission(I, tc);

	gbuffer_data gbd = gbuffer_load_data(tc, I.hpos.xy);
	xrn_surface_light s = xrn_surface_from_gbuffer(gbd, material);
	float3 L = -normalize(Ldynamic_dir.xyz);
#ifdef SSFX_ENHANCED_SHADERS
	float3 lc = SRGBToLinear(Ldynamic_color.rgb);
#else
	float3 lc = Ldynamic_color.rgb;
#endif
	float4 bnc = 0.0f;
#if defined(XRN_SUN_NEAR) && defined(ATMOS_SUN_BOUNCE_H)
	bnc.rgb = atmos_sun_bounce(gbd.mtl, gbd.P, gbd.N, float4(gbd.C, gbd.gloss), I.hpos.xy, lc);
#endif
	[branch] if (dot(s.N, L) <= 0.0f)
		return bnc;

#ifdef SSFX_SHADOWS
	float bias = ssfx_shadow_bias.y;
#else
	float bias = 0.01f;
#endif
#ifdef ATMOS_SHARED_H
	float4 P4 = float4(gbd.P + atmos_shadow_offset_n(gbd.mtl, gbd.P, gbd.N) * bias, 1.0f);
#else
	float4 P4 = float4(gbd.P + gbd.N * bias, 1.0f); // normal offset, as the installed sun shader biases
#endif
	float sh = sunmask(P4) * shadow(mul(m_shadow, P4));
#ifdef SSFX_SSS
	float sss_b = s_ssfx_sss.SampleLevel(smp_nofilter, tc, 0).b;
	sh *= saturate((sss_b > 0.994f ? 1.0f : sss_b) + ssfx_issvp.x);
#endif
	[branch] if (sh <= 0.0f)
		return bnc;

	float3 spec;
	float3 lit = xrn_direct(s, L, spec);
	return xrn_light_out(lc, lit * sh, spec * sh) + bnc;
}

// the installed sun shaders test depth/stencil before shading (no discard, no depth write); keep that
[earlydepthstencil]
float4 main(v2p_volume I) : SV_Target
{
	float4 light = xrn_sun_light(I);
	float2 tc = I.tc.xy / I.tc.w;
	return light * xrn_cloud_shadow(gbuffer_load_data(tc, I.hpos.xy).P);
}
#else
// no Atmospherics (other accumulator convention) or a variant we do not light: the installed shader as it is
[earlydepthstencil]
float4 main(v2p_volume I) : SV_Target { return xrn_mods_main(I); }
#endif
