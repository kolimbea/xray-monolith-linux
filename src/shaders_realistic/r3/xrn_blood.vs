// xrn_blood.vs: X-Ray Native Realistic: blood on walls and ground (xrRender/dxWallMarkArray.cpp)
#include "common.h"

struct vi { float4 p : POSITION; float4 c : COLOR0; float2 tc : TEXCOORD0; };
struct v2p { float2 tc : TEXCOORD0; float age : TEXCOORD1; float4 hpos : SV_Position; };

#if XRN_GBUFFER_VELOCITY // the scene's vertices are jittered, so the marks have to be too
#define ssfx_jitter_xy ssfx_jitter.xy
#else
#define ssfx_jitter_xy 0.0f
#endif

v2p main(vi v)
{
	v2p o;
	o.tc = v.tc;
	o.age = v.c.a; // 0 new .. 1 gone (WallmarksEngine)
	o.hpos = mul(m_VP, float4(v.p.xyz, 1.0f));
	o.hpos.xy += ssfx_jitter_xy * o.hpos.w;
	return o;
}
