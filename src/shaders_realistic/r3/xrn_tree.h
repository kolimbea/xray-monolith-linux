// xrn_tree.h: X-Ray Native Realistic: trees, bushes and other things a level repeats (xrn_plant.h). The variant files set:
//   XRN_STILL   does not move          XRN_BRANCH  leaves and thin branches, else a trunk
//   XRN_ROUND   light falls on the crown as on a round thing (leaf cards have no normal of their own worth the name)
//   XRN_PLAIN   no normal map (v2p_flat)
#include "xrn_plant.h"

uniform float3x4 m_xform;
uniform float3x4 m_xform_v;
uniform float4 consts; // xy: texture scale
uniform float4 c_scale, c_bias;
uniform float2 c_sun;

float3 xrn_tree_moved(float3 P, float H, float along, bool prev)
{
#if defined(XRN_STILL) || defined(USE_TREEWAVE)
	return P;
#elif defined(XRN_BRANCH)
	P += ssfx_wind_tree_branches(P, H, along, ssfx_wind_setup(), prev);
	return P + xrn_walkers(P, clamp(H, 0.0f, 2.0f), prev);
#else
	float2 off = ssfx_wind_tree_trunk(P, H, ssfx_wind_setup(), prev).xy;
	return P + float3(off.x, 0.0f, off.y);
#endif
}

#ifdef XRN_PLAIN
v2p_flat main(v_tree I)
{
	v2p_flat O = (v2p_flat)0;
#else
v2p_bumped main(v_tree I)
{
	v2p_bumped O = (v2p_bumped)0;
#endif
	I.Nh = unpack_D3DCOLOR(I.Nh);
	I.T = unpack_D3DCOLOR(I.T);
	I.B = unpack_D3DCOLOR(I.B);
	float2 tc = (I.tc * consts).xy;
	float3 P = mul(m_xform, I.P);
	float H = P.y - m_xform._24;
	float4 now = float4(xrn_tree_moved(P, H, tc.y, false), 1.0f);

	float hemi = I.Nh.w * c_scale.w + c_bias.w;
#ifdef XRN_BRANCH
	hemi = clamp(hemi, 0.3f, 1.0f); // baked with leaves as solid boards, far too dark inside a crown
#endif
	O.tcdh = float4(tc.xyyy);
	O.hpos = mul(m_VP, now);
	O.position = float4(mul(m_V, now), hemi);

#ifdef XRN_PLAIN
#ifdef XRN_ROUND
	O.N = normalize(mul((float3x3)m_xform_v, I.P.xyz + float3(0.0f, 1e-4f, 0.0f)));
#else
	O.N = normalize(mul((float3x3)m_xform_v, unpack_bx2(I.Nh)));
#endif
#else
#ifdef XRN_ROUND
	float3 N = normalize(I.P.xyz + float3(0.0f, 1e-4f, 0.0f));
	float3 T = normalize(cross(N, abs(N.z) > 0.99f ? float3(0.0f, 1.0f, 0.0f) : float3(0.0f, 0.0f, 1.0f)));
	float3x3 X = mul((float3x3)m_xform_v, xrn_columns(T, normalize(cross(N, T)), N));
#else
	float3x3 X = mul((float3x3)m_xform_v, xrn_columns(unpack_bx4(I.T), unpack_bx4(I.B), unpack_bx4(I.Nh)));
#endif
	O.M1 = X[0];
	O.M2 = X[1];
	O.M3 = X[2];
#endif

#if XRN_GBUFFER_VELOCITY
	O.vel_curr = O.hpos;
	O.vel_prev = mul(m_vp_prev, float4(xrn_tree_moved(P, H, tc.y, true), 1.0f));
#ifndef XRN_PLAIN
	O.sss_extra = float4(0.0f, 0.0f, xrn_plant_shade(float2(m_xform._14, m_xform._34) * ssfx_floravariation.w), H);
#endif
	O.hpos.xy = ssfx_taa_jitter(O.hpos);
#endif
#if defined(USE_R2_STATIC_SUN) && !defined(USE_LM_HEMI)
	O.tcdh.w = I.Nh.w * c_sun.x + c_sun.y;
#endif
#ifdef USE_TDETAIL
	O.tcdbump = O.tcdh * dt_params;
#endif
	return O;
}
FXVS;
