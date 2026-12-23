// X-Ray Native Realistic: the light model of the whole frame, for the sun, lamps and (xrn_sky.h) the sky.
// The accumulator holds linear radiance with the albedo applied; alpha: luminance of the specular part.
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
	float hemi;     // share of the sky it sees
	float transmit; // light that passes through (leaves, grass)
	float skin;     // 0..1: light spreads under the surface
	float sheen;    // 0..1: fibres of cloth standing off it
	float hair;     // 1: strands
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
	s.hemi = gbd.hemi;
	// people and mutants (class 7): bare skin by its hue, the cloth and gear of the same textures stay as they are
	float3 c = saturate(gbd.C);
	float sat = (c.r - c.b) / max(c.r, 0.05f);
	s.skin = step(6.5f / 7.0f, material.z) * step(c.b, c.g) * smoothstep(0.02f, 0.08f, c.r - c.g) * smoothstep(0.25f, 0.4f, sat)
	         * (1.0f - smoothstep(0.65f, 0.8f, sat)) * smoothstep(0.2f, 0.35f, c.r);
	// the engine tells hair and eyes from cloth by the names of their textures (porosity .2 and 0)
	bool body = material.z > 6.5f / 7.0f;
	s.hair = body && abs(material.y - 0.2f) < 0.05f ? 1.0f : 0.0f;
	bool eye = body && material.y < 0.05f;
	s.skin *= s.hair > 0.0f || eye ? 0.0f : 1.0f;
	s.sheen = body && !eye ? (1.0f - s.skin) * (1.0f - s.hair) * smoothstep(0.55f, 0.8f, s.rough) : 0.0f;
	[flatten] if (eye)
	{
		s.rough = 0.12f; // a film of tears
		s.alpha = s.rough * s.rough;
		s.f0 = 0.025f;
	}
	bool leaf = abs(material.z - 6.0f / 7.0f) < 0.5f / 7.0f;
	s.transmit = leaf ? 0.55f : 0.0f;
	// the installed rain pass writes a wet gloss over ours, leaves included; a crown of wet leaves is still no mirror
	if (leaf)
	{
		s.rough = max(s.rough, lerp(0.6f, 0.8f, saturate(length(gbd.P) / 25.0f)));
		s.alpha = s.rough * s.rough;
	}
	return s;
}

// any pixel of the G-buffer
xrn_surface_light xrn_surface(float2 tc, float2 pix)
{
	float4 material = s_xrn_material.Load(int3(pix, 0));
	if (!xrn_owned(material))
		material = float4(0.0f, 0.5f, 1.0f / 7.0f, 1.0f);
	return xrn_surface_from_gbuffer(gbuffer_load_data(tc, pix), material);
}

// Atmospherics' weathers give light colours as linear values, all others as display values
float3 xrn_light_color(float3 c)
{
#ifdef ATMOS_SHARED_H
	return max(c, 0.0f);
#else
	return SRGBToLinear(max(c, 0.0f));
#endif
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
	// light that comes in low does not reach into cracks and pores (D. Chan, "Material advances in Call of Duty: WWII", 2018)
	float micro = saturate(nl + 2.0f * s.cavity * s.cavity - 1.0f);
	nl *= lerp(0.65f, 1.0f, micro); // pores and cracks are shallow: most of the light still gets in
	float3 F = xrn_f_schlick(s.f0, lh);
	float2 ab = xrn_env_brdf(nv, s.rough);
	float3 ess = s.f0 * ab.x + ab.y;
	float3 energy = 1.0f + s.f0 * (1.0f / max(ab.x + ab.y, 1e-3f) - 1.0f);
	// the engine's light colours are radiance scaled so that a white Lambert surface facing the light returns
	// the colour: BRDF * pi * n.l (the installed lighting uses the same scale)
	spec = xrn_d_ggx(nh, s.alpha) * xrn_v_smith(nv, nl, s.alpha) * F * energy * (XRN_PI * nl);
	// crumbs, pores and blades shade each other in light that glances off: no white sheet on soil and grass against the sun
	// (the same share as for the sky, xrn_sky.h)
	spec *= lerp(1.0f, s.cavity * s.cavity * 0.55f, smoothstep(0.35f, 0.75f, s.rough)) * (s.transmit > 0.0f ? 0.35f : 1.0f);
	// the diffuse lobe gets what the specular did not reflect
	float3 diff = s.diffuse * (1.0f - ess) * xrn_burley(nv, nl, lh, s.rough) * nl;
	[branch] if (s.skin > 0.0f)
	{
		// red light travels furthest under the skin, so the shadow edge turns warm and soft: per-channel wrapped
		// diffuse, after E. Penner, "Pre-integrated skin shading", 2011 (normalised wrap: S. McAuley, 2013)
		const float3 w = float3(0.25f, 0.13f, 0.09f); // a hand or a face, seen from a step away
		float3 soft = saturate((dot(s.N, L) + w) / ((1.0f + w) * (1.0f + w)));
		diff = lerp(diff, s.diffuse * (1.0f - ess) * soft, s.skin);
	}
	[branch] if (s.sheen > 0.0f)
	{
		// fibres catch light that passes along the cloth: A. Estevez, C. Kulla, "Production friendly microfacet sheen BRDF",
		// 2017 (roughness 0.5), with D. Neubelt's visibility
		float sin2 = saturate(1.0f - nh * nh);
		float d = 4.0f * sin2 / (2.0f * XRN_PI);
		diff += lerp(0.03f, s.diffuse, 0.6f) * (s.sheen * 0.5f * d * XRN_PI * nl / (4.0f * (nl + nv - nl * nv) + 1e-3f));
	}
	[branch] if (s.hair > 0.0f)
	{
		// strands hang down along the head: light on their skin, and a second, coloured one from inside them
		// (T. Scheuermann, "Practical real-time hair rendering and shading", 2004)
		float3 up = float3(m_V._12, m_V._22, m_V._32);
		float3 T = up - s.N * dot(up, s.N);
		T = normalize(T + s.N * 1e-3f);
		float a = dot(normalize(T - s.N * 0.1f), H), b = dot(normalize(T + s.N * 0.2f), H);
		spec = (0.05f * pow(max(1.0f - a * a, 0.0f), 45.0f) + 0.35f * s.diffuse * pow(max(1.0f - b * b, 0.0f), 12.0f))
		       * (XRN_PI * saturate(nl * 1.5f) * s.cavity);
		diff = s.diffuse * saturate(lerp(0.25f, 1.0f, dot(s.N, L))) * 0.85f;
	}
	[branch] if (s.transmit > 0.0f)
	{
		// leaves are thin: the far side's light shows through, strongest when looking towards the light
		// (Barre-Brisebois & Bouchard, "Approximating translucency", GDC 2011); the green passes best
		float through = 0.45f * saturate(-dot(s.N, L)) + 0.75f * pow(saturate(dot(s.V, -normalize(L + s.N * 0.3f))), 4.0f);
		diff = diff * (1.0f - 0.35f * s.transmit) + s.diffuse * float3(0.95f, 1.1f, 0.55f) * (s.transmit * through * s.cavity);
	}
	return diff + spec;
}

// the brightness of lamps, fires and torches (xrn_local.h, xrn_air_lamp.ps)
#define XRN_LAMP_POWER 0.84f
// eyes get used to the yellow of a bulb: walls in its light look warm, not orange (partial chromatic adaptation, as for
// the blue of the sky in xrn_sky.h)
float3 xrn_lamp_color(float3 c)
{
	c = xrn_light_color(c);
	return lerp(c, dot(c, LUMINANCE_VECTOR), 0.35f);
}

// false: no light from L can reach the eye from this surface
// (L normalized)
bool xrn_lit(xrn_surface_light s, float3 L) { return dot(s.N, L) > 0.0f || s.transmit > 0.0f || (s.skin > 0.0f && dot(s.N, L) > -0.25f) || (s.hair > 0.0f && dot(s.N, L) > -0.34f); }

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
