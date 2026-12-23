// deffer_grass.vs: X-Ray Native Realistic: grass (xrn_plant.h, drawn by xrn_grass.h)
#define SSFX_WIND_ISGRASS
#include "xrn_plant.h"

float4 consts;      // xy: texture scale
float4 array[61 * 4]; // 3 rows of the matrix, light
float4 exdata[61];  // xyz: normal of the ground, w: how far it has faded in
int grass_align;    // 1: the plants stand up from a slope

v2p_bumped main(v_detail v)
{
	int i = v.misc.w;
	float4 row0 = array[i], row1 = array[i + 1], row2 = array[i + 2], light = array[i + 3];
	float4 ground = exdata[i / 4];
	float3 P = float3(dot(row0, v.pos), dot(row1, v.pos), dot(row2, v.pos));
	float H = P.y - row1.w;
	P.xz -= 0.5f * ground.xz * H * grass_align;

	wind_setup W = ssfx_wind_setup();
	float3 now = P + ssfx_wind_grass(P, H, W, false);
	// farther off nobody sees who bends a blade, nor how far the wind moves it within a frame
	float3 to_eye = P - eye_position;
	bool near_by = dot(to_eye, to_eye) < 60.0f * 60.0f;
	[branch] if (near_by)
		now += xrn_walkers(now, H, false);

	v2p_bumped O = (v2p_bumped)0;
	float3 N = mul((float3x3)m_WV, ground.xyz);
	O.M1 = float3(ground.w, 0.0f, N.x);
	O.M2 = float3(0.0f, 0.0f, N.y);
	O.M3 = float3(0.0f, 0.0f, N.z);
	O.tcdh = float4((v.misc * consts).xyyy);
	O.hpos = mul(m_VP, float4(now, 1.0f));
	O.position = float4(mul(m_V, float4(now, 1.0f)), clamp(light.w, 0.05f, 1.0f));
#if XRN_GBUFFER_VELOCITY
	float3 before = now;
	[branch] if (near_by)
	{
		before = P + ssfx_wind_grass(P, H, W, true);
		before += xrn_walkers(before, H, true);
	}
	O.vel_curr = O.hpos;
	O.vel_prev = mul(m_vp_prev, float4(before, 1.0f));
	O.sss_extra = float4(0.0f, 0.0f, xrn_plant_shade((P.xz + row0.x * 2.0f) * ssfx_floravariation.y), H);
	O.hpos.xy = ssfx_taa_jitter(O.hpos);
#endif
#if defined(USE_R2_STATIC_SUN) && !defined(USE_LM_HEMI)
	O.tcdh.w = light.x;
#endif
	return O;
}
FXVS;
