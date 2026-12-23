// screenspace_fog.h: X-Ray Native Realistic fog behind the names the Screen Space Shaders fog header offers, so
// every shader that fogs with it (combine, water, glass, forward geometry) gets the same fog (xrn_fog.h).
// Interface only taken from the mod (names, parameters, meaning); the implementation is ours.
#ifndef XRN_SCREENSPACE_FOG_H
#define XRN_SCREENSPACE_FOG_H
uniform float4 ssfx_fog; // set by the mod's scripts; height and density are ours here
// not with Atmospherics: its combine declares the sky cubes itself (and fogs with its own sky-matched fog)
#if defined(XRN_COMBINE) && !defined(SSFX_READY) && !defined(ATMOS_SHARED_H)
#include "screenspace_common.h" // sky_s0/sky_s1 for the fog's sky hue
#endif
#include "xrn_fog.h"

// combine_1: fogs color, returns the fog amount
float SSFX_HEIGHT_FOG(float3 P, float World_Py, inout float3 color)
{
	return xrn_height_fog(P, World_Py, color, 1.0);
}

// forward geometry: Fog is the weather's linear fog of the vertex; returns the transmittance
float SSFX_FOGGING(float Fog, float World_Py)
{
	const float dist = (Fog - fog_params.x) / max(fog_params.w, 1e-6); // back to a distance
	return Fog >= 1.0 ? 0.0 : xrn_fog_transmittance(max(dist, 0.0), World_Py);
}

// view-space position -> fog amount
float SSFX_CALC_FOG(float3 P)
{
	const float3 WorldP = mul(m_inv_V, float4(P.xyz, 1)).xyz;
	return 1.0 - xrn_fog_transmittance(length(P.xyz), WorldP.y);
}
#endif
