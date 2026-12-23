// X-Ray Native Realistic: lightning. The bolt lights the clouds around it from inside, and they light the land: a flash is
// seen on the whole sky and in the shade, not only where the bolt itself shines.
#ifndef XRN_FLASH_H
#define XRN_FLASH_H

uniform float4 xrn_flash; // xyz: world direction from the viewer to the bolt, w: brightness, 0 without lightning

#define XRN_FLASH_COLOR float3(0.80f, 0.87f, 1.0f)

// display value the clouds in this world direction get from the flash
float3 xrn_flash_sky(float3 dir)
{
	float near = exp(-4.0f * (1.0f - dot(dir, xrn_flash.xyz)));
	return XRN_FLASH_COLOR * (xrn_flash.w * (0.16f + 0.46f * near));
}

// the same as light from the whole sky (display value of its mean)
float3 xrn_flash_dome() { return XRN_FLASH_COLOR * (0.24f * xrn_flash.w); }
#endif
