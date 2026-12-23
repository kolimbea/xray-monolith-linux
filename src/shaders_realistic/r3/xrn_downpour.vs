// xrn_downpour.vs: X-Ray Native Realistic: what is the same for the whole picture of xrn_downpour.ps
#define XRN_COMBINE
#include "common.h"
#include "lmodel.h"
#include "xrn_probes.h"
#include "xrn_rain.h"
#include "xrn_tonemap.h"
#include "xrn_rain_air.h"

struct v2p_downpour
{
	float4 hpos : SV_Position;
	float2 tc0 : TEXCOORD0;
	nointerpolation float3 air : TEXCOORD1;  // the grey of far rain
	nointerpolation float3 drop : TEXCOORD2; // a drop before a dark wall
	nointerpolation float3 turn : TEXCOORD3; // gusts bend the walls of rain
};

v2p_downpour main(v2p_screen I)
{
	v2p_downpour O;
	O.hpos = float4(I.HPos.x * screen_res.z * 2.0f - 1.0f, 1.0f - I.HPos.y * screen_res.w * 2.0f, I.HPos.zw);
	O.tc0 = I.tc0.xy;

	xrn_rain_light(O.air, O.drop);
	[unroll] for (int i = 0; i < 3; ++i)
		O.turn[i] = (xrn_noise21(float2(i * 7.3f + 0.5f, timers.x * 0.35f)) - 0.5f) * 0.12f;
	return O;
}
