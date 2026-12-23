// ssfx_sky_mv.vs: X-Ray Native Realistic: motion of the sky, for smoothing and upscaling (ssfx_sky_mv.ps)
// some installed sets declare it in common.h, some do not
#define m_wvp_prev xrn_installed_wvp_prev
#include "common.h"
#undef m_wvp_prev
uniform float4x4 m_wvp_prev;

struct xrn_sky_motion
{
	float4 now : TEXCOORD0;
	float4 before : TEXCOORD1;
	float4 hpos : SV_Position;
};

xrn_sky_motion main(float4 P : POSITION)
{
	xrn_sky_motion O;
	float4 far = float4(P.xyz * 2000.0f, 1.0f); // far enough for the steps of the player not to show
	O.now = mul(m_WVP, far);
	O.before = mul(m_wvp_prev, far);
	O.hpos = O.now.xyww;
	return O;
}
