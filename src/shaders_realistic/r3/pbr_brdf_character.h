// X-Ray Native Realistic: the installed character/world BRDF parameters, with our material for the pixels our
// G-buffer wrote. g_xrn_ambient_material is set only by the combine pass (hmodel.h, XRN_COMBINE); everywhere
// else it stays 0, the branch folds away and the installed calc_char_all runs unchanged.
// The installed file has no include guard (lmodel.h includes it once); ours keeps it at most once.
#ifndef XRN_PBR_BRDF_CHARACTER_H
#define XRN_PBR_BRDF_CHARACTER_H

#include "xrn_ambient.h"

#define calc_char_all xrn_mods_calc_char_all
#include "@mods\r3\pbr_brdf_character.h"
#undef calc_char_all

MatParams calc_char_all(float4 alb_gloss, float material_ID)
{
	[branch] if (g_xrn_ambient_material.z > 0.5f / 7.0f)
	{
		// same parameterisation as our direct light (xrn_light.h) and as the installed PBR-pack path
		MatParams P;
		g_f90_kill_pow_d = 0.0f;
		g_f90_kill_pow_a = 0.0f;
		float metal = saturate(g_xrn_ambient_material.x);
		float3 base = SRGBToLinear(saturate(alb_gloss.rgb));
		P.albedo = base;
		P.specular = lerp(0.04f.xxx, base, metal);
		P.rough = clamp(1.0f - saturate(alb_gloss.a), 0.045f, 1.0f);
		P.metalness = metal;
		return P;
	}
	return xrn_mods_calc_char_all(alb_gloss, material_ID);
}

#endif
