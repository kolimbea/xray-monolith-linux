// xrn_tonemap.h: X-Ray Native Realistic tone mapping (replaces the shader mods' tonemap() in combine_1).
// AgX: T. Sobotka, "AgX" picture formation (2022); 6th order sigmoid fit and matrices after B. Wrensch,
// "Minimal AgX implementation" (2023, public). Input: the mods' gamma-encoded radiance and the engine's exposure
// scale (adaptation), the same pair their tonemap() takes; output: display sRGB, as the mods' low target holds.
#ifndef XRN_TONEMAP_H
#define XRN_TONEMAP_H

// the exposure our curve needs to put the engine's adapted mid grey where the mods' curve put it
#define XRN_EXPOSURE 0.5
#define XRN_AGX_POWER 0.96
#define XRN_AGX_SAT 1.1

static const float3x3 xrn_agx_inset = float3x3(
	0.842479062253094, 0.0423282422610123, 0.0423756549057051,
	0.0784335999999992, 0.878468636469772, 0.0784336,
	0.0792237451477643, 0.0791661274605434, 0.879142973793104);
static const float3x3 xrn_agx_outset = float3x3(
	1.19687900512017, -0.0528968517574562, -0.0529716355144438,
	-0.0980208811401368, 1.15190312990417, -0.0980434501171241,
	-0.0990297440797205, -0.0989611768448433, 1.15107367264116);

float3 xrn_agx(float3 lin)
{
	const float min_ev = -12.47393, max_ev = 4.026069;
	float3 x = mul(max(lin, 0.0), xrn_agx_inset);
	x = clamp((log2(max(x, 1e-10)) - min_ev) / (max_ev - min_ev), 0.0, 1.0);
	const float3 x2 = x * x, x4 = x2 * x2;
	x = 15.5 * x4 * x2 - 40.14 * x4 * x + 31.96 * x4 - 6.868 * x2 * x + 0.4298 * x2 + 0.1191 * x - 0.00232;
	// look (ASC CDL in AgX space): Blender's "Punchy", contrast and colour the base curve leaves out
	const float luma = dot(x, float3(0.2126, 0.7152, 0.0722));
	x = pow(max(x, 0.0), XRN_AGX_POWER);
	x = luma + XRN_AGX_SAT * (x - luma);
	x = mul(x, xrn_agx_outset);
	return pow(max(x, 0.0), 2.2); // linear display light
}

// linear light -> linear display light. The curve runs on each channel by itself, and where it is steep, below the mid
// tones, it pulls the channels apart: skin, rust and red paint in the shade came out twice as colourful as they are.
// There the colour stays that of the scene and only the brightness is the curve's; toward the lights the curve's own
// way to white takes over
float3 xrn_curve(float3 lin)
{
	const float3 luma = float3(0.2126, 0.7152, 0.0722);
	const float3 c = xrn_agx(lin * XRN_EXPOSURE);
	const float y = dot(c, luma);
	return lerp(max(lin, 0.0) * (y / max(dot(lin, luma), 1e-6)), c, smoothstep(0.15, 0.6, y));
}

void xrn_tonemap(out float4 low, out float4 high, float3 rgb, float scale)
{
	const float3 lin = SRGBToLinear(rgb) * SRGBToLinear(scale);
	low = float4(LinearTosRGB(xrn_curve(lin)), 0);
	high = float4(LinearTosRGB(lin) / def_hdr, 0); // bloom source: unchanged convention
}

// the same for shader sets that pass linear colour and a linear scale (Atmospherics' combine: tonemap_linear)
void xrn_tonemap_linear(out float4 low, out float4 high, float3 rgb, float scale)
{
	const float3 lin = rgb * scale;
	low = float4(LinearTosRGB(xrn_curve(lin)), 0);
	high = float4(LinearTosRGB(lin) / def_hdr, 0);
}
#endif
