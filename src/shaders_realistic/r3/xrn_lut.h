// xrn_lut.h: X-Ray Native Realistic: the player's colour table (console ssfx_lut), the layout the installed tables have:
// cells of 64x64 (red across, green down) in a row by blue, tables one under another.
#ifndef XRN_LUT_H
#define XRN_LUT_H

uniform float4 ssfx_lut; // x strength, y table, z table to fade to, w how far

float3 xrn_lut_table(float3 c, float table, float2 size)
{
	const float n = size.x / 64.0f; // cells in a row
	float3 p = c * float3(63.0f, 63.0f, n - 1.0f);
	float cell = min(floor(p.z), n - 2.0f);
	float2 uv = (float2(cell * 64.0f, table * 64.0f) + p.xy + 0.5f) / size;
	return lerp(s_lut_atlas.SampleLevel(smp_rtlinear, uv, 0).rgb,
	            s_lut_atlas.SampleLevel(smp_rtlinear, uv + float2(64.0f / size.x, 0.0f), 0).rgb, p.z - cell);
}

float3 xrn_lut(float3 c)
{
	[branch] if (ssfx_lut.x <= 0.0f)
		return c;
	float2 size;
	s_lut_atlas.GetDimensions(size.x, size.y);
	[branch] if (size.x < 128.0f || size.y < 64.0f) // no table installed
		return c;
	float3 t = xrn_lut_table(c, ssfx_lut.y, size);
	[branch] if (ssfx_lut.w > 0.0f)
		t = lerp(t, xrn_lut_table(c, ssfx_lut.z, size), ssfx_lut.w);
	return lerp(c, t, ssfx_lut.x);
}
#endif
