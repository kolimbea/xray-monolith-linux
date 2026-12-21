// X-Ray Native Realistic: direct lighting of the surfaces our G-buffer wrote (rt_Material class > 0).
// Everything else (terrain, foliage, HUD, mod shaders) keeps the installed lighting function, so the two meet in
// the same accumulator convention: Atmospherics' or Enhanced Shaders' (both linear radiance with the albedo applied;
// see xrn_light_out). With neither, the light shaders of our set pass every pixel through.
//
// Techniques (published, re-implemented here):
//  - GGX / Trowbridge-Reitz distribution: Walter et al., "Microfacet models for refraction through rough
//    surfaces", EGSR 2007
//  - height-correlated Smith visibility: Heitz, "Understanding the masking-shadowing function in microfacet-based
//    BRDFs", JCGT 2014
//  - Schlick Fresnel: Schlick, "An inexpensive BRDF model for physically-based rendering", 1994
//  - analytic split-sum fit: Karis, "Physically based shading on mobile", 2014
//  - multiple-scattering energy compensation: Fdez-Aguera, "A multiple-scattering microfacet model for real-time
//    image-based lighting", JCGT 2019; Kulla & Conty, "Revisiting physically based shading at Imageworks", 2017
//  - Burley diffuse retro-reflection: Burley, "Physically-based shading at Disney", 2012
#ifndef XRN_LIGHT_H
#define XRN_LIGHT_H

Texture2D s_xrn_material;

#define XRN_PI 3.14159265f

struct xrn_surface_light
{
	float3 P, N, V;
	float3 diffuse; // linear albedo of the diffuse lobe
	float3 f0;      // specular reflectance at normal incidence
	float alpha;    // GGX roughness (perceptual squared)
	float rough;
	float cavity;
};

bool xrn_owned(float4 material) { return material.z > 0.5f / 7.0f; }

xrn_surface_light xrn_surface_from_gbuffer(gbuffer_data gbd, float4 material)
{
	xrn_surface_light s;
	s.P = gbd.P;
	s.N = normalize(gbd.N);
	s.V = -normalize(gbd.P);
	float3 albedo = SRGBToLinear(saturate(gbd.C));
	float metal = saturate(material.x);
	s.diffuse = albedo * (1.0f - metal);
	s.f0 = lerp(0.04f.xxx, albedo, metal);
	s.rough = clamp(1.0f - gbd.gloss, 0.045f, 1.0f);
	s.alpha = s.rough * s.rough;
	s.cavity = material.w;
	return s;
}

float xrn_d_ggx(float nh, float a)
{
	float a2 = a * a;
	float d = (nh * a2 - nh) * nh + 1.0f;
	return a2 / (XRN_PI * d * d + 1e-7f);
}

float xrn_v_smith(float nv, float nl, float a)
{
	float a2 = a * a;
	float gv = nl * sqrt(nv * nv * (1.0f - a2) + a2);
	float gl = nv * sqrt(nl * nl * (1.0f - a2) + a2);
	return 0.5f / (gv + gl + 1e-7f);
}

float3 xrn_f_schlick(float3 f0, float vh)
{
	float f = pow(1.0f - vh, 5.0f);
	return f0 + (1.0f - f0) * f;
}

// directional albedo of single-scattering GGX (scale, bias of f0)
float2 xrn_env_brdf(float nv, float rough)
{
	const float4 c0 = float4(-1.0f, -0.0275f, -0.572f, 0.022f);
	const float4 c1 = float4(1.0f, 0.0425f, 1.04f, -0.04f);
	float4 r = rough * c0 + c1;
	float a004 = min(r.x * r.x, exp2(-9.28f * nv)) * r.x + r.y;
	return float2(-1.04f, 1.04f) * a004 + r.zw;
}

float xrn_burley(float nv, float nl, float lh, float rough)
{
	float f90 = 0.5f + 2.0f * rough * lh * lh;
	float lv = 1.0f + (f90 - 1.0f) * pow(1.0f - nl, 5.0f);
	float vv = 1.0f + (f90 - 1.0f) * pow(1.0f - nv, 5.0f);
	return lv * vv;
}

// radiance leaving the surface for a light of unit colour from direction L (already times n.l); spec = specular part
float3 xrn_direct(xrn_surface_light s, float3 L, out float3 spec)
{
	float3 H = normalize(L + s.V);
	float nl = saturate(dot(s.N, L));
	float nv = max(dot(s.N, s.V), 1e-4f);
	float nh = saturate(dot(s.N, H));
	float lh = saturate(dot(L, H));
	float3 F = xrn_f_schlick(s.f0, lh);
	float2 ab = xrn_env_brdf(nv, s.rough);
	float3 ess = s.f0 * ab.x + ab.y;
	float3 energy = 1.0f + s.f0 * (1.0f / max(ab.x + ab.y, 1e-3f) - 1.0f);
	// the engine's light colours are radiance scaled so that a white Lambert surface facing the light returns
	// the colour: BRDF * pi * n.l (the installed lighting uses the same scale)
	spec = xrn_d_ggx(nh, s.alpha) * xrn_v_smith(nv, nl, s.alpha) * F * energy * (XRN_PI * nl);
	// the diffuse lobe gets what the specular did not reflect
	float3 diff = s.diffuse * (1.0f - ess) * xrn_burley(nv, nl, lh, s.rough) * nl;
	return diff + spec;
}

// the accumulator convention of the installed lighting. Atmospherics: colour times radiance, specular luminance
// in alpha. Enhanced Shaders: colour times radiance (specular included), alpha is the emissive term (0 for lights).
float4 xrn_light_out(float3 light_color, float3 lit, float3 spec)
{
#ifdef ATMOS_SHARED_H
	return float4(light_color * lit, dot(light_color, LUMINANCE_VECTOR) * dot(spec, LUMINANCE_VECTOR));
#else
	return float4(light_color * lit, 0.0f);
#endif
}

#endif
