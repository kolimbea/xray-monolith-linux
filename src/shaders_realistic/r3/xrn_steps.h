// xrn_steps.h: X-Ray Native Realistic: what steps leave behind (engine: xrn_step, r4_rendertarget_xrn_steps.cpp): prints
// in soft ground and rings that run over water.
#ifndef XRN_STEPS_H
#define XRN_STEPS_H

Texture2D<float> s_xrn_steps; // the ground from above, 25.6 m a side, repeats; .5: untouched, below: trodden down
uniform float4 xrn_steps_on;  // x: 1 the map is there, y: rings on their way
uniform float4 xrn_rings[8];  // xy: middle (world x, z), z: age in seconds, w: height 0..1

#define XRN_PRINT_DEPTH 0.022f // metres, a boot in soaked earth

// xy: slope of the ground (world x, z), z: how far it is trodden down, 0..1
float3 xrn_footprints(float2 wxz, float dist)
{
	float seen = saturate((10.5f - dist) * 0.5f);
	[branch] if (xrn_steps_on.x < 0.5f || seen <= 0.0f)
		return 0.0f;
	const float size = 25.6f, d = 0.0125f;
	float2 uv = wxz / size;
	float h = s_xrn_steps.SampleLevel(smp_linear, uv, 0) - 0.50196f;
	float hx = s_xrn_steps.SampleLevel(smp_linear, uv + float2(d / size, 0.0f), 0) - 0.50196f;
	float hz = s_xrn_steps.SampleLevel(smp_linear, uv + float2(0.0f, d / size), 0) - 0.50196f;
	float2 slope = float2(hx - h, hz - h) * (2.0f * XRN_PRINT_DEPTH / d);
	return float3(slope, saturate(-2.0f * h)) * seen;
}

// slope of the water (world x, z)
float2 xrn_step_rings(float2 wxz)
{
	float2 sum = 0.0f;
	int count = int(xrn_steps_on.y);
	[loop] for (int i = 0; i < count; ++i)
	{
		float4 ring = xrn_rings[i];
		float2 way = wxz - ring.xy;
		float r = length(way), t = ring.z;
		float at = (r - 0.27f * t) / (0.06f + 0.07f * t); // the group runs slower than its crests and gets wider
		[branch] if (abs(at) < 2.5f)
			sum += way / max(r, 0.02f) * (ring.w * 0.35f * exp(-1.1f * t - at * at) * sin(34.0f * (r - 0.36f * t)));
	}
	return sum;
}
#endif
