// effects_rain.vs: X-Ray Native Realistic: rain drops and their splashes (effects_rain.ps, effects_rain_splash.ps)
#include "common.h"

struct xrn_drop
{
	float2 uv : TEXCOORD0;
	float strength : TEXCOORD1; // how hard it rains
	float4 hpos : SV_Position;
};

xrn_drop main(v_TL I)
{
	xrn_drop O;
	O.hpos = mul(m_VP, I.P);
	O.uv = I.Tex0;
	O.strength = I.Color.a;
	return O;
}
