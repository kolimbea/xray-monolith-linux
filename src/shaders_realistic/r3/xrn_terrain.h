// X-Ray Native Realistic: terrain. XRN_TERRAIN_FAR: the distant variant (no layer maps bound).
//  - layers meet by height, not by a cross-fade: A. Mishkinis, "Advanced terrain texture splatting", 2013
//  - a second, larger scale of each layer takes over with distance and hides the tiling
//  - parallax near the camera from the blended layer heights (engine: s_terrain_h, four heights in one texture)
#include "xrn_gbuffer.h"
#include "xrn_rain.h" // noise
#include "xrn_steps.h"

#ifdef XRN_TERRAIN_FAR
#define XRN_IN p_flat
#else
#define XRN_IN p_bumped
#endif

Texture2D s_terrain_h;

// depth of the ground's own relief from the highest stone to the bottom of a crack, metres: a worn road or a trodden path
#define XRN_GROUND_RELIEF 0.018f

#ifndef XRN_TERRAIN_FAR
// noise: -0.5..0.5, frays the border the way soil creeps over the edge of a road
float4 xrn_layer_weights(float4 mask, float4 h, float noise)
{
	float4 w = mask + (h * 0.5f + noise * float4(0.5f, -0.5f, 0.35f, -0.35f)) * step(0.004f, mask);
	float top = max(max(w.x, w.y), max(w.z, w.w)) - 0.55f; // width of the transition
	w = max(w - top, 0.0f) * step(0.004f, mask);
	return w / max(dot(w, 1.0f), 1e-4f);
}

// a PBR layer (Atmospherics' packs): its smallest mip is near (.5, .5) with alpha 1; the pack holds the plain normal in
// rgb, roughness in a, and occlusion in the albedo's alpha
bool xrn_pbr_layer(Texture2D bump_map)
{
	float4 k = bump_map.SampleLevel(smp_nofilter, 0.5f, 16.0f);
	return abs(k.r - 0.5f) < 0.08f && abs(k.g - 0.5f) < 0.08f && k.a > 0.94f && k.r - k.g > 0.05f;
}

void xrn_layer(Texture2D albedo_map, Texture2D bump_map, float2 tc, float4 d, float far_mix, float w, inout float3 albedo,
               inout float3 n, inout float gloss, inout float occ)
{
	[branch] if (w <= 0.004f)
		return;
	float4 a = 0.0f;
	float4 b = 0.0f;
	[branch] if (far_mix < 1.0f)
	{
		a = albedo_map.SampleGrad(smp_base, tc, d.xy, d.zw) * (1.0f - far_mix);
		b = bump_map.SampleGrad(smp_base, tc, d.xy, d.zw) * (1.0f - far_mix);
	}
	[branch] if (far_mix > 0.0f)
	{
		const float k = 0.217f;
		a += albedo_map.SampleGrad(smp_base, tc * k, d.xy * k, d.zw * k) * far_mix;
		b += bump_map.SampleGrad(smp_base, tc * k, d.xy * k, d.zw * k) * far_mix;
	}
	albedo += a.rgb * w;
	[branch] if (xrn_pbr_layer(bump_map))
	{
		float2 nxy = b.xy * 2.0f - 1.0f;
		n += float3(nxy, sqrt(saturate(1.0f - dot(nxy, nxy)))) * (0.5f * w);
		gloss += (1.0f - b.a) * w;
		occ += (a.a - 1.0f) * w;
	}
	else
	{
		n += (b.wzy - 0.5f) * w;
		gloss += min(b.x, 0.45f) * w; // old gloss maps: dry soil and asphalt never shine
	}
}
#endif

xrn_gbuffer main(XRN_IN I)
{
	float2 tc = I.tcdh.xy;
	float4 base = s_base.Sample(smp_base, tc);
	float dist = length(I.position.xyz);
	float3 Pw = mul(m_inv_V, float4(I.position.xyz, 1.0f)).xyz;
	float3 albedo;
	float gloss = 0.0f, height = 0.5f, cavity = 1.0f;
	float3 N;

#ifdef XRN_TERRAIN_FAR
	float3 N_geo = normalize(I.N);
	albedo = base.rgb;
	gloss = 0.12f;
	N = N_geo;
#else
	float3x3 TBN = float3x3(I.M1, I.M2, I.M3);
	float3 N_geo = normalize(float3(I.M1.z, I.M2.z, I.M3.z));
	float4 mask = s_mask.Sample(smp_base, tc);
	mask /= max(dot(mask, 1.0f), 1e-3f);
	float2 td = I.tcdbump;
	float4 d = float4(ddx(td), ddy(td));

	float4 h = s_terrain_h.SampleGrad(smp_base, td, d.xy, d.zw);
	float h_mip = s_terrain_h.CalculateLevelOfDetail(smp_base, td); // the march needs no anisotropic filter, the most costly read there is
	uint hw, hh;
	s_terrain_h.GetDimensions(hw, hh);
	float wide_mip = log2(max(0.02f * hw, 1.0f));
	float have_h = step(1e-4f, dot(h, 1.0f)); // not bound: reads 0
	float near_f = saturate(1.0f - (dist - 5.0f) / 7.0f) * have_h;
	// metres one repeat of the layer covers here: the relief is given in metres, whatever the texture's scale
	float tile_m = sqrt(length(cross(ddx(I.position.xyz), ddy(I.position.xyz))) / max(abs(d.x * d.w - d.y * d.z), 1e-12f));
	[branch] if (near_f > 0.0f)
	{
		float3 V = normalize(mul(-I.position.xyz, TBN));
		float2 shift = V.xy / max(V.z, 0.25f) * (XRN_GROUND_RELIEF / clamp(tile_m, 0.3f, 20.0f) * near_f);
		const int steps = 10;
		float2 stp = shift / steps;
		float2 cur = td;
		float depth = 0.0f, prev = 0.0f;
		float surf = 1.0f - dot(h, mask), prev_surf = surf;
		[loop] for (int i = 0; i < steps && depth < surf; ++i)
		{
			prev = depth;
			prev_surf = surf;
			cur -= stp;
			depth += 1.0f / steps;
			surf = 1.0f - dot(s_terrain_h.SampleLevel(smp_base, cur, h_mip), mask);
		}
		float a = surf - depth, b = prev_surf - prev;
		td = lerp(cur, cur + stp, saturate(a / min(a - b, -1e-4f)));
		h = s_terrain_h.SampleGrad(smp_base, td, d.xy, d.zw);
	}
	float fray = xrn_noise21(Pw.xz * 1.3f) * 0.5f + xrn_noise21(Pw.xz * 4.1f + 3.1f) * 0.3f + xrn_noise21(Pw.xz * 13.0f + 7.7f) * 0.2f - 0.5f;
	float4 w = xrn_layer_weights(mask, h, fray);
	// relief against its surroundings (about a hand width, so that wide dips do not turn into stains): cracks and hollows below 0, stones above
	float4 around = s_terrain_h.SampleLevel(smp_base, td, max(h_mip + 3.0f, wide_mip));
	float relief = dot(w, h - around) * have_h;
	height = saturate(0.5f + relief * 1.6f);

	float far_mix = smoothstep(10.0f, 45.0f, dist) * 0.75f;
	albedo = 0.0f;
	float3 n = 0.0f;
	float occ = 1.0f;
	xrn_layer(s_dt_r, s_dn_r, td, d, far_mix, w.r, albedo, n, gloss, occ);
	xrn_layer(s_dt_g, s_dn_g, td, d, far_mix, w.g, albedo, n, gloss, occ);
	xrn_layer(s_dt_b, s_dn_b, td, d, far_mix, w.b, albedo, n, gloss, occ);
	xrn_layer(s_dt_a, s_dn_a, td, d, far_mix, w.a, albedo, n, gloss, occ);
	albedo *= base.rgb * 2.0f;
	N = normalize(mul(TBN, normalize(float3(n.xy * 1.25f, max(n.z, 0.05f)))));
	cavity = max(1.0f + min(relief, 0.0f) * 1.7f, 0.5f) * occ;
	// dirt and damp collect in the hollows, the tops are worn and dusty
	albedo *= lerp(1.0f, 0.72f, saturate(-relief * 2.5f)) * (1.0f + 0.05f * saturate(relief * 3.0f));
#endif

	// the ground textures are painted for dim light: under a real sun they come out as pale chalk
	albedo = max(lerp(dot(albedo, float3(0.2126f, 0.7152f, 0.0722f)), albedo, 1.2f), 0.0f) * 0.84f;
#ifndef XRN_TERRAIN_FAR
	float3 print = xrn_footprints(Pw.xz, dist);
	N = normalize(N + mul((float3x3)m_V, float3(-print.x, 0.0f, -print.y)));
	albedo *= 1.0f - 0.22f * print.z; // pressed together and damp from below
	gloss += 0.1f * print.z;
	cavity *= 1.0f - 0.35f * print.z;
#endif
	float hemi = base.w;
	gloss = xrn_spec_aa(N, saturate(gloss));

	float ms = xmaterial;
#ifdef USE_R2_STATIC_SUN
	ms = s_lmap.Sample(smp_base, tc).w;
#endif
	xrn_gbuffer O = xrn_pack(N, hemi * cavity, I.position.xyz, ms, saturate(albedo), gloss, cavity, 0.0f);
#if XRN_MATERIAL_RT
	O.material = float4(0.0f, 0.85f, 5.0f / 7.0f, cavity);
#endif
#if XRN_GBUFFER_VELOCITY
	O.velocity = xrn_velocity(I.vel_curr, I.vel_prev, -0.3f); // the installed passes' terrain code
#endif
	return O;
}
