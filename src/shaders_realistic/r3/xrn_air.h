// X-Ray Native Realistic: light that the air scatters into the eye: sun beams under roofs, trees and in haze, mist that
// gathers in hollows on clear calm mornings and after rain.
// The air before the eye is a grid of 160x90 cells, 48 deep to 128 m, short near the eye; the slices lie side by side in
// one picture (B. Wronski, "Volumetric fog", SIGGRAPH 2014; S. Hillaire, "Physically based and unified volumetric
// rendering in Frostbite", 2015). Passes of the engine (r4_rendertarget_xrn_passes.cpp):
//  1. xrn_air_sun.ps, while the far sun cascade is in the shadow map: dust, fog and mist in each cell and the sun there
//  2. xrn_air_lamp.ps, for each torch and lamp while its shadow map is there: its light in the cells it reaches
//  3. xrn_air_steady.ps: steady over the frames
//  4. xrn_air_sum.cs: from the eye on, what is scattered up to each cell; smoke and fire look it up there (particle.ps)
//  5. xrn_air_resolve.ps, a quarter of the size: the sum before each surface
// Cells: r = sunlight scattered (times the sun's colour), g = share that mist hides; a second grid holds the light of the
// lamps, each in its colour. After 5 a = view depth of the surface (sky: XRN_AIR_SKY).
#ifndef XRN_AIR_H
#define XRN_AIR_H
uniform float4 xrn_air_size; // xy: size, zw: 1 / size
// x: dust per metre where the eye is (clear air 0.001, visibility of about 4 km; an old hall some 0.005), y: strength of
// the mist 0..1, zw: how far the wind has carried it, metres
uniform float4 xrn_air_weather;

#define XRN_AIR_SKY 500.0f    // metres
#define XRN_AIR_MIST 0.045f   // per metre: extinction of thick mist (visibility of about 90 m)
#define XRN_AIR_G 0.65f       // Henyey-Greenstein: haze scatters forward, beams show against the light

// share of light scattered by an angle, 1 = the same to all sides
float xrn_air_phase(float cos_t)
{
	return min((1.0f - XRN_AIR_G * XRN_AIR_G) / pow(max(1.0f + XRN_AIR_G * XRN_AIR_G - 2.0f * XRN_AIR_G * cos_t, 1e-4f), 1.5f), 6.0f);
}
float3 xrn_air_pos(float2 pix, float z)
{
	return float3(z * (pix * pos_decompression_params.zw - pos_decompression_params.xy), z);
}

#define XRN_VOL_SIZE float2(160.0f, 90.0f)
#define XRN_VOL_SLICES 48
#define XRN_VOL_ROW 8
#define XRN_VOL_NEAR 2.0317f
#define XRN_VOL_FAR 128.0f

// distance from the eye where a slice begins, and back
float xrn_vol_distance(float slice) { return XRN_VOL_NEAR * (exp2(slice / 8.0f) - 1.0f); }
float xrn_vol_slice(float dist) { return 8.0f * log2(dist / XRN_VOL_NEAR + 1.0f); }

// the cell a pixel of the picture stands for
void xrn_vol_cell(float2 hpos, out float2 cell, out int slice)
{
	int2 p = int2(hpos), tile = p / int2(XRN_VOL_SIZE);
	cell = float2(p - tile * int2(XRN_VOL_SIZE)) + 0.5f;
	slice = tile.x + tile.y * XRN_VOL_ROW;
}
// direction of a cell in view space, not normalized (z = 1)
float3 xrn_vol_ray(float2 cell) { return xrn_air_pos(cell / XRN_VOL_SIZE * screen_res.xy, 1.0f); }

float4 xrn_vol_fetch(Texture2D t, float2 uv, float slice)
{
	float2 tile = float2(fmod(slice, float(XRN_VOL_ROW)), floor(slice / XRN_VOL_ROW));
	float2 at = tile * XRN_VOL_SIZE + clamp(uv * XRN_VOL_SIZE, 0.5f, XRN_VOL_SIZE - 0.5f);
	return t.SampleLevel(smp_rtlinear, at / (XRN_VOL_SIZE * float2(XRN_VOL_ROW, XRN_VOL_SLICES / XRN_VOL_ROW)), 0);
}

// what the air holds between the eye and a distance; t: the summed grid
float3 xrn_vol_before(Texture2D t, float2 uv, float dist)
{
	float s = clamp(xrn_vol_slice(dist), 0.0f, XRN_VOL_SLICES - 0.001f);
	float i = floor(s);
	float3 b = xrn_vol_fetch(t, uv, i).rgb;
	float3 a = i > 0.5f ? xrn_vol_fetch(t, uv, i - 1.0f).rgb : 0.0f;
	return lerp(a, b, s - i);
}
#endif
