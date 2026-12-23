// X-Ray Native Realistic: puddles and rain drop rings, computed (no textures), in world space.
//  - puddles fill the low parts of a height field first; the water level follows the engine's wetness, which rises
//    while it rains and falls after (Lagarde, "Water drop 2b", 2013, describes the flooding by height)
//  - rings: one drop per cell and period, a damped wave packet running outwards from a random point of the cell
#ifndef XRN_RAIN_H
#define XRN_RAIN_H

float2 xrn_hash22(float2 p)
{
	float3 q = frac(float3(p.xyx) * float3(0.1031f, 0.1030f, 0.0973f));
	q += dot(q, q.yzx + 33.33f);
	return frac((q.xx + q.yz) * q.zy);
}

float xrn_noise21(float2 p)
{
	float2 i = floor(p), f = frac(p);
	f = f * f * (3.0f - 2.0f * f);
	return lerp(lerp(xrn_hash22(i).x, xrn_hash22(i + float2(1, 0)).x, f.x),
	            lerp(xrn_hash22(i + float2(0, 1)).x, xrn_hash22(i + float2(1, 1)).x, f.x), f.y);
}

// 0 dry .. 1 standing water. up: world-space y of the geometric normal, height: 0..1 relief of the material.
// Most ground lets rain soak in or run off: water stands only in separate hollows a few metres apart, 0.4 to 1.4 m in
// radius, on ground flatter than about 5 degrees, and only after the ground is well soaked. They fill from the middle.
#define XRN_HOLLOW_CELL 4.5f // m
float xrn_puddle(float2 wxz, float up, float height, float wet)
{
	float flat_ground = smoothstep(0.985f, 0.996f, up);
	float level = saturate((wet - 0.35f) / 0.65f);
	[branch] if (level <= 0.0f || flat_ground <= 0.0f)
		return 0.0f;
	float2 p = wxz / XRN_HOLLOW_CELL - 0.5f, cell = floor(p);
	float deep = -1.0f;
	[unroll] for (int i = 0; i < 4; ++i)
	{
		float2 c = cell + float2(i & 1, i >> 1);
		float2 a = xrn_hash22(c + 11.0f), b = xrn_hash22(c + 47.0f);
		float r = lerp(0.4f, 1.4f, b.x * b.x) * (0.45f + 0.55f * level);
		float2 d = (p + 0.5f - c - 0.3f - 0.4f * a) * XRN_HOLLOW_CELL;
		d.x *= 0.65f + 0.7f * b.y; // hollows are longer one way
		deep = max(deep, b.y < 0.7f ? 1.0f - length(d) / r : -1.0f);
	}
	// the shore wanders and follows cracks and stones
	deep += (xrn_noise21(wxz * 1.7f + 3.7f) - 0.5f) * 0.7f + (xrn_noise21(wxz * 6.1f) - 0.5f) * 0.22f - (height - 0.5f) * 0.6f;
	return smoothstep(0.0f, 0.2f, deep) * flat_ground;
}

// slope (d/dx, d/dz) of the drop rings; cells: rings per metre
float2 xrn_ring_layer(float2 p, float t)
{
	float2 cell = floor(p), f = frac(p);
	float2 h = xrn_hash22(cell);
	float phase = t + h.x * 7.0f;
	float2 drop = 0.3f + 0.4f * xrn_hash22(cell + floor(phase) * 0.37f);
	float age = frac(phase);
	float2 d = f - drop;
	float r = length(d);
	float front = age * 0.42f; // stays inside the cell
	float x = (r - front) * 42.0f;
	float wave = sin(x) * exp(-x * x * 0.05f) * (1.0f - age);
	return d / max(r, 1e-3f) * wave;
}

float2 xrn_rain_rings(float2 wxz, float rain, float dist)
{
	float fade = saturate(1.0f - dist / 18.0f);
	[branch] if (rain <= 0.01f || fade <= 0.0f)
		return 0.0f;
	float t = timers.x * 1.7f;
	float2 s = xrn_ring_layer(wxz * 3.1f, t) + xrn_ring_layer(wxz * 4.7f + 5.2f, t * 1.13f);
	[branch] if (dist < 7.0f) // a cloudburst leaves no quiet spot: small drops between the big ones
		s += xrn_ring_layer(wxz * 8.3f + 1.7f, t * 1.4f) * (0.5f * rain * saturate(3.5f - dist * 0.5f));
	return s * (0.26f * saturate(rain * 1.6f) * fade);
}

// Beads of water on first-person models (slope in xy of the tangent frame, z = coverage). p: position fixed to the
// model, in metres. Beads sit in jittered cells, dry out and form again at their own pace.
float3 xrn_bead_layer(float2 p, float t, float amount)
{
	float2 cell = floor(p), f = frac(p) - 0.5f;
	float2 h = xrn_hash22(cell);
	float life = frac(t * (0.05f + 0.1f * h.x) + h.y);
	float2 d = f - (h - 0.5f) * 0.5f;
	float r = lerp(0.08f, 0.24f, h.y) * smoothstep(0.0f, 0.15f, life) * (1.0f - smoothstep(0.75f, 1.0f, life));
	float on = step(h.x, amount * 0.7f);
	float k = saturate(1.0f - dot(d, d) / max(r * r, 1e-5f));
	return float3(d / max(r, 1e-3f) * sqrt(k) * 1.4f, smoothstep(0.0f, 0.25f, k)) * on;
}

float3 xrn_beads(float3 p, float amount)
{
	// the plane the surface lies closest to
	float3 n = abs(cross(ddx(p), ddy(p)));
	float2 q = n.y >= max(n.x, n.z) ? p.xz : (n.x >= n.z ? p.yz : p.xy);
	float2 fw = fwidth(q);
	float scale = 260.0f; // cells of about 4 mm
	float visible = saturate(1.5f - max(fw.x, fw.y) * scale * 2.0f); // not below pixel size
	return (xrn_bead_layer(q * scale, timers.x, amount) + xrn_bead_layer(q * scale * 0.55f + 9.1f, timers.x * 0.7f, amount)) * visible;
}
#endif
