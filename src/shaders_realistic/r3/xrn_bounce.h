// X-Ray Native Realistic: light reflected from one surface to another (corners of rooms, shade, under roofs).
// Three passes of the engine (r4_rendertarget_xrn_passes.cpp), before the frame is put together:
//  1. xrn_bounce_source.ps, a quarter of the size: the light every visible surface sends out, last frame's reflected
//     light included, so light bounces on from frame to frame
//  2. xrn_bounce.ps, half the size: what reaches a surface from the others around it, gathered along the screen
//  3. xrn_bounce_blur.ps, twice: noise away, edges kept
// All of them hold linear light as irradiance / pi (times albedo = radiance); alpha of 2 and 3 = view depth, 0 = none.
#ifndef XRN_BOUNCE_H
#define XRN_BOUNCE_H
uniform float4 xrn_bounce_size; // xy: size of the half-size targets, zw: 1 / size

float3 xrn_bounce_pos(float2 pix, float z)
{
	return float3(z * (pix * pos_decompression_params.zw - pos_decompression_params.xy), z);
}
// Each frame builds on the last one: one broken number (not a number, infinite) would spread over the picture with the
// blur and never go away. Compared as bits, as a compiler may take it for granted that numbers are sound.
float3 xrn_sane(float3 c)
{
	return (asuint(c.x) & 0x7f800000u) == 0x7f800000u || (asuint(c.y) & 0x7f800000u) == 0x7f800000u || (asuint(c.z) & 0x7f800000u) == 0x7f800000u
	           ? float3(0.0f, 0.0f, 0.0f) : clamp(c, 0.0f, 1000.0f);
}
#endif
