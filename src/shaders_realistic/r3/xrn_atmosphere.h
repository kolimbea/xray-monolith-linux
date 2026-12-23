// xrn_atmosphere.h: X-Ray Native Realistic: the clear sky from the air itself: blue is what the air scatters out of
// sunlight, red what is left of it after a long way (r__realistic_sky). One scattering is walked along the ray, all the
// others together are taken as light from everywhere; the light that gets down to a height comes from a fitted formula, so
// there are no tables to keep.
//  - S. Hillaire, "A scalable and production ready sky and atmosphere rendering technique", EGSR 2020 (the coefficients
//    of the air, light scattered many times as an even glow)
//  - way through the air for a low sun: C. Schueler, "An approximation to the Chapman grazing-incidence function", GPU
//    Pro 3, 2012
#ifndef XRN_ATMOSPHERE_H
#define XRN_ATMOSPHERE_H

#define XRN_EARTH 6360.0f       // km
#define XRN_AIR_TOP 100.0f
#define XRN_RAYLEIGH float3(5.802e-3f, 13.558e-3f, 33.1e-3f) // per km at the ground
#define XRN_RAYLEIGH_H 8.0f
#define XRN_MIE 3.996e-3f
#define XRN_MIE_LOST 4.44e-3f   // scattered and swallowed
#define XRN_MIE_H 1.2f
#define XRN_MIE_G 0.8f
#define XRN_OZONE float3(0.650e-3f, 1.881e-3f, 0.085e-3f)

// air on the way out of the atmosphere from a height, in heights of the layer; c: cosine to the zenith
float xrn_chapman(float x, float h, float c)
{
	float k = sqrt(1.5707963f * x);
	[flatten] if (c >= 0.0f)
		return k / ((k - 1.0f) * c + 1.0f) * exp(-h);
	float s = sqrt(saturate(1.0f - c * c)); // through the lowest point of the way
	float x0 = s * x;
	return min(2.0f * sqrt(1.5707963f * x0) * exp(min(x - x0, 60.0f)) * exp(-h) - k / ((k - 1.0f) * -c + 1.0f) * exp(-h), 1e4f);
}

// share of the sun's light left at a height (km); c: cosine of the sun to the zenith there
float3 xrn_sun_left(float height, float c)
{
	float r = XRN_EARTH + height;
	float ray = xrn_chapman(r / XRN_RAYLEIGH_H, height / XRN_RAYLEIGH_H, c) * XRN_RAYLEIGH_H;
	float mie = xrn_chapman(r / XRN_MIE_H, height / XRN_MIE_H, c) * XRN_MIE_H;
	// ozone lies in a layer around 25 km
	float ozone = 15.0f / sqrt(max(c * c + 0.0078f, 1e-4f)) * saturate(1.0f - abs(height - 25.0f) / 60.0f);
	return exp(-(XRN_RAYLEIGH * ray + XRN_MIE_LOST * mie + XRN_OZONE * ozone));
}

// sky in a direction of the world for a sun of brightness 1
float3 xrn_clear_sky(float3 dir, float3 to_sun)
{
	const int steps = 14;
	float up = max(dir.y, 0.0f);
	dir = normalize(float3(dir.x, up + 0.004f, dir.z));
	float r0 = XRN_EARTH + 0.15f;
	float b = r0 * dir.y;
	float way = -b + sqrt(b * b + (XRN_EARTH + XRN_AIR_TOP) * (XRN_EARTH + XRN_AIR_TOP) - r0 * r0);
	float cos_t = dot(dir, to_sun);
	float ray_phase = 0.0596831f * (1.0f + cos_t * cos_t);
	float g = XRN_MIE_G;
	float mie_phase = 0.0795775f * (1.0f - g * g) / pow(max(1.0f + g * g - 2.0f * g * cos_t, 1e-4f), 1.5f);

	float3 sum = 0.0f, left = 1.0f;
	float before = 0.0f;
	[loop] for (int i = 0; i < steps; ++i)
	{
		float a = (i + 1.0f) / steps;
		float to = way * a * a * a; // most of the air is low
		float len = to - before, t = before + 0.4f * len;
		float3 P = float3(0.0f, r0, 0.0f) + dir * t;
		float r = length(P), h = r - XRN_EARTH;
		float ray = exp(-h / XRN_RAYLEIGH_H), mie = exp(-h / XRN_MIE_H);
		float3 lost = XRN_RAYLEIGH * ray + XRN_MIE_LOST * mie + XRN_OZONE * saturate(1.0f - abs(h - 25.0f) / 15.0f);
		float c = dot(P, to_sun) / r;
		float3 sun = xrn_sun_left(h, c);
		// the shadow of the earth
		float down = c < 0.0f ? r * sqrt(saturate(1.0f - c * c)) - XRN_EARTH : 1.0f;
		sun *= smoothstep(-4.0f, 6.0f, down);
		// scattered many times: even to all sides, some 7 % of what lights the air by day, fading through dusk
		float3 many = 0.07f * exp(-XRN_RAYLEIGH * 9.0f * (1.0f - saturate(c * 3.0f))) * smoothstep(-0.18f, 0.25f, c);
		float3 light = XRN_RAYLEIGH * ray * (sun * ray_phase + many) + XRN_MIE * mie * (sun * mie_phase + many);
		float3 step_left = exp(-lost * len);
		sum += left * light * (1.0f - step_left) / max(lost, 1e-7f);
		left *= step_left;
		before = to;
	}
	return sum;
}
#endif
