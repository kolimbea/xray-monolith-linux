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

#include "common.h"

#ifndef XRN_GBUFFER_VELOCITY
#define XRN_GBUFFER_VELOCITY 0
#endif
#ifndef XRN_MATERIAL_RT
#define XRN_MATERIAL_RT 0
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

// Wet surfaces (Lagarde, "Water drop 2b - Dynamic rain and its effects", 2013). The engine's wetness
// (rain_params.y: rises while it rains, dries after) applies to the sky-exposed part (lightmap/vertex hemi, so
// roofs and interiors stay dry). Pores fill first: porous dielectrics darken; then a water film on upward
// faces raises gloss and hides the surface relief (normal toward the geometric one). The installed lighting does
// this in calc_char_params, which our surfaces no longer go through.
void xrn_wet(inout float3 albedo_srgb, inout float gloss, inout float3 N, float3 N_geo, float hemi, float metal,
             float porosity)
{
	float wet = saturate(rain_params.y);
	[branch] if (wet <= 0.0f)
		return;
	float up = dot(N_geo, normalize(mul(m_V, float4(0.0f, 1.0f, 0.0f, 0.0f))));
	// wind drives rain onto walls too: vertical faces soak at 60 % of the upward ones
	// hemi measured ~0.3 under open sky on GAMMA levels, interiors < 0.1
	wet *= smoothstep(0.08f, 0.22f, hemi) * saturate(0.6f + 0.4f * up);
	float darken = wet * saturate(porosity) * (1.0f - metal);
	albedo_srgb *= pow(lerp(1.0f, 0.4f, darken), 1.0f / 2.2f); // linear albedo down to 40 % when soaked
	float film = wet * smoothstep(0.15f, 0.7f, up);
	gloss = lerp(gloss, max(gloss, 0.55f), wet * 0.5f); // a thin wet layer everywhere
	gloss = lerp(gloss, 0.92f, film);
	N = normalize(lerp(N, N_geo, film * 0.8f));
}

xrn_gbuffer xrn_pack(float3 N_eye, float hemi, float3 P_eye, float mtl, float3 albedo, float gloss, float cavity,
                     float metal)
{
	xrn_gbuffer O;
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
