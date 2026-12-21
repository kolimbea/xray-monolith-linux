#include "stdafx.h"
#include "RenderDimensions.h"

void CRenderTarget::phase_nightvision()
{
	//Constants
	u32 Offset = 0;
	u32 C = color_rgba(0, 0, 0, 255);

	float d_Z = EPS_S;
	float d_W = 1.0f;
	float w = float(RenderScreenWidth());
	float h = float(RenderScreenHeight());

	Fvector2 p0, p1;
#if defined(USE_DX10) || defined(USE_DX11)	
	p0.set(0.0f, 0.0f);
	p1.set(1.0f, 1.0f);
#else
	p0.set(0.5f / w, 0.5f / h);
	p1.set((w + 0.5f) / w, (h + 0.5f) / h);
#endif
	
	//////////////////////////////////////////////////////////////////////////
	//Set MSAA/NonMSAA rendertarget
#if defined(USE_DX10) || defined(USE_DX11)
#if defined(USE_DX11)
    ref_rt& dest_rt = PostprocessColor();
#else
	ref_rt& dest_rt = RImplementation.o.dx10_msaa ? rt_Generic : rt_Color;
#endif
	u_setrt(dest_rt, nullptr, nullptr, nullptr);
#else
	u_setrt(rt_Generic_0, nullptr, nullptr, nullptr);
#endif		

	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);

	//Fill vertex buffer
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
	pv->set(0, float(h), d_Z, d_W, C, p0.x, p1.y); pv++;
	pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y); pv++;
	pv->set(float(w), float(h), d_Z, d_W, C, p1.x, p1.y); pv++;
	pv->set(float(w), 0, d_Z, d_W, C, p1.x, p0.y); pv++;
	RCache.Vertex.Unlock(4, g_combine->vb_stride);

	//Set pass
	RCache.set_Element(s_nightvision->E[ps_r2_nightvision]);

	//Set geometry
	RCache.set_Geometry(g_combine);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
	
#if defined(USE_DX10) || defined(USE_DX11)
#if defined(USE_DX11)
    HW.pContext->CopyResource(PostprocessSource()->pSurface, dest_rt->pSurface);
#else
	HW.pContext->CopyResource(rt_Generic_0->pTexture->surface_peek(), dest_rt->pTexture->surface_peek());
#endif
#endif
};


//crookr
void CRenderTarget::phase_fakescope()
{
	//Constants
	u32 Offset = 0;
	u32 C = color_rgba(0, 0, 0, 255);

	float d_Z = EPS_S;
	float d_W = 1.0f;
	float w = float(RenderScreenWidth());
	float h = float(RenderScreenHeight());

	Fvector2 p0, p1;
#if defined(USE_DX10) || defined(USE_DX11)	
	p0.set(0.0f, 0.0f);
	p1.set(1.0f, 1.0f);
#else
	p0.set(0.5f / w, 0.5f / h);
	p1.set((w + 0.5f) / w, (h + 0.5f) / h);
#endif

	//////////////////////////////////////////////////////////////////////////
	//Set MSAA/NonMSAA rendertarget
#if defined(USE_DX10) || defined(USE_DX11)
#if defined(USE_DX11)
    ref_rt& dest_rt = PostprocessColor();
#else
	ref_rt& dest_rt = RImplementation.o.dx10_msaa ? rt_Generic : rt_Color;
#endif
	u_setrt(dest_rt, nullptr, nullptr, nullptr);

	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);

	//Fill vertex buffer
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
	pv->set(0, float(h), d_Z, d_W, C, p0.x, p1.y); pv++;
	pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y); pv++;
	pv->set(float(w), float(h), d_Z, d_W, C, p1.x, p1.y); pv++;
	pv->set(float(w), 0, d_Z, d_W, C, p1.x, p0.y); pv++;
	RCache.Vertex.Unlock(4, g_combine->vb_stride);

	//Set pass
	RCache.set_Element(s_fakescope->E[ps_r2_nightvision]);

	//Set geometry
	RCache.set_Geometry(g_combine);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

#if defined(USE_DX11)
    HW.pContext->CopyResource(PostprocessSource()->pSurface, dest_rt->pSurface);
#else
	HW.pContext->CopyResource(rt_Generic_0->pTexture->surface_peek(), dest_rt->pTexture->surface_peek());
#endif
#else
	//Main pass (we avoid write-read from the same buffer)
	u_setrt(rt_Generic_PingPong, nullptr, nullptr, nullptr);

	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);

	//Fill vertex buffer
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
	pv->set(0, float(h), d_Z, d_W, C, p0.x, p1.y); pv++;
	pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y); pv++;
	pv->set(float(w), float(h), d_Z, d_W, C, p1.x, p1.y); pv++;
	pv->set(float(w), 0, d_Z, d_W, C, p1.x, p0.y); pv++;
	RCache.Vertex.Unlock(4, g_combine->vb_stride);

	//Set pass
	RCache.set_Element(s_fakescope->E[0]);

	//Set geometry
	RCache.set_Geometry(g_combine);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

	//Draw to rt_Generic_0
	u_setrt(rt_Generic_0, nullptr, nullptr, nullptr);

	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);

	//Fill vertex buffer
	pv = (FVF::TL*)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
	pv->set(0, float(h), d_Z, d_W, C, p0.x, p1.y); pv++;
	pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y); pv++;
	pv->set(float(w), float(h), d_Z, d_W, C, p1.x, p1.y); pv++;
	pv->set(float(w), 0, d_Z, d_W, C, p1.x, p0.y); pv++;
	RCache.Vertex.Unlock(4, g_combine->vb_stride);

	//Set pass
	RCache.set_Element(s_fakescope->E[1]);

	//Set geometry
	RCache.set_Geometry(g_combine);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
#endif
};

//--DSR-- HeatVision_start
void CRenderTarget::phase_heatvision()
{
	//Constants
	u32 Offset = 0;
	u32 C = color_rgba(0, 0, 0, 255);

	float d_Z = EPS_S;
	float d_W = 1.0f;
	float w = float(RenderScreenWidth());
	float h = float(RenderScreenHeight());

	Fvector2 p0, p1;
#if defined(USE_DX10) || defined(USE_DX11)	
	p0.set(0.0f, 0.0f);
	p1.set(1.0f, 1.0f);
#else
	p0.set(0.5f / w, 0.5f / h);
	p1.set((w + 0.5f) / w, (h + 0.5f) / h);
#endif

	//////////////////////////////////////////////////////////////////////////
	//Set MSAA/NonMSAA rendertarget
#if defined(USE_DX10) || defined(USE_DX11)
#if defined(USE_DX11)
    ref_rt& dest_rt = PostprocessColor();
#else
	ref_rt& dest_rt = RImplementation.o.dx10_msaa ? rt_Generic : rt_Color;
#endif
	u_setrt(dest_rt, nullptr, nullptr, nullptr);
#else
	u_setrt(rt_Generic_0, nullptr, nullptr, nullptr);
#endif		

	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);

	//Fill vertex buffer
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
	pv->set(0, float(h), d_Z, d_W, C, p0.x, p1.y); pv++;
	pv->set(0, 0, d_Z, d_W, C, p0.x, p0.y); pv++;
	pv->set(float(w), float(h), d_Z, d_W, C, p1.x, p1.y); pv++;
	pv->set(float(w), 0, d_Z, d_W, C, p1.x, p0.y); pv++;
	RCache.Vertex.Unlock(4, g_combine->vb_stride);

	//Set pass
	RCache.set_Element(s_heatvision->E[ps_r2_heatvision]);

	//Set geometry
	RCache.set_Geometry(g_combine);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

#if defined(USE_DX10) || defined(USE_DX11)
#if defined(USE_DX11)
    HW.pContext->CopyResource(PostprocessSource()->pSurface, dest_rt->pSurface);
#else
	HW.pContext->CopyResource(rt_Generic_0->pTexture->surface_peek(), dest_rt->pTexture->surface_peek());
#endif
#endif
};
//--DSR-- HeatVision_start

#if defined(USE_DX11)	//  Redotix99: for 3D Shader Based Scopes 		(sorry for using the nightvision phase file)
extern int ps_r__scope_pip_3dss;
extern u32 g_scope_3dss_lens_frame;
bool scope_pip_3dss_inputs(ID3DBaseTexture* twins[3]); // r4_R_render.cpp
void scope_lens_input_note(u32 slot, const char* phase, bool scope_twin); // r4_R_render.cpp, XR_SCOPE_DEBUG

template <class Items>
static bool lens_reads_frame(const Items& items)
{
	for (const auto& item : items)
	{
		if (!item.pSE)
			continue;
		for (const auto& pass : item.pSE->passes)
			if (pass->T)
				for (const auto& texture : *pass->T)
					if (texture.second && (texture.second->cName == "$user$generic_temp" ||
											  texture.second->cName == "$user$scene_final")) // SSS 24's lens configs
						return true;
	}
	return false;
}

// r__scope_pip_3dss: a lens in this view magnifies the frame behind it (riflescopes; reflex sights only draw a dot
// on their glass and need no scope pass)
bool scope_3dss_lens_reads_frame()
{
	const auto& graph = RImplementation.GMBase.RGraph;
	return lens_reads_frame(graph.mapScopeHUDSorted) || lens_reads_frame(graph.mapScopeCamAttachedSorted);
}

void CRenderTarget::phase_3DSSReticle()
{
	HW.pContext->CopyResource(rt_Generic_2->pTexture->surface_peek(), RImplementation.Target->rt_Position->pTexture->surface_peek());

	HW.pContext->CopyResource(rt_Generic_temp->pTexture->surface_peek(), rt_Generic_0->pTexture->surface_peek());

	u_setrt(RImplementation.Target->rt_Generic_0, RImplementation.Target->rt_Position, 0, HW.pBaseZB);

	RCache.set_CullMode(CULL_CCW);
	RCache.set_Stencil(FALSE);
	RCache.set_ColorWriteEnable();

	// The lenses draw into generic0, so they read the frame from its copy: SSS 24's lens shader
	// configs name the frame $user$scene_final, which is generic0 itself outside this pass
	// r__scope_pip_3dss: in the main view the lenses read the scope pass's frame, positions and heat, which
	// its own pass through here left in the scope twins of these targets (see r4_R_render.cpp)
	ID3DBaseTexture* color = rt_Generic_temp->pSurface;
	ID3DBaseTexture* position = rt_Generic_2->pSurface;
	ID3DBaseTexture* heat = rt_Heat->pSurface;
	if (!Device.m_SecondViewport.IsSVPFrame())
	{
		if (ps_r__scope_pip_3dss && !RImplementation.o.dx10_msaa && scope_3dss_lens_reads_frame())
			g_scope_3dss_lens_frame = Device.dwFrame;
		ID3DBaseTexture* twins[3];
		const bool twin = scope_pip_3dss_inputs(twins);
		if (twin)
		{
			color = twins[0];
			position = twins[1];
			heat = twins[2];
		}
		scope_lens_input_note(0, "phase_3DSSReticle", twin);
	}
	ScopeInputs inputs;
	scope_inputs_begin(inputs, color, position, heat);
	RImplementation.render_Reticle();
	scope_inputs_end(inputs);
};
#endif
