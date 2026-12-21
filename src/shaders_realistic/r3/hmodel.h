// X-Ray Native Realistic: the installed ambient model (sky/hemi irradiance, cube reflections, horizon and
// specular occlusion, indirect light). In the combine pass (XRN_COMBINE, non-MSAA only) it reads our material for
// the pixel, so the ambient of our surfaces uses the same metal/roughness as our direct light; other pixels and
// every other shader get the installed hmodel unchanged.
#ifndef XRN_HMODEL_H
#define XRN_HMODEL_H

#include "xrn_ambient.h"

#ifdef XRN_COMBINE
#define hmodel xrn_mods_hmodel
#endif
#include "@mods\r3\hmodel.h"
#ifdef XRN_COMBINE
#undef hmodel

Texture2D s_xrn_material;

void hmodel(out float3 hdiffuse, out float3 hspecular, float m, float h, float4 alb_gloss, float3 Pnt, float3 normal)
{
	// pixel of this view-space position (inverse of the G-buffer position reconstruction)
	float2 pix = (Pnt.xy / Pnt.z + pos_decompression_params.xy) / pos_decompression_params.zw;
	g_xrn_ambient_material = s_xrn_material.Load(int3(pix, 0));
	xrn_mods_hmodel(hdiffuse, hspecular, m, h, alb_gloss, Pnt, normal);
	g_xrn_ambient_material = 0.0f;
}
#endif

#endif
