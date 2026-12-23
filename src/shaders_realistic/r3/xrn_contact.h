// xrn_contact.h: X-Ray Native Realistic: the small shadows a shadow map is too coarse for: where a thing stands on the
// ground, folds of clothes, stones, bark. A short ray to the light through the depth of the frame.
#ifndef XRN_CONTACT_H
#define XRN_CONTACT_H
#include "xrn_trace.h"

Texture2D s_motion_vectors; // z: 1 weapon and hands, -0.5 grass and leaves

// 0 in shadow .. 1 lit. L to the light, reach in metres
float xrn_contact(float3 P, float3 N, float3 L, float reach, int steps, float shift, float tag)
{
	bool weapon = tag > 0.95f, flora = tag < -0.4f && tag > -0.6f;
	// what turns away from the light is dark already
	if (!flora && dot(N, L) <= 0.0f)
		return 1.0f;
	float bias = 0.002f * P.z + (weapon ? 0.001f : 0.003f);
	xrn_ray r;
	[branch] if (!xrn_ray_begin(P + N * bias * 1.5f, L, reach, r))
		return 1.0f;
	// how deep things are behind what is seen of them: a blade of grass, a finger, a post
	float thick = (weapon ? 0.02f : flora ? 0.03f : 0.12f) + 0.01f * P.z;
	float shadow = 0.0f;
	[loop] for (int i = 0; i < steps; ++i)
	{
		float t = (i + shift) / steps;
		float2 q = xrn_ray_pixel(r, t);
		if (max(abs(q.x - r.a.x), abs(q.y - r.a.y)) < 1.0f)
			continue; // still its own pixel
		float z = XRN_LOAD(s_position, q).z;
		float behind = xrn_ray_depth(r, t) - z;
		if (z > 0.001f && behind > bias && behind < thick)
		{
			// what is a ray's length away only just shades: the end of the ray must not be a line
			shadow = 1.0f - smoothstep(0.6f, 1.0f, t);
			break;
		}
	}
	return 1.0f - shadow;
}
#endif
