// X-Ray Native Realistic: rain on the world, one pass over the finished G-buffer (the engine's wet surfaces pass).
// Everything about water on surfaces is decided here, so each material gets wet once and only where rain reaches it:
//  - under roofs it stays dry: the engine renders the scene from above, the edge is soft because rain drifts
//  - soil, brick and asphalt drink water: dark, dull sheen; metal and paint keep a glossy film; leaves only darken
//  - water stands in hollows of flat ground, cracks first (xrn_rain.h), and runs down walls in streaks
// Darkening of porous materials: S. Lagarde, "Water drop 3b: physically based wet surfaces", 2013.
// out: rg normal, b factor of the albedo, a gloss to add
#ifndef XRN_WETNESS_H
#define XRN_WETNESS_H
#include "common.h"
#include "lmodel.h"
#include "xrn_shadow.h"
#include "xrn_rain.h"
#include "xrn_steps.h"
#ifndef SKY_EPS
#define SKY_EPS 0.001f
#endif

Texture2D s_xrn_material; // metal, porosity, class / 7, cavity
Texture2D s_hud_mask;     // z: 1 first person
uniform float4 xrn_frost; // z: water still in the pores (engine: xrn_damp)
uniform float4 RainFallof; // y: distance the view from above covers, m

float3 xrn_wet_pos(int2 p)
{
	float z = s_position.Load(int3(p, 0)).z;
	return float3(z * ((float2(p) + 0.5f) * pos_decompression_params.zw - pos_decompression_params.xy), z);
}

// chord of the surface over +-d pixels; false where it is not one flat piece. The stored depth has 10 bits of mantissa,
// so close neighbours would give steps instead of a slope: the chord must be long.
bool xrn_wet_chord(int2 p, int2 d, float z, out float3 c)
{
	float3 a = xrn_wet_pos(p + d), b = xrn_wet_pos(p - d);
	c = a - b;
	float ia = 1.0f / max(a.z, 1e-3f), ib = 1.0f / max(b.z, 1e-3f), i = 1.0f / z; // 1/z is linear along a plane
	return a.z > SKY_EPS && b.z > SKY_EPS && abs(ia + ib - 2.0f * i) < 0.006f * i + 0.1f * abs(ia - ib);
}

// the flat face under the bump map
float3 xrn_wet_face(int2 p, float3 P, float3 N)
{
	float3 h, v;
	bool ok = xrn_wet_chord(p, int2(20, 0), P.z, h) || xrn_wet_chord(p, int2(6, 0), P.z, h);
	ok = (xrn_wet_chord(p, int2(0, 20), P.z, v) || xrn_wet_chord(p, int2(0, 6), P.z, v)) && ok;
	float3 g = cross(v, h);
	if (!ok || dot(g, g) < 1e-14f)
		return N;
	g = normalize(g);
	g = dot(g, P) > 0.0f ? -g : g;
	return dot(g, N) > 0.35f ? g : N;
}


float4 xrn_wetness(float2 tc, float2 pix)
{
	gbuffer_data gbd = gbuffer_load_data(tc, pix);
	float3 N = normalize(gbd.N);
	float4 dry = float4(gbuf_pack_normal(N), 1.0f, 0.0f);
	float soaked = saturate(rain_params.y), rain = saturate(rain_params.x);
	float damp = max(soaked, saturate(xrn_frost.z));
	[branch] if (damp <= 0.0f || gbd.P.z < SKY_EPS || s_hud_mask.Load(int3(pix, 0)).z > 0.5f)
		return dry; // the player's own gear has its drops already

	float4 m = s_xrn_material.Load(int3(pix, 0));
	if (m.z < 0.5f / 7.0f)
		m = float4(0.0f, 0.5f, 1.0f / 7.0f, 1.0f);
	int cls = int(m.z * 7.0f + 0.5f); // 3 mineral, 5 soil, 6 foliage, 7 cloth and skin
	float3 P = gbd.P;
	float3 G = xrn_wet_face(int2(pix), P, N);
	float3 Pw = mul(m_inv_V, float4(P, 1.0f)).xyz;
	float3 Gw = mul((float3x3)m_inv_V, G);

	// rain reaches it: seen from above, softened over about 30 cm; farther away by how open the place is
	float4 S = mul(m_shadow, float4(P + G * 0.06f, 1.0f));
	float2 soft = 0.3f * float2(length(m_shadow[0].xyz), length(m_shadow[1].xyz));
	float turn = xrn_shadow_turn(pix);
	float open = xrn_shadow_filter(S.xy / S.w, S.z / S.w, soft, turn, 8);
	float sky = smoothstep(0.08f, 0.22f, gbd.hemi / max(m.w, 0.4f));
	open = lerp(open, sky, smoothstep(RainFallof.y * 0.75f, RainFallof.y, P.z));

	float up = Gw.y;
	float wall = 1.0f - smoothstep(0.2f, 0.6f, abs(up));
	float wet = soaked * open * saturate(0.65f + 0.35f * up) * smoothstep(-0.7f, -0.1f, up);
	// it dries in patches: high and open places first, hollows and what lies in the shade last
	float reach = open * saturate(0.65f + 0.35f * up) * smoothstep(-0.7f, -0.1f, up);
	float late = 0.6f * xrn_noise21(Pw.xz * 0.8f + Pw.y) + 0.4f * xrn_noise21(Pw.xz * 4.3f);
	float pores = max(wet, reach * smoothstep(0.0f, 0.35f, damp * 1.35f - 0.7f * late * (1.0f - damp) - 0.15f * (1.0f - damp)) * min(damp * 2.0f, 1.0f));
	[branch] if (pores <= 0.002f)
		return dry;
	if (cls == 6)
		return float4(dry.xy, lerp(1.0f, 0.8f, wet), 0.0f);

	// walls: water comes down in streaks some 10-20 cm wide, thin runs move while it rains
	float run = 0.0f;
	[branch] if (wall > 0.0f && cls != 7)
	{
		float along = dot(Pw.xz, normalize(float2(-Gw.z, Gw.x) + 1e-5f));
		float streak = xrn_noise21(float2(along * 6.0f, Pw.y * 0.35f)) * 0.65f + xrn_noise21(float2(along * 19.0f + 5.0f, Pw.y * 0.8f)) * 0.35f;
		wet *= lerp(1.0f, smoothstep(0.25f, 0.65f, streak + 0.35f * (wet - 0.5f)), wall * 0.7f);
		float wobble = 0.12f * xrn_noise21(float2(along * 3.0f, Pw.y * 2.3f));
		run = smoothstep(0.62f, 0.8f, xrn_noise21(float2((along + wobble) * 23.0f, Pw.y * 1.1f + timers.x * 0.55f))) * wall * wet * rain;
	}

	float metal = saturate(m.x), drinks = saturate(m.y) * (1.0f - metal);
	float shade = pow(lerp(1.0f, 0.33f, max(wet, pores) * drinks), 1.0f / 2.2f);
	float film = wet * smoothstep(0.15f, 0.7f, up);
	float gloss = gbd.gloss;
	float sheen = cls == 5 ? 0.22f : 0.42f; // soil stays crumbly under its film, asphalt and brick get smoother
	gloss = lerp(gloss, max(gloss, lerp(0.55f, sheen - 0.05f, drinks)), wet * 0.6f);
	gloss = lerp(gloss, max(gloss, lerp(0.92f, sheen, drinks)), film);
	gloss = lerp(gloss, max(gloss, 0.8f), run);
	N = normalize(lerp(N, G, max(film * lerp(0.8f, 0.2f, drinks), run * 0.6f)));

	[branch] if (cls == 5 || cls == 3)
	{
		float height = saturate(0.5f + (m.w - 1.0f) * 1.2f);
		float water = xrn_puddle(Pw.xz, up, height, soaked * open);
		[branch] if (water > 0.0f)
		{
			float2 slope = xrn_rain_rings(Pw.xz, rain * open, length(P)) + xrn_step_rings(Pw.xz);
			float3 level = normalize(mul((float3x3)m_V, float3(-slope.x, 1.0f, -slope.y)));
			N = normalize(lerp(N, level, water));
			gloss = lerp(gloss, 0.97f, water);
			shade *= lerp(1.0f, 0.93f, water); // a finger of water takes next to no light, the soaked ground below is dark already
		}
	}
	return float4(gbuf_pack_normal(N), shade, max(gloss - gbd.gloss, 0.0f));
}
#endif
