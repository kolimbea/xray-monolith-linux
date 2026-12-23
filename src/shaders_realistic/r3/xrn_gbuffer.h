// X-Ray Native Realistic: G-buffer writing shared by the scene shaders of our set.
//
// Interface with the installed shaders (whatever mods are installed): the vertex shaders stay theirs, so the
// pixel input structs (p_bumped, p_flat), samplers and constants come from their "common.h"; the G-buffer
// encoding is theirs too (gbuf_pack_normal / gbuf_pack_hemi_mtl), so their lighting reads what we write.
// Ours: texture decoding, normal and detail blending, parallax, specular anti-aliasing, cavity and the
// material target (rt_Material, slot 4).
//
// Techniques (published, re-implemented here):
//  - reoriented normal mapping: Barre-Brisebois & Hill, "Blending in Detail", 2012
//  - specular anti-aliasing from normal variance: Kaplanyan, Hill, Patney, Lefohn, "Filtering distributions of
//    normals for shading antialiasing", HPG 2016; Tokuyoshi & Kaplanyan, "Improved geometric specular
//    antialiasing", I3D 2019
//  - parallax occlusion mapping with a secant refinement: Tatarchuk, "Dynamic parallax occlusion mapping with
//    approximate soft shadows", I3D 2006
#ifndef XRN_GBUFFER_H
#define XRN_GBUFFER_H

// The engine sets the heat of an object whatever shaders are installed, but only some of them declare it. Ours is
// declared here; the installed declaration, if any, is moved out of the way (nothing of ours reads it).
#define L_hotness xrn_installed_hotness
#include "common.h"
#undef L_hotness
uniform float4 L_hotness;

#ifndef XRN_GBUFFER_VELOCITY
#define XRN_GBUFFER_VELOCITY 0
#endif
#ifndef XRN_MATERIAL_RT
#define XRN_MATERIAL_RT 0
#endif

#if defined(XRN_MSAA_SAMPLES) && defined(XRN_AREF)
#define XRN_COVERAGE
#include "xrn_msaa.h"
#endif

// engine (Blender_Recorder_StandartBinding.cpp): metal, porosity, class / 7, foliage transmission of the base texture
uniform float4 xrn_material;

struct xrn_gbuffer
{
	float4 position : SV_Target0; // installed encoding: normal xy, depth, hemi + material id
	float4 C : SV_Target1;        // albedo, gloss
	float4 H : SV_Target2;        // heat vision
#if XRN_GBUFFER_VELOCITY
	float4 velocity : SV_Target3; // screen-space motion, hud/skinned tag, TAA mask
#endif
#if XRN_MATERIAL_RT
	float4 material : SV_Target4; // metal, porosity, class / 7 (0 = nothing written), cavity
#endif
#ifdef XRN_COVERAGE
	uint covers : SV_Coverage; // the others leave it out: with it depth is tested after the shader
#endif
};

// Atmospherics marks textures that carry a PBR pack (bumpX = ao, roughness, metal, sss) through the material id
bool xrn_pbr_pack() { return xmaterial * 4.0f - 0.5f > 4.25f; }

struct xrn_surface
{
	float4 base;   // albedo, alpha
	float3 normal; // tangent space, not normalized
	float gloss;
	float height;  // 0.5 = the surface
	float ao;      // baked ambient occlusion of PBR packs, 1 otherwise
	float metal;   // from a PBR pack, -1 = unknown (the material rules decide)
};

float3 xrn_rnm(float3 base, float3 detail)
{
	float3 t = base + float3(0.0f, 0.0f, 1.0f);
	float3 u = detail * float3(-1.0f, -1.0f, 1.0f);
	return t * dot(t, u) / t.z - u;
}

// specular AA: widen the lobe where the normal changes inside the pixel footprint (needs uniform control flow)
// even dots for things that come and go (J. Jimenez, "Next generation post processing in Call of Duty", 2014)
float xrn_dots(float2 pix) { return frac(52.9829189f * frac(dot(floor(pix), float2(0.06711056f, 0.00583715f)))) * 0.99f + 0.005f; }

float xrn_spec_aa(float3 N_eye, float gloss)
{
	float3 du = ddx(N_eye);
	float3 dv = ddy(N_eye);
	float variance = 0.25f * (dot(du, du) + dot(dv, dv));
	float kernel = min(2.0f * variance, 0.18f);
	float rough = 1.0f - saturate(gloss);
	float a2 = saturate(rough * rough * rough * rough + kernel);
	return 1.0f - sqrt(sqrt(a2));
}

// surface cavity from the height map: crevices get less ambient light
float xrn_cavity(float height)
{
	return lerp(1.0f, saturate(0.35f + height * 1.3f), 0.6f);
}

float4 xrn_heat()
{
	return L_hotness.x > 0.0f ? float4(L_hotness.x, 0.0f, 0.0f, 1.0f) : float4(0.0f, 0.0f, 0.0f, 0.0f);
}

float4 xrn_velocity(float4 curr, float4 prev, float tag)
{
	float2 mv = (curr.xy / curr.w) - (prev.xy / prev.w);
	return float4(float2(mv.x, -mv.y) * 0.5f, tag, 0.0f);
}

// skinned geometry is marked by the installed vertex shaders through vel_curr.z (Atmospherics' convention)
float xrn_skinned_tag(float4 vel_curr) { return vel_curr.z < -0.5f ? -0.7f : 0.0f; }

// engine: x dew, y hoarfrost, 0..1: a clear calm night leaves them on what lies under the open sky
uniform float4 xrn_frost;

float xrn_frost_noise(float2 p)
{
	float2 i = floor(p), f = frac(p);
	f = f * f * (3.0f - 2.0f * f);
	float4 h = frac(sin(float4(dot(i, float2(127.1f, 311.7f)), dot(i + float2(1, 0), float2(127.1f, 311.7f)),
	                           dot(i + float2(0, 1), float2(127.1f, 311.7f)), dot(i + 1.0f, float2(127.1f, 311.7f)))) * 43758.5453f);
	return lerp(lerp(h.x, h.y, f.x), lerp(h.z, h.w, f.x), f.y);
}

void xrn_dew_and_frost(float3 N_eye, float3 P_eye, float hemi, float cavity, inout float3 albedo, inout float gloss)
{
	int cls = int(xrn_material.z * 7.0f + 0.5f); // 6 foliage, 7 cloth and skin: warm bodies stay free
	[branch] if (xrn_frost.x + xrn_frost.y > 0.01f && cls != 7)
	{
		float up = mul((float3x3)m_inv_V, N_eye).y;
		float open = smoothstep(0.1f, 0.3f, hemi / max(cavity, 0.4f)) * smoothstep(-0.1f, 0.6f, up);
		float2 Pw = mul(m_inv_V, float4(P_eye, 1.0f)).xz;
		float patches = 0.55f + 0.45f * xrn_frost_noise(Pw * 0.7f);
		// crystals grow on edges and tips first; far away their pattern is finer than a pixel
		float fine = lerp(xrn_frost_noise(Pw * 90.0f), 0.5f, saturate(P_eye.z / 12.0f));
		float white = xrn_frost.y * open * patches * saturate(0.35f + fine) * (cls == 6 ? 0.75f : 0.5f) * saturate(cavity);
		albedo = lerp(albedo, float3(0.74f, 0.77f, 0.80f), white);
		gloss = lerp(gloss, 0.35f, white);
		float dew = xrn_frost.x * open * patches * (cls == 6 ? 1.0f : cls == 5 ? 0.6f : 0.3f);
		albedo *= 1.0f - 0.10f * dew;
		gloss = lerp(gloss, max(gloss, 0.62f), dew * 0.7f);
	}
}

xrn_gbuffer xrn_pack(float3 N_eye, float hemi, float3 P_eye, float mtl, float3 albedo, float gloss, float cavity,
                     float metal)
{
	xrn_gbuffer O;
#ifdef XRN_COVERAGE
	O.covers = 0xffffffffu;
#endif
#ifndef XRN_HUD
	xrn_dew_and_frost(N_eye, P_eye, hemi, cavity, albedo, gloss);
#endif
	O.position = float4(gbuf_pack_normal(N_eye), P_eye.z, gbuf_pack_hemi_mtl(hemi, mtl));
	O.C = float4(albedo, gloss);
	O.H = xrn_heat();
#if XRN_MATERIAL_RT
	float m = metal >= 0.0f ? metal : xrn_material.x;
	// class 0 is "nothing written": anything we write has at least the generic class
	O.material = float4(m, xrn_material.y, max(xrn_material.z, 1.0f / 7.0f), cavity);
#endif
	return O;
}

#endif
