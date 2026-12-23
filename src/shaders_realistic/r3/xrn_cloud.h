// xrn_cloud.h: X-Ray Native Realistic: clouds with a body: heaps with flat bases on fair days, a grey sheet when it is
// overcast, towers with lightning inside in a storm (r__realistic_sky). They pass overhead with the wind and their
// shadows on the ground (xrn_sun.h) are of the same weather.
//  - shapes from layers of noise with a height curve for each kind: A. Schneider, "The real-time volumetric cloudscapes of
//    Horizon Zero Dawn", SIGGRAPH 2015
//  - light scattered many times as a few weaker, softer copies of the first: M. Wrenninge et al., "Oz: the great and
//    volumetric", 2013
#ifndef XRN_CLOUD_H
#define XRN_CLOUD_H

#define XRN_CLOUD_LOW 900.0f   // metres over the ground: bases
#define XRN_CLOUD_EARTH 6360000.0f

uniform float4 xrn_cloud_sky;  // x: share of the sky they cover, y: 0 heaps .. 1 a sheet, z: 1 storm towers, w: thickness, m
uniform float4 xrn_cloud_move; // xy: how far the wind has carried them, m, z: seconds, w: 1 the real sky is shown
Texture3D<float> s_xrn_cloud_noise; // 64^3, repeats, all values equally often (engine: r4_rendertarget_xrn_sky.cpp)

float xrn_cloud_noise(float3 p) { return s_xrn_cloud_noise.SampleLevel(smp_linear, p, 0); }

// metres between two looks into the cloud: lumps smaller than that would only flicker, they become their mean
static float xrn_cloud_step = 0.0f;
float xrn_cloud_lump(float3 p, float size) { return lerp(0.5f, xrn_cloud_noise(p), saturate(2.0f - xrn_cloud_step / size)); }

float xrn_remap(float x, float a, float b) { return saturate((x - a) / max(b - a, 1e-4f)); }

// 0 outside, 1 a few dozen metres inside; P: metres, y over the ground; fine: with the lumps at the edges
float xrn_cloud_density(float3 P, bool fine)
{
	float h = (P.y - XRN_CLOUD_LOW) / xrn_cloud_sky.w;
	[branch] if (h <= 0.0f || h >= 1.0f)
		return 0.0f;
	float sheet = xrn_cloud_sky.y;
	float3 q = P;
	q.xz -= xrn_cloud_move.xy;
	q.xz += h * 210.0f * normalize(xrn_cloud_move.xy + 1e-3f); // the tops run ahead
	// where clouds are at all: patches of some kilometres
	float patches = xrn_cloud_noise(float3(q.x, 7300.0f, q.z) / 21000.0f) * 0.65f + xrn_cloud_noise(float3(q.z, 2100.0f, q.x) / 8700.0f) * 0.35f;
	float cover = saturate(xrn_cloud_sky.x * 1.25f - 0.12f + (patches - 0.5f) * 1.1f * (1.0f - sheet * 0.8f));
	[branch] if (cover <= 0.0f)
		return 0.0f;
	float body = xrn_cloud_noise(q / 4300.0f) * 0.62f + xrn_cloud_noise(q / 1700.0f + 0.37f) * 0.38f;
	// heaps get narrower with height, a sheet ends all at once
	float narrow = lerp(h * h * lerp(0.55f, 0.25f, xrn_cloud_sky.z), 0.35f * saturate((h - 0.7f) * 3.3f), sheet);
	float d = body - (1.0f - cover * lerp(0.72f, 1.3f, max(sheet, xrn_cloud_sky.z))) - narrow;
	[branch] if (d <= 0.0f)
		return 0.0f;
	float lumps = 0.55f;
	[branch] if (fine)
	{
		float3 r = q + float3(0.0f, xrn_cloud_move.z * 0.35f, 0.0f); // they boil
		lumps = xrn_cloud_noise(r / 800.0f + 0.11f) * 0.5f + xrn_cloud_lump(r / 290.0f, 290.0f) * 0.32f + xrn_cloud_lump(q / 105.0f, 105.0f) * 0.18f;
	}
	d -= (1.0f - lumps) * lerp(0.30f, 0.16f, sheet);
	return saturate(d * lerp(9.0f, 3.0f, sheet)) * saturate(h * 12.0f); // a flat base
}

#define XRN_CLOUD_THICK 0.045f // per metre inside

// light of the sun that gets to a point through the clouds above it: optical depth
float xrn_cloud_shade(float3 P, float3 to_sun)
{
	float depth = 0.0f, before = 0.0f;
	[unroll] for (int i = 0; i < 4; ++i)
	{
		float to = 30.0f * (exp2(i + 1.0f) - 1.0f);
		depth += xrn_cloud_density(P + to_sun * (0.5f * (before + to)), i < 2) * (to - before);
		before = to;
	}
	return depth * XRN_CLOUD_THICK;
}

float xrn_cloud_hg(float c, float g) { return 0.0795775f * (1.0f - g * g) / pow(max(1.0f + g * g - 2.0f * g * c, 1e-4f), 1.5f); }

// share of the sunlight a drop sends to the eye after the way through the cloud: silver rim against the sun, soft body
float xrn_cloud_scatter(float depth, float cos_t)
{
	float sum = 0.0f, a = 1.0f, b = 1.0f, c = 1.0f;
	[unroll] for (int i = 0; i < 3; ++i)
	{
		sum += a * exp(-depth * b) * lerp(xrn_cloud_hg(cos_t, 0.8f * c), xrn_cloud_hg(cos_t, -0.3f * c), 0.3f);
		a *= 0.5f;
		b *= 0.22f;
		c *= 0.5f;
	}
	return sum;
}

// distance to a height over the round earth
float xrn_cloud_reach(float up, float height)
{
	float r = XRN_CLOUD_EARTH, b = r * up;
	return -b + sqrt(b * b + 2.0f * r * height + height * height);
}
#endif
