// X-Ray Native Realistic: the stars of the Bright Star Catalogue (xrRender/dxEnvironmentRender.cpp), a small quad each
#include "common.h"
#include "xrn_night_sky.h"

struct vi { float4 p : POSITION; float4 c : COLOR0; float2 corner : TEXCOORD0; };
struct v2p { float3 light : COLOR0; float3 at : TEXCOORD0; float4 hpos : SV_Position; };

v2p main(vi v)
{
	v2p o;
	float3 dir = normalize(mul((float3x3)m_W, v.p.xyz));
	float mag = v.c.a * 255.0f / 30.0f - 2.0f;
	float air = xrn_air_mass(dir.y);
	mag += 0.22f * (air - 1.0f); // low stars are dimmer and redder
	// a screen has some 1:300 between black and white, the stars 1:1000: the eye's own compression of brightness
	float bright = 1.1f * exp2(-0.5f * max(mag - 1.5f, -2.0f));
	// the air makes them twinkle, the more the lower they stand
	float phase = dot(v.p.xyz, float3(913.0f, 571.0f, 739.0f));
	float twinkle = sin(timers.x * 23.0f + phase) * sin(timers.x * 14.3f + phase * 1.7f);
	bright *= 1.0f + twinkle * min(0.07f * air, 0.4f);
	bright *= dir.y > 0.0f ? xrn_sky_gap(dir) : 0.0f;

	// colour shows only in the brighter ones, the rods of the eye see the others white
	float3 tint = lerp(float3(0.92f, 0.96f, 1.0f), v.c.rgb, 0.65f * saturate((3.5f - mag) / 2.5f));
	tint *= lerp(1.0f, float3(1.0f, 0.85f, 0.65f), saturate((air - 2.0f) / 10.0f));
	o.light = bright * tint;

	float scale = max(screen_res.y / 1080.0f, 1.0f); // never smaller than a pixel: it would flicker
	float sigma = (0.68f + 0.62f * saturate((3.0f - mag) / 4.0f)) * scale;
	float reach = sigma * 3.0f + 0.5f;
	o.at = float3(v.corner * reach, 0.5f / (sigma * sigma));
	o.hpos = mul(m_WVP, float4(v.p.xyz * 2000.0f, 1.0f));
	o.hpos.xy += v.corner * reach * 2.0f * screen_res.zw * o.hpos.w;
	o.hpos.z = o.hpos.w;
	if (bright < 0.004f || (xrn_moon_at.w > 0.0f && length(dir - xrn_moon_at.xyz) < 0.0052f)) // none in front of the moon
		o.hpos = float4(2.0f, 2.0f, 2.0f, 1.0f); // nothing to draw
	return o;
}
