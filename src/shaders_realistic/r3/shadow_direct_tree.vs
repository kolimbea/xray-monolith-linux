// shadow_direct_tree.vs: X-Ray Native Realistic: shadows of trees move with the trees (xrn_plant.h)
#include "xrn_plant.h"

uniform float3x4 m_xform;
uniform float4 consts;

#ifdef USE_AREF // leaves
v2p_shadow_direct_aref main(v_shadow_direct_aref I)
{
	v2p_shadow_direct_aref O;
	O.tc0 = (I.tc * consts).xy;
#else
v2p_shadow_direct main(v_shadow_direct I)
{
	v2p_shadow_direct O;
#endif
	float3 P = mul(m_xform, I.P);
#ifndef USE_TREEWAVE
	float H = P.y - m_xform._24;
#ifdef USE_AREF
	P += ssfx_wind_tree_branches(P, H, O.tc0.y, ssfx_wind_setup(), false);
#else
	float2 off = ssfx_wind_tree_trunk(P, H, ssfx_wind_setup(), false).xy;
	P.xz += off;
#endif
#endif
	O.hpos = mul(m_VP, float4(P, 1.0f));
	return O;
}
FXVS;
