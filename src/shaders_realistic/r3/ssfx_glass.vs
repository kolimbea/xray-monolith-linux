// ssfx_glass.vs: X-Ray Native Realistic: panes and bottles (ssfx_glass.ps)
#include "common.h"
#include "skin.h"

struct xrn_glass
{
	float2 uv : TEXCOORD0;
	float3 mirror : TEXCOORD1; // direction of the reflection, world
	float3 to_eye : TEXCOORD2;
	float3 normal : TEXCOORD3;
	float3 light : COLOR0;
	float fog : FOG;
	float4 hpos : SV_Position;
};

xrn_glass xrn_glass_vertex(v_model v)
{
	xrn_glass O;
	float3 P = mul(m_W, v.P).xyz;
	float3 N = normalize(mul((float3x3)m_W, v.N));
	O.hpos = mul(m_WVP, v.P);
	O.uv = v.tc.xy;
	O.to_eye = eye_position - P;
	O.normal = N;
	O.mirror = reflect(-O.to_eye, N);
	O.light = calc_model_lq_lighting(N);
	O.fog = saturate(calc_fogging(float4(P, 1.0f)));
	return O;
}

#ifdef SKIN_NONE
xrn_glass main(v_model v) { return xrn_glass_vertex(v); }
#endif
#ifdef SKIN_0
xrn_glass main(v_model_skinned_0 v) { return xrn_glass_vertex(skinning_0(v)); }
#endif
#ifdef SKIN_1
xrn_glass main(v_model_skinned_1 v) { return xrn_glass_vertex(skinning_1(v)); }
#endif
#ifdef SKIN_2
xrn_glass main(v_model_skinned_2 v) { return xrn_glass_vertex(skinning_2(v)); }
#endif
#ifdef SKIN_3
xrn_glass main(v_model_skinned_3 v) { return xrn_glass_vertex(skinning_3(v)); }
#endif
#ifdef SKIN_4
xrn_glass main(v_model_skinned_4 v) { return xrn_glass_vertex(skinning_4(v)); }
#endif
