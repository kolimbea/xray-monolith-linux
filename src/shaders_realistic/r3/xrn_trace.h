// xrn_trace.h: X-Ray Native Realistic: a ray through the depth of the frame, for reflections and contact shadows.
// The ray is walked in equal steps on the screen, with depth interpolated as 1/z, so no step is wasted on pixels already
// seen (M. McGuire, M. Mara, "Efficient GPU screen-space ray tracing", 2014).
#ifndef XRN_TRACE_H
#define XRN_TRACE_H
#include "xrn_noise.h"

// one sample of the G-buffer, with and without MSAA
#ifdef USE_MSAA
#define XRN_LOAD(t, p) t.Load(int2(p), 0)
#else
#define XRN_LOAD(t, p) t.Load(int3(p, 0))
#endif

float3 xrn_view_pos(float2 pix, float z)
{
	return float3(z * (pix * pos_decompression_params.zw - pos_decompression_params.xy), z);
}

float2 xrn_view_pixel(float3 P) { return (P.xy / P.z + pos_decompression_params.xy) / pos_decompression_params.zw; }

// Where a point was in the last frame, in pixels of the picture 0..1. Mod sets without motion vectors leave the
// camera's motion only. m_previous: view space now -> clip space of the last frame.
#ifndef XRN_GBUFFER_VELOCITY
#define XRN_GBUFFER_VELOCITY 0
#endif
float2 xrn_uv_before(float2 uv, float2 motion, float4 clip_before)
{
#if XRN_GBUFFER_VELOCITY
	return uv - motion;
#else
	return clip_before.w > 0.01f ? clip_before.xy / clip_before.w * float2(0.5f, -0.5f) + 0.5f : -1.0f;
#endif
}

float xrn_trace_noise(float2 pix) { return xrn_noise2(pix).x; }

struct xrn_ray
{
	float2 a, b;  // pixels
	float ka, kb; // 1 / depth
	float len;    // pixels
};

// false: the ray does not cross a pixel on the screen
bool xrn_ray_begin(float3 P, float3 dir, float reach, out xrn_ray r)
{
	const float near = 0.05f;
	if (P.z + dir.z * reach < near)
		reach = (near - P.z) / min(dir.z, -1e-5f);
	float3 E = P + dir * reach;
	r.a = xrn_view_pixel(P);
	r.b = xrn_view_pixel(E);
	r.ka = 1.0f / P.z;
	r.kb = 1.0f / max(E.z, near);
	// cut at the edge of the picture
	float2 d = r.b - r.a;
	float2 room = float2(d.x > 0.0f ? screen_res.x - 0.5f - r.a.x : r.a.x - 0.5f, d.y > 0.0f ? screen_res.y - 0.5f - r.a.y : r.a.y - 0.5f);
	float cut = saturate(min(room.x / max(abs(d.x), 1e-3f), room.y / max(abs(d.y), 1e-3f)));
	r.b = r.a + d * cut;
	r.kb = lerp(r.ka, r.kb, cut);
	r.len = length(r.b - r.a);
	return reach > 0.0f && r.len >= 1.0f;
}

float2 xrn_ray_pixel(xrn_ray r, float t) { return lerp(r.a, r.b, t); }
float xrn_ray_depth(xrn_ray r, float t) { return 1.0f / lerp(r.ka, r.kb, t); }
#endif
