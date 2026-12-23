// X-Ray Native Realistic: the sun (near and far cascades). Every pixel goes through our light model; what a mod's own
// shader drew (no material written) is taken as a plain dielectric. MSAA and the old sun filter keep the installed
// shader (the variant file decides).
#include "common.h"
#if __has_include("check_screenspace.h") // not there without Screen Space Shaders
#include "check_screenspace.h"
#endif
#include "lmodel.h" // which light colour convention the installed weather is tuned for (xrn_light_color)
#include "xrn_shadow.h"
#include "xrn_light.h"
#include "xrn_overcast.h"

#ifndef USE_MSAA
Texture2D s_ssfx_sss;       // screen-space contact shadows, b: sun
uniform float4 ssfx_issvp;  // x: 1 in the second viewport, where they do not exist
#endif
#ifdef XRN_SUN_FAR
uniform float3 view_shadow_proj;
#endif

Texture2D s_xrn_clouds0; // the current weather's cloud textures (engine: $user$xrn_clouds0/1)
Texture2D s_xrn_clouds1;
uniform float4 xrn_clouds; // strength, cover (procedural) or -1 - weather weight (dome textures)

// Shadows of clouds, in world space. The sky dome draws clouds by direction (projected, they would race over the
// ground at km/s), so the shadow layer has its own scale and moves with the weather's wind. Weathers with dome
// clouds shape it with their textures; GAMMA's weathers paint clouds into the skybox, there a value-noise fBm
// with the cover the engine derives from the weather.
#define XRN_CLOUD_HEIGHT 1200.0f // m
#define XRN_CLOUD_TILE (1.0f / 2400.0f) // one texture repeat per 2.4 km

float xrn_hash(float2 p)
{
	return frac(sin(dot(p, float2(127.1f, 311.7f))) * 43758.5453f);
}

float xrn_value_noise(float2 p)
{
	float2 i = floor(p);
	float2 f = frac(p);
	f = f * f * (3.0f - 2.0f * f);
	return lerp(lerp(xrn_hash(i), xrn_hash(i + float2(1, 0)), f.x),
	            lerp(xrn_hash(i + float2(0, 1)), xrn_hash(i + float2(1, 1)), f.x), f.y);
}

#include "xrn_cloud.h"

// the clouds one sees (r__realistic_sky): how dense they are on the way to the sun
float xrn_cloud_above(float3 Pw, float3 to_sun)
{
	float depth = 0.0f;
	[unroll] for (int i = 0; i < 2; ++i)
	{
		float up = XRN_CLOUD_LOW + xrn_cloud_sky.w * (0.2f + 0.3f * i);
		float t = max(up - (Pw.y - eye_position.y), 0.0f) / max(to_sun.y, 0.15f);
		depth += xrn_cloud_density(float3(Pw.x + to_sun.x * t, up, Pw.z + to_sun.z * t), false);
	}
	return 1.0f - exp(-1.6f * depth);
}

float xrn_cloud_shadow(float3 P_view)
{
	[branch] if (xrn_clouds.x <= 0.0f || xrn_clouds.y == 0.0f)
		return 1.0f;
	float3 Pw = mul(m_inv_V, float4(P_view, 1.0f));
	float3 to_sun = -normalize(L_sun_dir_w);
	float2 Pc = Pw.xz + to_sun.xz * (max(XRN_CLOUD_HEIGHT - Pw.y, 0.0f) / max(to_sun.y, 0.15f));
	float2 wind = xrn_cloud_move.xy;
	float2 uv = (Pc - wind) * XRN_CLOUD_TILE;
	float cover;
	[branch] if (xrn_clouds.y < 0.0f)
	{
		float a0 = s_xrn_clouds0.SampleLevel(smp_base, uv, 2.0f).a;
		float a1 = s_xrn_clouds1.SampleLevel(smp_base, uv, 2.0f).a;
		cover = smoothstep(0.25f, 0.85f, lerp(a0, a1, saturate(-1.0f - xrn_clouds.y)));
	}
	else if (xrn_cloud_move.w > 0.5f)
		cover = xrn_cloud_above(Pw, to_sun);
	else
	{
		// 3 octaves, ~1.2 km features; the threshold opens holes so that the covered fraction follows the cover
		float2 q = uv * 2.0f;
		float n = 0.55f * xrn_value_noise(q) + 0.3f * xrn_value_noise(q * 2.03f + 7.1f) + 0.15f * xrn_value_noise(q * 4.1f + 3.7f);
		float c = saturate(xrn_clouds.y);
		cover = smoothstep(1.0f - c - 0.12f, 1.0f - c + 0.12f, n);
	}
	return 1.0f - saturate(xrn_clouds.x) * cover;
}

[earlydepthstencil]
float4 main(v2p_volume I) : SV_Target
{
	float2 tc = I.tc.xy / I.tc.w;
	xrn_surface_light s = xrn_surface(tc, I.hpos.xy);
	float3 L = -normalize(Ldynamic_dir.xyz);
	[branch] if (!xrn_lit(s, L))
		return 0.0f;
	float sh = xrn_sunmask(s.P) * xrn_shadow_sun(s.P, s.N, saturate(dot(s.N, L)), I.hpos.xy);
#ifdef XRN_SUN_FAR
	// the last cascade ends in light, not in a line
	float4 S = mul(m_shadow, float4(s.P, 1.0f));
	float2 e = S.xy / S.w - 0.5f;
	e = abs(e * step(-dot(e, view_shadow_proj.xy), 0.0f));
	sh = lerp(1.0f, sh, saturate((0.5f - e.x) * 10.0f) * saturate((0.5f - e.y) * 10.0f));
#endif
#ifndef USE_MSAA
	float contact = s_ssfx_sss.SampleLevel(smp_nofilter, tc, 0).b;
	sh *= saturate((contact > 0.994f ? 1.0f : contact) + ssfx_issvp.x);
#endif
	[branch] if (sh <= 0.0f)
		return 0.0f;
	sh *= xrn_cloud_shadow(s.P);
	float3 spec;
	float3 lit = xrn_direct(s, L, spec);
	sh *= xrn_sun_direct() * xrn_moonlight();
	return xrn_light_out(xrn_light_color(Ldynamic_color.rgb), lit * sh, spec * sh);
}
