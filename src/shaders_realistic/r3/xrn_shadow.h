// X-Ray Native Realistic: shadow map filtering. A shadow is sharp where the object touches the ground and softens with
// the distance to it, by the real size of the light: the sun's disc is 0.53 degrees wide, a lamp has a bulb.
//  - percentage-closer soft shadows: R. Fernando, 2005; sampling on a rotated Vogel disc (golden angle spiral)
//  - the metres-to-texels scales come from the shadow matrix itself, so every cascade and lamp gets the same softness
//  - normal offset instead of depth bias: D. Holbert, "Saying goodbye to shadow acne", GDC 2011
#ifndef XRN_SHADOW_H
#define XRN_SHADOW_H

Texture2D s_smap : register(ps, t0);
SamplerComparisonState smp_smap;
uniform float4x4 m_shadow; // view space -> shadow map (uv, depth, w)
#ifdef USE_SUNMASK
float3x4 m_sunmask;
float xrn_sunmask(float3 P) { return s_lmap.SampleLevel(smp_linear, mul(m_sunmask, float4(P, 1.0f)), 0).w; }
#else
float xrn_sunmask(float3 P) { return 1.0f; }
#endif

#define XRN_SUN_TAN 0.00465f  // half of the sun's 0.53 degrees
// m: edges are no softer than what stands 9 m away gives. The crowns of the game are 10-20 m high, but their leaves are
// cards with gaps of a hand's width: the full width melts the pattern into a haze, which on a bright road looks like no shadow
#define XRN_SUN_SOFT 0.04f
#define XRN_LAMP_RADIUS 0.035f // m

#if !defined(SUN_QUALITY) || SUN_QUALITY < 2
#define XRN_SHADOW_TAPS 12
#define XRN_BLOCKER_TAPS 6
#elif SUN_QUALITY < 4
#define XRN_SHADOW_TAPS 20
#define XRN_BLOCKER_TAPS 9
#else
#define XRN_SHADOW_TAPS 32
#define XRN_BLOCKER_TAPS 14
#endif

float2 xrn_vogel(int i, int n, float turn)
{
	float s, c;
	sincos(i * 2.39996323f + turn, s, c);
	return float2(c, s) * sqrt((i + 0.5f) / n);
}

// where frames are averaged (xrn_frame.w) each one turns the taps another way, else the grain would stay on the screen
#include "xrn_noise.h"
float xrn_shadow_turn(float2 pix)
{
	return 6.2831853f * frac(52.9829189f * frac(dot(pix, float2(0.06711056f, 0.00583715f))) + xrn_frame.w * frac(xrn_frame.x * 0.61803399f));
}

float xrn_shadow_filter(float2 uv, float z, float2 radius, float turn, int taps)
{
	float lit = 0.0f;
	[loop] for (int i = 0; i < taps; ++i)
		lit += s_smap.SampleCmpLevelZero(smp_smap, uv + xrn_vogel(i, taps, turn) * radius, z).x;
	return lit / taps;
}

// The same for the edges of shadows, taps: a multiple of 4. A quarter of them, spread over the whole disc, tells lit and
// shaded places from the edges; only there the rest is taken, so that many taps cost little.
float xrn_shadow_edge(float2 uv, float z, float2 radius, float turn, int taps)
{
	float lit = 0.0f;
	[loop] for (int i = 3; i < taps; i += 4)
		lit += s_smap.SampleCmpLevelZero(smp_smap, uv + xrn_vogel(i, taps, turn) * radius, z).x;
	[branch] if (lit <= 0.0f || lit >= taps / 4 - 0.001f)
		return saturate(lit);
	[loop] for (int k = 0; k < taps; ++k)
	{
		[branch] if ((k & 3) != 3)
			lit += s_smap.SampleCmpLevelZero(smp_smap, uv + xrn_vogel(k, taps, turn) * radius, z).x;
	}
	return lit / taps;
}

// depth of what stands between the light and the surface, between the mean and the
// nearest: a leaf close by keeps its outline under a high crown; y of the result: share of blocking taps
float2 xrn_blockers(float2 uv, float z, float2 radius, float turn)
{
	float sum = 0.0f, n = 0.0f, nearest = 0.0f;
	[loop] for (int i = 0; i < XRN_BLOCKER_TAPS; ++i)
	{
		float d = s_smap.SampleLevel(smp_nofilter, uv + xrn_vogel(i, XRN_BLOCKER_TAPS, turn) * radius, 0).x;
		float b = step(d, z);
		sum += d * b;
		nearest = max(nearest, d * b);
		n += b;
	}
	return float2(lerp(sum / max(n, 1.0f), nearest, 0.6f), n / XRN_BLOCKER_TAPS);
}

// parallel light: P and N in view space
float xrn_shadow_sun(float3 P, float3 N, float nl, float2 pix)
{
	float2 uv_m = float2(length(m_shadow[0].xyz), length(m_shadow[1].xyz)); // uv per metre
	float z_m = length(m_shadow[2].xyz);                                    // depth per metre
	float texel = 1.0f / float(SMAP_size);
	float texel_m = texel / max(uv_m.x, 1e-6f);
	P += N * (texel_m * (0.9f + 1.6f * saturate(1.0f - nl)));
	float4 S = mul(m_shadow, float4(P, 1.0f));
	S.xyz /= S.w;
	if (any(S.xy < 0.0f) || any(S.xy > 1.0f))
		return 1.0f;
	float turn = xrn_shadow_turn(pix);
	float2 search = max(uv_m * XRN_SUN_SOFT, 1.5f * texel);
	// a slanted surface rises towards the light inside the filter's disc and would shade itself in dots
	float slant = min(sqrt(saturate(1.0f - nl * nl)) / max(nl, 0.1f), 4.0f) * z_m / max(uv_m.x, 1e-6f);
	float2 b = xrn_blockers(S.xy, S.z - search.x * slant * 0.35f, search, turn);
	[branch] if (b.y <= 0.0f)
		return 1.0f;
	float metres = max(S.z - b.x, 0.0f) / max(z_m, 1e-7f);
	float2 radius = max(uv_m * min(XRN_SUN_TAN * metres, XRN_SUN_SOFT), 0.9f * texel);
	return xrn_shadow_edge(S.xy, S.z - radius.x * slant * 0.6f, radius, turn, XRN_SHADOW_TAPS);
}

// lamp or torch: perspective map
float xrn_shadow_lamp(float3 P, float3 N, float nl, float2 pix)
{
	float4 S = mul(m_shadow, float4(P, 1.0f));
	float3 axis = m_shadow[3].xyz;
	float aa = max(dot(axis, axis), 1e-8f);
	float2 uv_t = float2(length(m_shadow[0].xyz - axis * (dot(m_shadow[0].xyz, axis) / aa)),
	                     length(m_shadow[1].xyz - axis * (dot(m_shadow[1].xyz, axis) / aa))); // uv * w per metre
	float texel = 1.0f / float(SMAP_size);
	float texel_m = texel * S.w / max(uv_t.x, 1e-6f);
	P += N * (texel_m * (1.0f + 2.0f * saturate(1.0f - nl)));
	S = mul(m_shadow, float4(P, 1.0f));
	float3 T = S.xyz / S.w;
	float turn = xrn_shadow_turn(pix);
	float2 b = xrn_blockers(T.xy, T.z, 3.0f * texel, turn);
	[branch] if (b.y <= 0.0f)
		return 1.0f;
	// depth = a + c / w along the light's axis
	float a = dot(m_shadow[2].xyz, axis) / aa;
	float c = S.z - a * S.w;
	float wb = c / min(b.x - a, -1e-6f);
	wb = clamp(wb, 0.05f, S.w);
	float2 radius = clamp(uv_t * (XRN_LAMP_RADIUS * (S.w - wb) / (wb * S.w)), 0.8f * texel, 6.0f * texel);
	return xrn_shadow_edge(T.xy, T.z, radius, turn, XRN_SHADOW_TAPS / 8 * 4 + 4);
}

// Is this point in the same room as the lamp? Share of a wide part of the shadow map where the lamp's light gets about as
// far as the point: some of it does around a cupboard or a pillar, none through a wall.
float xrn_lamp_reach(float3 P, float nl, float2 pix)
{
	float4 S = mul(m_shadow, float4(P, 1.0f));
	float3 axis = m_shadow[3].xyz;
	float aa = max(dot(axis, axis), 1e-8f);
	float a = dot(m_shadow[2].xyz, axis) / aa;
	float c = S.z - a * S.w; // depth = a + c / w along the light's axis
	// a floor or wall that faces the lamp rises towards it within the wide disc; the far side of a wall is close behind it
	float w = max(S.w - lerp(0.1f, 0.35f * S.w, saturate(nl * 5.0f)), 0.05f);
	// lamps share one map: no tap may leave this lamp's part of it. Its middle is where the axis goes; its size is not
	// known here, but the point itself is inside, and so is all within 14 degrees of the axis
	float2 middle = float2(dot(m_shadow[0].xyz, axis), dot(m_shadow[1].xyz, axis)) / aa;
	float2 slope = float2(length(m_shadow[0].xyz - axis * middle.x), length(m_shadow[1].xyz - axis * middle.y)); // uv per tangent
	float2 at = S.xy / S.w;
	float2 most = max(abs(at - middle), 0.25f * slope);
	float turn = xrn_shadow_turn(pix), lit = 0.0f;
	[loop] for (int i = 0; i < 6; ++i)
	{
		float2 tap = at + xrn_vogel(i, 6, turn) * 0.2f * slope;
		lit += s_smap.SampleCmpLevelZero(smp_smap, clamp(tap, middle - most, middle + most), a + c / w).x;
	}
	return lit / 6.0f;
}
#endif
