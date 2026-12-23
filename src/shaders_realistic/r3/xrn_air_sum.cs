// xrn_air_sum.cs: X-Ray Native Realistic: from the eye on, what the air scatters and hides up to each cell (see xrn_air.h)
#include "common.h"
#include "xrn_air.h"

Texture2D s_xrn_air_steady;
Texture2D s_xrn_lamps_steady;
RWTexture2D<float2> xrn_air_out : register(u0);
RWTexture2D<float4> xrn_lamps_out : register(u1);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	int2 size = int2(XRN_VOL_SIZE), p = int2(id.xy);
	if (any(p >= size))
		return;
	float sun = 0.0f, clear = 1.0f;
	float3 lamps = 0.0f;
	[loop] for (int i = 0; i < XRN_VOL_SLICES; ++i)
	{
		int2 q = p + int2(i % XRN_VOL_ROW, i / XRN_VOL_ROW) * size;
		float2 c = s_xrn_air_steady.Load(int3(q, 0)).xy;
		sun += clear * c.x;
		lamps += clear * s_xrn_lamps_steady.Load(int3(q, 0)).rgb;
		clear *= 1.0f - saturate(c.y);
		xrn_air_out[q] = float2(sun, 1.0f - clear);
		xrn_lamps_out[q] = float4(lamps, 0.0f);
	}
}
