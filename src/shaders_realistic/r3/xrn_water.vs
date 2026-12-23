// X-Ray Native Realistic: the surface of lakes, marshes and puddles of the levels (xrn_water.ps)
#include "common.h"

struct vi { float4 P : POSITION; float4 N : NORMAL; };
struct v2p { float4 pos : TEXCOORD0; float4 hpos : SV_Position; }; // xyz world, w: share of the sky the level says it sees

#if XRN_GBUFFER_VELOCITY // the scene's vertices are jittered (constant of the installed common.h), so the water has to be too
#define ssfx_jitter_xy ssfx_jitter.xy
#else
#define ssfx_jitter_xy 0.0f
#endif

v2p main(vi v)
{
	v2p o;
	o.pos = float4(v.P.xyz, unpack_D3DCOLOR(v.N).w);
	o.hpos = mul(m_VP, float4(v.P.xyz, 1.0f));
	o.hpos.xy += ssfx_jitter_xy * o.hpos.w;
	return o;
}
