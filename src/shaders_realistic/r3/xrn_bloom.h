// xrn_bloom.h: X-Ray Native Realistic: light scattered in the eye or a lens around bright things. Every point gives the
// same small share of its light away, whatever its brightness; only what is far brighter than the rest shows it.
// The passes: ssfx_bloom.ps (light of the frame), ssfx_bloom_downsample.ps x6, ssfx_bloom_upsample.ps x5,
// ssfx_bloom_combine.ps; combine_2_naa.ps puts it into the frame.
#ifndef XRN_BLOOM_H
#define XRN_BLOOM_H

#define XRN_BLOOM_SHARE 0.035f

// The frame holds display values: the light behind them and back. White stands for about ten times the light of a
// white wall, more than that the tone curve has already cut.
#define XRN_BLOOM_WHITE 1.1f
float3 xrn_bloom_light(float3 display)
{
	float3 c = SRGBToLinear(saturate(display));
	return c / (XRN_BLOOM_WHITE - max(c.r, max(c.g, c.b)));
}

float3 xrn_bloom_display(float3 light)
{
	return LinearTosRGB(light * XRN_BLOOM_WHITE / (1.0f + max(light.r, max(light.g, light.b))));
}
#endif
