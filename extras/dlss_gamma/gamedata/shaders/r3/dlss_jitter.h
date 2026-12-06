// Upscaler jitter for the base game's shaders this layer replaces (particle.vs, particle-clip.vs, lmape.vs).
// The same function as Screen Space Shaders' screenspace_mvectors.h, which these must not include: without
// SSS that header does not exist and they would not compile. No SSS header includes it, so a shader never
// sees both definitions.
#ifndef SSFX_MV_LOADED
#ifndef DLSS_JITTER_LOADED
#define DLSS_JITTER_LOADED

uniform float4 ssfx_jitter;

float2 ssfx_taa_jitter(float4 hpos)
{
	return float2(hpos.xy + ssfx_jitter.xy * hpos.w);
}

#endif
#endif
