// xrn_real_sky.vs: X-Ray Native Realistic: the sky box for xrn_real_sky.ps, and how bright a sky the weather wants
#include "common.h"
#define smp_rtlinear smp_linear // the engine binds a name in one stage only, the pixel shader has the other
#include "xrn_night_sky.h"
#include "xrn_atmosphere.h"
#include "xrn_cloud.h"

struct vi { float4 p : POSITION; float4 c : COLOR0; float3 tc0 : TEXCOORD0; float3 tc1 : TEXCOORD1; };
struct v2p { float3 dir : TEXCOORD0; nointerpolation float2 power : TEXCOORD1; float4 hpos : SV_Position; };

v2p main(vi v)
{
	v2p o;
	o.dir = mul((float3x3)m_W, v.p.xyz);
	o.hpos = mul(m_WVP, float4(v.p.xyz * 2000.0f, 1.0f));
	o.hpos.z = o.hpos.w;
	const float3 lum = float3(0.2126f, 0.7152f, 0.0722f);
	float3 to_sun = -normalize(L_sun_dir_w);
	// means over the upper half, away from the sun itself
	float3 ours = 0.0f, theirs = 0.0f;
	[unroll] for (int i = 0; i < 4; ++i)
	{
		float a = 1.5708f * i + 0.8f;
		float3 d = normalize(float3(cos(a), 0.9f, sin(a)));
		ours += 0.25f * min(xrn_clear_sky(d, to_sun), 0.2f);
		theirs += 0.25f * SRGBToLinear(xrn_sky_box(d, 5.0f) * v.c.rgb * 1.7f);
	}
	// clouds are brighter than the blue between them, a shut grey sky about as bright as a clear one
	float clouds = 0.05f * smoothstep(-0.06f, 0.3f, to_sun.y) * (1.0f - 0.6f * xrn_cloud_sky.x);
	float mean = lerp(dot(ours, lum), max(clouds, 0.004f), 0.7f * saturate(xrn_cloud_sky.x));
	o.power = float2(dot(theirs, lum) / max(mean, 1e-4f), 0.0f);
	return o;
}
