// X-Ray Native Realistic: smooth edges with several samples a pixel (the game's MSAA setting). Only the scene is drawn into
// targets with samples; light and all effects work once a pixel, as without it:
//  1. the scene shaders; leaves, grass and nets give the share of the pixel they cover (B. Golus, "Anti-aliased alpha test:
//     the esoteric alpha to coverage", 2017)
//  2. xrn_msaa_resolve.ps: into the usual targets goes the surface nearest to the eye, so nothing thin gets lost
//  3. xrn_msaa_edges.ps, over the finished frame: where the samples of a pixel lie on several surfaces each takes the
//     colour of the pixel beside it that shows the same surface (after A. Reshetov, "Morphological antialiasing", 2009, and
//     M. Chajdas et al., "Subpixel reconstruction antialiasing", 2011)
#ifndef XRN_MSAA_H
#define XRN_MSAA_H
uniform float4 xrn_msaa; // x: samples of a pixel in this pass; the view of a scope has one

// over: how far alpha is above what is left out, width: how much it changes from pixel to pixel, turn: 0..1 for the pixel
uint xrn_covered(float over, float width, float turn)
{
	int count = int(xrn_msaa.x);
	[branch] if (count < 2)
	{
		clip(over);
		return 0xffffffffu;
	}
	int n = int(saturate(over / max(width, 1e-3f) + 0.5f) * count + 0.5f);
	clip(n - 0.5f);
	uint mask = (1u << n) - 1u, first = uint(turn * count);
	return ((mask << first) | (mask >> (count - first))) & ((1u << count) - 1u);
}

// two samples on different surfaces; xy: packed normal, z: depth
bool xrn_other_surface(float4 a, float4 b)
{
	if ((a.z > 0.001f) != (b.z > 0.001f))
		return true;
	return a.z > 0.001f && (abs(a.z - b.z) > 0.01f * min(a.z, b.z) || dot(gbuf_unpack_normal(a.xy), gbuf_unpack_normal(b.xy)) < 0.9f);
}
#endif
