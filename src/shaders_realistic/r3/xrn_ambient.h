// X-Ray Native Realistic: our material for the ambient pass (rt_Material: metal, porosity, class/7, cavity).
// Set only by the combine pass (hmodel.h, XRN_COMBINE); 0 everywhere else, so the branches reading it fold away.
// Shared by hmodel.h and pbr_brdf_character.h: the installed sets include those two in either order.
#ifndef XRN_AMBIENT_H
#define XRN_AMBIENT_H
static float4 g_xrn_ambient_material = 0.0f;
#endif
