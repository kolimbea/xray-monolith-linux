// xrn_plant.h: X-Ray Native Realistic: vertices of grass, bushes and trees: wind (screenspace_wind.h) and people who walk
// through them. The structures are those of the installed common.h, the constants the engine's.
#ifndef XRN_PLANT_H
#define XRN_PLANT_H
#ifndef XRN_GBUFFER_VELOCITY
#define XRN_GBUFFER_VELOCITY 0
#endif
#include "common.h"
#if XRN_GBUFFER_VELOCITY
#include "screenspace_mvectors.h"
#endif
#include "screenspace_wind.h"

uniform float4 ssfx_floravariation; // y, w: how large the patches of one shade are

#ifdef SSFX_INT_GRASS
// Those who bend plants: xyz the place, w the radius (0: a thing that stands, benders_setup has its radius and strength).
// 16 on: xyz the direction it pushes (y under -1: all around), w the strength.
float4 benders_pos[32];
float4 benders_prevpos[32];
float4 benders_setup; // x radius, y strength to the side, z down
#define XRN_BENDERS SSFX_INT_GRASS
#else
#define XRN_BENDERS 0
#endif

#if XRN_BENDERS > 0
// P: a point of the plant, H over its root
float3 xrn_push(float3 P, float H, float4 who, float4 how)
{
	bool stands = who.w <= 0.0f;
	float radius = max(stands ? benders_setup.x : who.w, 0.01f);
	float2 strength = stands ? how.ww * benders_setup.yz : how.ww;
	float3 away = P - who.xyz;
	float near = saturate(1.0f - length(away.xz) / radius);
	near = near * near * (3.0f - 2.0f * near) * saturate(1.0f - abs(away.y) / (stands ? 2.0f : radius));
	[branch] if (near <= 0.0f)
		return 0.0f;
	float2 side = away.xz / max(length(away.xz), 0.02f);
	if (how.y >= -1.0f)
		near *= saturate(dot(side, how.xz) * 5.0f);
	float bend = min(near * strength.x, 0.95f); // sine of the angle
	return float3(side.x * bend, -(1.0f - sqrt(1.0f - bend * bend)) - 0.3f * near * strength.y, side.y * bend) * H;
}
#endif

float3 xrn_walkers(float3 P, float H, bool prev)
{
	float3 off = 0.0f;
#if XRN_BENDERS > 0
	[loop] for (int i = 0; i <= XRN_BENDERS; ++i)
		off += prev ? xrn_push(P, H, benders_prevpos[i], benders_prevpos[i + 16]) : xrn_push(P, H, benders_pos[i], benders_pos[i + 16]);
	off.y = max(off.y, -0.9f * H);
#endif
	return off;
}

float xrn_plant_shade(float2 p) { return xrn_wind_hash(floor(p)); }

float3x3 xrn_columns(float3 T, float3 B, float3 N)
{
	return float3x3(T.x, B.x, N.x, T.y, B.y, N.y, T.z, B.z, N.z);
}
#endif
