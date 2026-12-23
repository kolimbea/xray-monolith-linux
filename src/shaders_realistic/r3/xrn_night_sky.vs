// X-Ray Native Realistic: the sky box turned with the stars (xrRender/dxEnvironmentRender.cpp)
#include "common.h"

struct vi { float4 p : POSITION; float4 c : COLOR0; float3 tc0 : TEXCOORD0; float3 tc1 : TEXCOORD1; };
struct v2p { float3 star_dir : TEXCOORD0; float3 dir : TEXCOORD1; float4 hpos : SV_Position; };

v2p main(vi v)
{
	v2p o;
	o.star_dir = v.p.xyz;
	o.dir = mul((float3x3)m_W, v.p.xyz);
	o.hpos = mul(m_WVP, float4(v.p.xyz * 2000.0f, 1.0f));
	o.hpos.z = o.hpos.w;
	return o;
}
