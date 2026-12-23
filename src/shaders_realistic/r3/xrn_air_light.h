// X-Ray Native Realistic: what lights the air (see xrn_air.h); for shaders that have xrn_sky.h.
#ifndef XRN_AIR_LIGHT_H
#define XRN_AIR_LIGHT_H
Texture2D s_xrn_air;
Texture2D s_xrn_lamps; // light of the lamps in the air, each in its colour

// Beams need a sun one can see: what comes through a shut sky (xrn_sun_direct) comes from everywhere and draws none.
float3 xrn_air_sun_light() { return xrn_light_color(L_sun_color.rgb) * ((1.0f - saturate(xrn_overcast.x)) * xrn_moonlight()); }
// thick mist is as bright as a white thing under the open sky
float3 xrn_air_mist_light()
{
	return 0.9f * (xrn_env_light(xrn_sky(float3(0.0f, 1.0f, 0.0f), XRN_ENV_MIPS), XRN_SKY_OPEN) + xrn_sun_on_ground() * (1.0f - xrn_sun_direct()));
}
#endif
