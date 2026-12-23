// X-Ray Native Realistic: the moon (xrRender/dxEnvironmentRender.cpp): a square around it, 8 of its radii to each side
#include "common.h"

struct vi { float4 p : POSITION; float4 c : COLOR0; float2 tc : TEXCOORD0; };
struct v2p { float3 at : TEXCOORD0; float3 dir : TEXCOORD1; float4 hpos : SV_Position; };

v2p main(vi v)
{
	v2p o;
	o.at = float3((v.tc * 2.0f - 1.0f) * 8.0f, v.c.a);
	o.dir = v.p.xyz - eye_position;
	o.hpos = mul(m_VP, float4(v.p.xyz, 1.0f));
	o.hpos.z = o.hpos.w;
	return o;
}
