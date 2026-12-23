// xrn_probes.h: X-Ray Native Realistic: light that comes back from walls, floors and ground all around, on the screen or
// not (engine: r4_rendertarget_xrn_probes.cpp). Two grids of points move with the eye. Each point holds how much of the
// sun and of the sky comes back to it, the light of the lamps, where most of it comes from, how far things are around it
// and which part of the sky it sees; directions as first-order spherical harmonics.
//  - points behind a wall do not count: Z. Majercik et al., "Dynamic diffuse global illumination with ray-traced
//    irradiance fields", 2019
//  - light on a surface from first-order harmonics without negative light: G. Hazel, "Converting SH radiance to
//    irradiance", 2017
#ifndef XRN_PROBES_H
#define XRN_PROBES_H
#include "xrn_light.h"
#include "xrn_sky.h"

uniform float4 xrn_probe_on;      // x: 1 there are probes
uniform float4 xrn_probe_grid[2]; // xyz: first point (in steps), w: step in metres
Texture3D<float4> s_xrn_probes;

#define XRN_PROBE_SIZE int3(24, 12, 24)

float4 xrn_probe_load(int grid, int3 slot, int layer)
{
	return s_xrn_probes.Load(int4(slot.x, slot.y + layer * XRN_PROBE_SIZE.y, slot.z + grid * XRN_PROBE_SIZE.z, 0));
}

int3 xrn_probe_slot(int3 p) { return ((p % XRN_PROBE_SIZE) + XRN_PROBE_SIZE) % XRN_PROBE_SIZE; }

struct xrn_probe
{
	float2 back; // of the sun, of the sky
	float3 lamps;
	float warm;
	float3 dir;
	float sky;
	float3 sky_dir;
	float sure; // 0: outside the grids or nothing near
};

// P, N: world
xrn_probe xrn_probe_grid_at(int grid, float3 P, float3 N, bool mirror)
{
	xrn_probe r = (xrn_probe)0;
	float s = xrn_probe_grid[grid].w;
	float3 at = P + N * (0.25f * s); // off the wall: the points behind it are out of the way
	float3 p = at / s - xrn_probe_grid[grid].xyz;
	float3 rim = min(p, float3(XRN_PROBE_SIZE - 1) - p);
	float inside = saturate(min(rim.x, min(rim.y, rim.z)));
	[branch] if (inside <= 0.0f)
		return r;
	int3 base = int3(floor(p));
	float3 f = p - base;
	float sum = 0.0f;
	[loop] for (int i = 0; i < 8; ++i)
	{
		int3 o = int3(i & 1, (i >> 1) & 1, i >> 2);
		int3 slot = xrn_probe_slot(base + o + int3(xrn_probe_grid[grid].xyz));
		float4 a = xrn_probe_load(grid, slot, 0);
		[branch] if (a.w <= 0.0f)
			continue;
		float3 w3 = lerp(1.0f - f, f, float3(o));
		float w = w3.x * w3.y * w3.z + 1e-4f;
		float3 d = P + N * 0.05f - (float3(base + o) + xrn_probe_grid[grid].xyz) * s;
		float len = max(length(d), 1e-3f);
		d /= len;
		// a point behind the surface sees the other side of the wall
		float facing = saturate(0.5f - 0.5f * dot(d, N));
		w *= facing * facing + 0.05f;
		// how far things are from the point this way: nearer than the surface = a wall between them
		float reach = a.w + 3.0f * dot(xrn_probe_load(grid, slot, 3).xyz, d);
		w *= max(saturate((reach * 1.25f + 0.2f * s - len) / (0.3f * s)), 0.02f);
		float4 b = xrn_probe_load(grid, slot, 1), c = xrn_probe_load(grid, slot, 2);
		r.back += a.xy * w;
		r.sky += a.z * w;
		r.lamps += b.rgb * w;
		r.warm += b.a * w;
		r.dir += c.xyz * w;
		if (mirror)
			r.sky_dir += xrn_probe_load(grid, slot, 4).xyz * w;
		sum += w;
	}
	[branch] if (sum < 1e-5f)
		return r;
	float k = 1.0f / sum;
	r.back *= k;
	r.sky *= k;
	r.lamps *= k;
	r.warm *= k;
	r.dir *= k;
	r.sky_dir *= k;
	r.sure = inside * saturate(sum * 40.0f);
	return r;
}

xrn_probe xrn_probe_at(float3 P, float3 N, bool mirror)
{
	xrn_probe a = xrn_probe_grid_at(0, P, N, mirror);
	[branch] if (a.sure >= 1.0f)
		return a;
	xrn_probe b = xrn_probe_grid_at(1, P, N, mirror);
	// a grid that knows nothing here must not darken the other
	float all_sure = a.sure + (1.0f - a.sure) * b.sure;
	float t = a.sure / max(all_sure, 1e-4f);
	a.back = lerp(b.back, a.back, t);
	a.lamps = lerp(b.lamps, a.lamps, t);
	a.warm = lerp(b.warm, a.warm, t);
	a.dir = lerp(b.dir, a.dir, t);
	a.sky = lerp(b.sky, a.sky, t);
	a.sky_dir = lerp(b.sky_dir, a.sky_dir, t);
	a.sure = all_sure;
	return a;
}

float3 xrn_probe_light(xrn_probe p)
{
	// open flat ground: the sun without its height (the points know which walls it reaches) and the whole sky
	float3 sun = xrn_light_color(L_sun_color.rgb) * (xrn_moonlight() * xrn_sun_direct());
	float3 clouds = xrn_sun_on_ground() * (1.0f - xrn_sun_direct());
	float3 sky = xrn_env_light(xrn_sky(float3(0.0f, 1.0f, 0.0f), XRN_ENV_MIPS), XRN_SKY_OPEN) - SRGBToLinear(L_ambient.rgb) + clouds;
	return (sun * p.back.x + sky * p.back.y) * float3(1.0f + p.warm, 1.0f, 1.0f - p.warm) + p.lamps;
}

// light that falls on a surface (irradiance / pi), without the direct light of the sky; a: how sure it is
float4 xrn_probe_diffuse(float3 P, float3 N)
{
	xrn_probe p = xrn_probe_at(P, N, false);
	float len = min(length(p.dir), 0.99f);
	float q = 0.5f + 0.5f * dot(p.dir / max(len, 1e-4f), N);
	float a = (1.0f - len) / (1.0f + len), e = 1.0f + 2.0f * len;
	return float4(xrn_probe_light(p) * (a + (1.0f - a) * (e + 1.0f) * pow(q, e)), p.sure);
}

// what a mirror shows of the surroundings where the picture ends. rgb: walls and ground, a: share of the sky it sees
float4 xrn_probe_mirror(float3 P, float3 N, float3 R, out float sure)
{
	xrn_probe p = xrn_probe_at(P, N, true);
	sure = p.sure;
	float open = p.sky + 3.0f * dot(p.sky_dir, R);
	return float4(xrn_probe_light(p) * max(1.0f + 3.0f * dot(p.dir, R), 0.15f), smoothstep(0.2f, 0.8f, open));
}
#endif
