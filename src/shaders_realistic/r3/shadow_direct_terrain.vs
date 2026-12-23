// shadow_direct_terrain.vs: X-Ray Native Realistic: the ground in the shadow maps, as deep as its relief goes
// (XRN_GROUND_RELIEF, xrn_terrain.h): else the hollows between the stones would lie in a shadow of their own
#include "common.h"

v2p_shadow_direct main(float4 P : POSITION)
{
	v2p_shadow_direct O;
	P.y -= 0.02f;
	O.hpos = mul(m_WVP, P);
	return O;
}
FXVS;
