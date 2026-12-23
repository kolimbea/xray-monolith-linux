// X-Ray Native Realistic: mist in the hollows of the ground (engine: mist_map in r4_rendertarget_xrn_passes.cpp). Needs
// xrn_air.h.
#ifndef XRN_MIST_H
#define XRN_MIST_H
uniform float4 xrn_mist_area; // xy: world x, z of the map's corner, zw: 1 / its size
Texture2D s_xrn_mist;         // x: height of the ground, y: height the mist fills hollows to, z: 1 under roofs and crowns

float xrn_mist_hash(float2 p) { return frac(sin(dot(p, float2(127.1f, 311.7f))) * 43758.5453f); }
float xrn_mist_noise(float2 p)
{
	float2 i = floor(p), f = frac(p);
	f = f * f * (3.0f - 2.0f * f);
	return lerp(lerp(xrn_mist_hash(i), xrn_mist_hash(i + float2(1, 0)), f.x),
	            lerp(xrn_mist_hash(i + float2(0, 1)), xrn_mist_hash(i + float2(1, 1)), f.x), f.y);
}

// extinction of the mist at a point of the world, per metre
float xrn_mist(float3 Pw)
{
	float2 uv = (Pw.xz - xrn_mist_area.xy) * xrn_mist_area.zw;
	if (any(uv < 0.0f) || any(uv > 1.0f))
		return 0.0f;
	float3 m = s_xrn_mist.SampleLevel(smp_rtlinear, uv, 0).xyz;
	float over = Pw.y - m.x; // cellars and tunnels lie under the ground: no mist there
	float hollow = saturate((m.y - Pw.y) / 2.5f);
	float ground = 0.4f * saturate(1.0f - over / 1.7f);
	float2 q = Pw.xz - xrn_air_weather.zw;
	float banks = 0.65f * xrn_mist_noise(q / 23.0f) + 0.35f * xrn_mist_noise(q / 7.0f + 5.3f);
	return XRN_AIR_MIST * xrn_air_weather.y * (hollow + ground) * smoothstep(-2.0f, -1.0f, over) * (1.0f - 0.8f * m.z)
	       * smoothstep(0.15f, 0.75f, banks);
}
#endif
