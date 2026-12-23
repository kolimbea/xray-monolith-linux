// xrn_noise.h: X-Ray Native Realistic: noise that shifts the rays of the passes: fine grain in the picture and an even
// spread over time in each pixel, so few frames average out (made by tools/make_noise.py of the port's repository).
#ifndef XRN_NOISE_H
#define XRN_NOISE_H
uniform float4 xrn_frame; // x: frame number 0..1023, y: load 0.4 weak .. 1 full, z: 1 on odd frames, w: 1 the upscaler averages frames
Texture2D s_xrn_noise;    // 16 frames of 64x64 in a square

float2 xrn_noise2(float2 pix)
{
	int f = int(xrn_frame.x) & 15;
	float2 n = s_xrn_noise.Load(int3((int2(pix) & 63) + int2(f & 3, f >> 2) * 64, 0)).xy;
	// another set after every 16 frames, inside the steps of 1/256
	return frac(n + float2(0.754877666f, 0.569840291f) * floor(xrn_frame.x / 16.0f) + 0.5f / 256.0f);
}
#endif
