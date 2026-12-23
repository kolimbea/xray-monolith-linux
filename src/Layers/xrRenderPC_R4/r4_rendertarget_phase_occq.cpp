#include "stdafx.h"

bool xrn_msaa_on(); // r4_rendertarget_xrn_passes.cpp
ID3DDepthStencilView* xrn_scene_depth();

void CRenderTarget::phase_occq()
{
	if (xrn_msaa_on())
		u_setrt(RenderScreenWidth(), RenderScreenHeight(), NULL, NULL, NULL, xrn_scene_depth());
	else if (!RImplementation.o.dx10_msaa)
		u_setrt(RenderScreenWidth(), RenderScreenHeight(), HW.pBaseRT,NULL,NULL, dlss::SceneDepth());
	else
		u_setrt(RenderScreenWidth(), RenderScreenHeight(),NULL,NULL,NULL, rt_MSAADepth->pZRT);
	RCache.set_Shader(s_occq);
	RCache.set_CullMode(CULL_CCW);
	RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0xff, 0x00);
	RCache.set_ColorWriteEnable(FALSE);
}
