#include "stdafx.h"
#include "../../xrCore/ShaderSet.h"

extern u32 g_scope_pip_3dss_frame; // xrRender_console.cpp
extern int ps_r__true_pip_lum_legacy; // xrRender_console.cpp
#include "../xrRender/vrs_scope.h"
#ifdef XR_DX12_BRIDGE
#include "Dlss/FrameGeneration.h"
#include "../xrRenderDX10/D3D12PresentBridge.h"
#elif defined(USE_VK)
#include "Dlss/FrameGeneration.h"
#endif
#include "../../xrEngine/IGame_Persistent.h"
#include "../../xrEngine/Environment.h"

#include "../xrRender/dxEnvironmentRender.h"
void bus_readback_capture(u32 source, ID3D11Resource* res);

#define STENCIL_CULL 0

void CRenderTarget::DoAsyncScreenshot()
{
	//	Igor: screenshot will not have postprocess applied.
	//	TODO: fox that later
	if (RImplementation.m_bMakeAsyncSS)
	{
		PIX_EVENT(async_screenshot);
		HRESULT hr;

		//	HACK: unbind RT. CopyResourcess needs src and targetr to be unbound.
		//u_setrt				( Device.dwWidth,Device.dwHeight,HW.pBaseRT,NULL,NULL,HW.pBaseZB);

		//ID3DTexture2D *pTex = 0;
		//if (RImplementation.o.dx10_msaa)
		//	pTex = rt_Generic->pSurface;
		//else
		//	pTex = rt_Color->pSurface;


		//HW.pDevice->CopyResource( t_ss_async, pTex );
		ID3DTexture2D* pBuffer;
#ifdef XR_DX12_BRIDGE
        R_CHK(HW.GetPresentationSurface(&pBuffer));
#else
		hr = HW.m_pSwapChain->GetBuffer(0, __uuidof( ID3D10Texture2D), (LPVOID*)&pBuffer);
#endif
		// TODO: this won't work in DX11 with HDR due to texture format incompat
		HW.pContext->CopyResource(t_ss_async, pBuffer);
#ifdef XR_DX12_BRIDGE
        pBuffer->Release();
#endif


		RImplementation.m_bMakeAsyncSS = false;
	}
}

float hclip(float v, float dim) { return 2.f * v / dim - 1.f; }

#ifdef XR_DX12_BRIDGE
extern int ps_r_fg_hudless_test;
extern int ps_r_fg_laser_fill;
extern int ps_r_fg_laser_fill_view;

// r_fg_laser_fill: laser beams and reflex sight reticles go into the HUD-less
// image filled from the pixels around them. Frame generation interpolates that
// image; where it differs from the presented frame it takes the frame, so the
// beams and dots are shown where they are rather than moved along the scene.
bool CRenderTarget::FgMaskWanted()
{
	if (!ps_r_fg_laser_fill || ps_r_fg_hudless_test || fg_laser_fill_state < 0) return false;
	auto* bridge = HW.PresentationBridge();
	return bridge && (ps_r_fg_laser_fill_view || bridge->NeedsFGInputs());
}

bool CRenderTarget::fg_mask_begin()
{
	if (!FgMaskWanted() || !fg_laser_fill_create()) return false;
	u_setrt(rt_fg_mask, nullptr, nullptr, HW.pBaseZB);
	if (fg_mask_frame != Device.dwFrame)
	{
		const float black[4] = {0, 0, 0, 0};
		HW.pContext->ClearRenderTargetView(rt_fg_mask->pRT, black);
		fg_mask_frame = Device.dwFrame;
	}
	RImplementation.rmNormal();
	RCache.set_CullMode(CULL_CCW);
	RCache.set_Stencil(FALSE);
	RCache.set_ColorWriteEnable();
	return true;
}

// The HUD-less image for frame generation, or null for the presentation surface
// itself. r_fg_hudless_test: a centred square, of that percentage of the screen
// height from centre to edge, filled from its border; a developer test.
// r_fg_laser_fill: the pixels in this frame's mask.
ID3DTexture2D* CRenderTarget::fg_hudless_image()
{
	auto* bridge = HW.PresentationBridge();
	if (!bridge) return nullptr;
	const bool test = ps_r_fg_hudless_test != 0;
	const bool fill = !test && ps_r_fg_laser_fill && fg_mask_frame == Device.dwFrame;
	const bool view = fill && ps_r_fg_laser_fill_view;
	if (!test && !fill) return nullptr;
	if (!view && !bridge->NeedsFGInputs()) return nullptr;
	if (test ? !fg_hudless_test_create() : !fg_laser_fill_create()) return nullptr;

	ID3DTexture2D* frame = nullptr;
	if (FAILED(HW.GetPresentationSurface(&frame)) || !frame) return nullptr;
	D3D11_TEXTURE2D_DESC desc{};
	frame->GetDesc(&desc);
	const D3DFORMAT format = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ? D3DFMT_A8R8G8B8 :
		desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM ? D3DFMT_A2R10G10B10 : D3DFMT_UNKNOWN;
	if (format == D3DFMT_UNKNOWN || desc.Width != Device.dwWidth || desc.Height != Device.dwHeight ||
		!fg_hudless_create(format))
	{
		if (reported_fg_hudless_test != -1)
			Msg("! [FG] HUD-less image not filled, presentation surface not supported: format %u, %ux%u",
				unsigned(desc.Format), desc.Width, desc.Height);
		reported_fg_hudless_test = -1;
		frame->Release();
		return nullptr;
	}
	HW.pContext->CopyResource(rt_fg_hudless[0]->pSurface, frame);

	const int w = int(Device.dwWidth), h = int(Device.dwHeight);
	u32 offset;
	FVF::TL* quad = (FVF::TL*)RCache.Vertex.Lock(4, g_combine->vb_stride, offset);
	quad[0].set(0, float(h), EPS_S, 1, 0xffffffff, 0, 1);
	quad[1].set(0, 0, EPS_S, 1, 0xffffffff, 0, 0);
	quad[2].set(float(w), float(h), EPS_S, 1, 0xffffffff, 1, 1);
	quad[3].set(float(w), 0, EPS_S, 1, 0xffffffff, 1, 0);
	RCache.Vertex.Unlock(4, g_combine->vb_stride);
	u_setrt(rt_fg_hudless[1], nullptr, nullptr, nullptr);
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);
	RCache.set_ColorWriteEnable();
	RCache.set_Geometry(g_combine);
	const int half = std::max(1, h * ps_r_fg_hudless_test / 100);
	if (test)
	{
		RCache.set_Element(s_fg_hudless_test->E[0]);
		RCache.set_c("dlss_fg_hudless_rect", float(w / 2 - half), float(h / 2 - half),
			float(w / 2 + half - 1), float(h / 2 + half - 1));
	}
	else
		RCache.set_Element(s_fg_laser_fill->E[0]);
	RCache.Render(D3DPT_TRIANGLELIST, offset, 0, 4, 0, 2);
	// r_fg_laser_fill_view: present what frame generation is given.
	if (view)
		HW.pContext->CopyResource(frame, rt_fg_hudless[1]->pSurface);
	frame->Release();
	// Back to the presentation surface for the 2D HUD, as phase_pp left it.
	u_setrt(Device.dwWidth, Device.dwHeight, HW.pBaseRT, NULL, NULL, HW.pBaseZB);

	if (test && reported_fg_hudless_test != ps_r_fg_hudless_test)
	{
		Msg("[FG test] HUD-less square filled: %dx%d px at the centre of %dx%d; %s",
			2 * half, 2 * half, w, h, fg::RuntimeVersions());
		reported_fg_hudless_test = ps_r_fg_hudless_test;
	}
	const int mode = view ? 2 : 1;
	if (fill && reported_fg_laser_fill != mode)
	{
		Msg("[FG] Laser beams and reflex reticles filled in the HUD-less image%s: %dx%d; %s",
			view ? ", presented (r_fg_laser_fill_view)" : "", w, h, fg::RuntimeVersions());
		reported_fg_laser_fill = mode;
	}
	return rt_fg_hudless[1]->pSurface;
}
#endif


// r__realistic_debug: the G-buffer and material target of the realistic shader set drawn instead of the scene
// (shader r3\xrn_debug.ps of the set). The shader lives while the renderer does: xrn_debug_release in destroy.
extern u32 ps_r__realistic_debug;
namespace
{
class CBlender_xrn_debug : public IBlender
{
public:
	virtual LPCSTR getComment() { return "xrn_debug"; }
	virtual BOOL canBeDetailed() { return FALSE; }
	virtual BOOL canBeLMAPped() { return FALSE; }
	virtual void Compile(CBlender_Compile& C)
	{
		IBlender::Compile(C);
		C.r_Pass("stub_screen_space", "xrn_debug", FALSE, FALSE, FALSE);
		C.r_dx10Texture("s_position", r2_RT_P);
		C.r_dx10Texture("s_diffuse", "$user$xrn_debug_albedo");
		C.r_dx10Texture("s_xrn_material", r2_RT_xrn_material);
		C.r_dx10Sampler("smp_nofilter");
		C.r_End();
	}
};
CBlender_xrn_debug* xrn_debug_blender = nullptr;
ref_shader xrn_debug_shader;
ref_rt xrn_debug_albedo; // copy of the G-buffer albedo at the end of the scene (rt_Color is reused afterwards)
}

void xrn_debug_release()
{
	xrn_debug_shader.destroy();
	xrn_debug_albedo.destroy();
	xr_delete(xrn_debug_blender);
}

void xrn_debug_capture(CRenderTarget& T)
{
	if (!ps_r__realistic_debug || !T.rt_Material)
		return;
	if (!xrn_debug_albedo)
		xrn_debug_albedo.create("$user$xrn_debug_albedo", T.rt_Color->dwWidth, T.rt_Color->dwHeight, T.rt_Color->fmt, 1);
	HW.pContext->CopyResource(xrn_debug_albedo->pSurface, T.rt_Color->pSurface);
}

static void xrn_debug_pass(CRenderTarget& T)
{
	if (!xrn_debug_blender)
	{
		xrn_debug_blender = xr_new<CBlender_xrn_debug>();
		xrn_debug_shader.create(xrn_debug_blender, "r3\\xrn_debug");
	}
	u32 Offset = 0;
	const u32 C = color_rgba(0, 0, 0, 255);
	const float w = float(RenderScreenWidth());
	const float h = float(RenderScreenHeight());
	ref_rt& dest_rt = T.PostprocessColor();
	T.u_setrt(dest_rt, nullptr, nullptr, nullptr);
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, T.bus_quad()->vb_stride, Offset);
	pv->set(0, h, EPS_S, 1.f, C, 0.f, 1.f); pv++;
	pv->set(0, 0, EPS_S, 1.f, C, 0.f, 0.f); pv++;
	pv->set(w, h, EPS_S, 1.f, C, 1.f, 1.f); pv++;
	pv->set(w, 0, EPS_S, 1.f, C, 1.f, 0.f); pv++;
	RCache.Vertex.Unlock(4, T.bus_quad()->vb_stride);
	RCache.set_Element(xrn_debug_shader->E[0]);
	RCache.set_c("xrn_debug_mode", float(ps_r__realistic_debug), 0.f, 0.f, 0.f);
	RCache.set_Geometry(T.bus_quad());
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
	HW.pContext->CopyResource(T.PostprocessSource()->pSurface, dest_rt->pSurface);
}

// r4_rendertarget_xrn_passes.cpp: reflected and scattered light of the realistic shader set
void xrn_passes(CRenderTarget& T);
bool xrn_own_occlusion(CRenderTarget& T);
void xrn_glow_pass(CRenderTarget& T);
void xrn_sky_pass(CRenderTarget& T); // r4_rendertarget_xrn_sky.cpp
void xrn_passes_constants(bool main_view);
bool xrn_water_on();
bool xrn_own_beams(CRenderTarget& T);
void xrn_air_sky(CRenderTarget& T, bool main_view);
void xrn_downpour(CRenderTarget& T);
void xrn_msaa_edges(CRenderTarget& T);

void CRenderTarget::phase_combine()
{
	PIX_EVENT_C(phase_combine, dx10_marker_combine);
	
	bool ssfx_PrevPos_Requiered = false;

	//	TODO: DX10: Remove half poxel offset
	bool _menu_pp = g_pGamePersistent ? g_pGamePersistent->OnRenderPPUI_query() : false;
	bus_readback_capture(ShaderBus::readback_light, rt_Accumulator->pSurface);
	phase_bus(ShaderBus::stage_lighting);

	u32 Offset = 0;
	Fvector2 p0, p1;

	// r__true_pip draws the scope view inside the game frame (IsSVPFrame() == inPass), so the shared exposure would
	// adapt twice per frame with one fTimeDelta and take in the narrow view's brightness. The stock scope frame is a
	// game frame of its own with its own fTimeDelta and keeps the stock behaviour.
	const bool scope_lum_isolated = !ps_r__true_pip_lum_legacy && Device.m_SecondViewport.singleFrame &&
		Device.m_SecondViewport.inPass;

	//*** exposure-pipeline
	if (Device.m_SecondViewport.IsSVPActive())	//--#SM+#-- +SecondVP+ Fix for screen flickering
	{
		if (t_LUM_src != rt_LUM_pool[0]->pTexture)
			t_LUM_src->surface_set(rt_LUM_pool[0]->pSurface);
		if (t_LUM_dest != rt_LUM_pool[1]->pTexture)
			t_LUM_dest->surface_set(rt_LUM_pool[1]->pSurface);
	}
	else
	{
		if (t_LUM_src != rt_LUM_pool[0]->pTexture)
			t_LUM_src->surface_set(rt_LUM_pool[0]->pSurface);
		if (t_LUM_dest != rt_LUM_pool[1]->pTexture)
			t_LUM_dest->surface_set(rt_LUM_pool[1]->pSurface);
	}

	if (RImplementation.o.ssao_hdao && RImplementation.o.ssao_ultra)
	{
		if (ps_r_ssao > 0)
		{
			PROF_EVENT("PHASE_AMBIENT_OCCLUSION", PROF_CAT(Rendering));
			xrvk::GpuPassScope gpu_pass("ao"); // r__gpu_pass_stats
			PIX_EVENT(phase_hdao);
			phase_hdao();
		}
	}
	else
	{
		if (RImplementation.o.ssao_opt_data)
		{
			xrvk::GpuPassScope gpu_pass("ao");
			PIX_EVENT(phase_downsamp);
			phase_downsamp();
			//phase_ssao();
		}
		else if (RImplementation.o.ssao_blur_on)
		{
			xrvk::GpuPassScope gpu_pass("ao");
			PIX_EVENT(phase_ssao);
			phase_ssao();
		}
	}

	// Save previus and current matrices
	Fvector2 m_blur_scale;
	{
		static Fmatrix m_saved_viewproj;

		if (!Device.m_SecondViewport.IsSVPFrame())
		{
			static Fvector3 saved_position;
			Position_previous.set(saved_position);
			saved_position.set(Device.vCameraPosition);

			Matrix_previous.mul(m_saved_viewproj, Device.mInvView);
			Matrix_current.set(Device.mProject);
			m_saved_viewproj.set(Device.mFullTransform);
		}
		float scale = ps_r2_mblur / 2.f;
		m_blur_scale.set(scale, -scale).div(12.f);
	}

	{
		// Disable when rendering SecondViewport
		if (!Device.m_SecondViewport.IsSVPFrame())
		{
			// Clear RT
			{
				PIX_EVENT(combine_clear_ssfx);
				FLOAT ColorRGBA[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
				HW.pContext->ClearRenderTargetView(rt_ssfx_temp->pRT, ColorRGBA);
				HW.pContext->ClearRenderTargetView(rt_ssfx_temp2->pRT, ColorRGBA);
			}

			if (RImplementation.o.ssfx_ao && ps_ssfx_ao.y > 0 && !xrn_own_occlusion(*this))
			{
				ssfx_PrevPos_Requiered = true;
				xrvk::GpuPassScope gpu_pass("ssfx_ao");
				phase_ssfx_ao(); // [SSFX] - New AO Phase
			}

			// the realistic set has its own reflected light and does not read this one
			if (RImplementation.o.ssfx_il && ps_ssfx_il.y > 0 && !ShaderSet::active())
			{
				xrvk::GpuPassScope gpu_pass("ssfx_il");
				PIX_EVENT(phase_ssfx_il);
				ssfx_PrevPos_Requiered = true;
				phase_ssfx_il(); // [SSFX] - New IL Phase
			}

			if (!_menu_pp)
				xrn_passes(*this);
		}
	}

	if (!_menu_pp)
		xrn_sky_pass(*this);

	// With HDR upscaler input, the scene is combined into floating-point storage
	if (DlssPostAfterUpscale())
		dlss_hdr_begin();

	FLOAT ColorRGBA[4] = {0.0f, 0.0f, 0.0f, 0.0f};
	// low/hi RTs
	if (!RImplementation.o.dx10_msaa)
	{
		PIX_EVENT(combine_clear_generic);
		HW.pContext->ClearRenderTargetView(rt_Generic_0->pRT, ColorRGBA);
		HW.pContext->ClearRenderTargetView(rt_Generic_1->pRT, ColorRGBA);
		u_setrt(rt_Generic_0, rt_Generic_1, rt_Heat, dlss::SceneDepth());	//--DSR-- HeatVision
	}
	else
	{
		PIX_EVENT(combine_clear_generic_msaa);
		HW.pContext->ClearRenderTargetView(rt_Generic_0_r->pRT, ColorRGBA);
		HW.pContext->ClearRenderTargetView(rt_Generic_1_r->pRT, ColorRGBA);
		u_setrt(rt_Generic_0_r, rt_Generic_1_r, rt_Heat, RImplementation.Target->rt_MSAADepth->pZRT);	//--DSR-- HeatVision
	}
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);

	BOOL split_the_scene_to_minimize_wait = FALSE;
	if (ps_r2_ls_flags.test(R2FLAG_EXP_SPLIT_SCENE)) split_the_scene_to_minimize_wait = TRUE;

	// draw skybox
	if (1)
	{
		xrvk::GpuPassScope gpu_pass("sky");
		PIX_EVENT(combine_sky);
		//	Moved to shader!
		//RCache.set_ColorWriteEnable					();
		//	Moved to shader!
		//RCache.set_Z(FALSE);
		g_pGamePersistent->Environment().RenderSky();

		//	Igor: Render clouds before compine without Z-test
		//	to avoid siluets. HOwever, it's a bit slower process.
		g_pGamePersistent->Environment().RenderClouds();

		//	Moved to shader!
		//RCache.set_Z(TRUE);
	}

	// 
	//if (RImplementation.o.bug)	{
	RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0xff, 0x00); // stencil should be >= 1
	if (RImplementation.o.nvstencil)
	{
		u_stencil_optimize(CRenderTarget::SO_Combine);
		RCache.set_ColorWriteEnable();
	}
	//}

	// calc m-blur matrices
	/*Fmatrix m_previous, m_current;
	Fvector2 m_blur_scale;
	{
		static Fmatrix m_saved_viewproj;

		// (new-camera) -> (world) -> (old_viewproj)
		m_previous.mul(m_saved_viewproj, Device.mInvView);
		m_current.set(Device.mProject);
		m_saved_viewproj.set(Device.mFullTransform);
		float scale = ps_r2_mblur / 2.f;
		m_blur_scale.set(scale, -scale).div(12.f);
	}*/

	// Draw full-screen quad textured with our scene image
	if (!_menu_pp)
	{
		xrvk::GpuPassScope gpu_pass("combine_1");
		PIX_EVENT_C(combine_1, dx10_marker_combine);
		// Compute params
		CEnvDescriptorMixer& envdesc = *g_pGamePersistent->Environment().CurrentEnv;
		const float minamb = 0.001f;
		Fvector4 ambclr = {
			_max(envdesc.ambient.x * 2, minamb), _max(envdesc.ambient.y * 2, minamb),
			_max(envdesc.ambient.z * 2, minamb), 0
		};
		ambclr.mul(ps_r2_sun_lumscale_amb + g_pGamePersistent->nv_shader_data.lum_factor);

		//.		Fvector4	envclr			= { envdesc.sky_color.x*2+EPS,	envdesc.sky_color.y*2+EPS,	envdesc.sky_color.z*2+EPS,	envdesc.weight					};
		Fvector4 envclr = {
			envdesc.hemi_color.x * 2 + EPS, envdesc.hemi_color.y * 2 + EPS, envdesc.hemi_color.z * 2 + EPS,
			envdesc.weight
		};

		Fvector4 fogclr = { envdesc.fog_color.x, envdesc.fog_color.y, envdesc.fog_color.z, 0 };
		envclr.x *= 2 * ps_r2_sun_lumscale_hemi;
		envclr.y *= 2 * ps_r2_sun_lumscale_hemi;
		envclr.z *= 2 * ps_r2_sun_lumscale_hemi;
		Fvector4 sunclr, sundir;

		float fSSAONoise = 2.0f;
		fSSAONoise *= tan(deg2rad(67.5f / 2.0f));
		fSSAONoise /= tan(deg2rad(Device.fFOV / 2.0f));

		float fSSAOKernelSize = 150.0f;
		fSSAOKernelSize *= tan(deg2rad(67.5f / 2.0f));
		fSSAOKernelSize /= tan(deg2rad(Device.fFOV / 2.0f));


		// sun-params
		{
			light* fuckingsun = (light*)RImplementation.Lights.sun_adapted._get();
			Fvector L_dir, L_clr;
			float L_spec;
			L_clr.set(fuckingsun->color.r, fuckingsun->color.g, fuckingsun->color.b);
			L_spec = u_diffuse2s(L_clr);
			Device.mView.transform_dir(L_dir, fuckingsun->direction);
			L_dir.normalize();

			sunclr.set(L_clr.x, L_clr.y, L_clr.z, L_spec);
			sundir.set(L_dir.x, L_dir.y, L_dir.z, 0);
		}

		/*
		// Fill VB
		//float	_w					= float(Device.dwWidth);
		//float	_h					= float(Device.dwHeight);
		//p0.set						(.5f/_w, .5f/_h);
		//p1.set						((_w+.5f)/_w, (_h+.5f)/_h );
		//p0.set						(.5f/_w, .5f/_h);
		//p1.set						((_w+.5f)/_w, (_h+.5f)/_h );

		// Fill vertex buffer
		Fvector4* pv				= (Fvector4*)	RCache.Vertex.Lock	(4,g_combine_VP->vb_stride,Offset);
		//pv->set						(hclip(EPS,		_w),	hclip(_h+EPS,	_h),	p0.x, p1.y);	pv++;
		//pv->set						(hclip(EPS,		_w),	hclip(EPS,		_h),	p0.x, p0.y);	pv++;
		//pv->set						(hclip(_w+EPS,	_w),	hclip(_h+EPS,	_h),	p1.x, p1.y);	pv++;
		//pv->set						(hclip(_w+EPS,	_w),	hclip(EPS,		_h),	p1.x, p0.y);	pv++;
		pv->set						(-1,	1,	0, 1);	pv++;
		pv->set						(-1,	-1,	0, 0);	pv++;
		pv->set						(1,		1,	1, 1);	pv++;
		pv->set						(1,		-1,	1, 0);	pv++;
		RCache.Vertex.Unlock		(4,g_combine_VP->vb_stride);
		*/

		// Fill VB
		float scale_X = float(RenderScreenWidth()) / float(TEX_jitter);
		float scale_Y = float(RenderScreenHeight()) / float(TEX_jitter);

		// Fill vertex buffer
		FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
		pv->set(-1, 1, 0, 1, 0, 0, scale_Y);
		pv++;
		pv->set(-1, -1, 0, 0, 0, 0, 0);
		pv++;
		pv->set(1, 1, 1, 1, 0, scale_X, scale_Y);
		pv++;
		pv->set(1, -1, 1, 0, 0, scale_X, 0);
		pv++;
		RCache.Vertex.Unlock(4, g_combine->vb_stride);

		dxEnvDescriptorMixerRender& envdescren = *(dxEnvDescriptorMixerRender*)(&*envdesc.m_pDescriptorMixer);

		// Setup textures
		ID3DBaseTexture* e0 = _menu_pp ? 0 : envdescren.sky_r_textures_env[0].second->surface_get();
		ID3DBaseTexture* e1 = _menu_pp ? 0 : envdescren.sky_r_textures_env[1].second->surface_get();
		t_envmap_0->surface_set(e0);
		_RELEASE(e0);
		t_envmap_1->surface_set(e1);
		_RELEASE(e1);

		// Draw
		RCache.set_Element(s_combine->E[0]);
		//RCache.set_Geometry			(g_combine_VP		);
		RCache.set_Geometry(g_combine);

		RCache.set_c("m_v2w", Device.mInvView);
		RCache.set_c("L_ambient", ambclr);

		RCache.set_c("Ldynamic_color", sunclr);
		RCache.set_c("Ldynamic_dir", sundir);

		RCache.set_c("env_color", envclr);
		RCache.set_c("fog_color", fogclr);
		xrn_passes_constants(!Device.m_SecondViewport.IsSVPFrame());

		RCache.set_c("ssao_noise_tile_factor", fSSAONoise);
		RCache.set_c("ssao_kernel_size", fSSAOKernelSize);

		if (!RImplementation.o.dx10_msaa)
			RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
		else
		{
			RCache.set_Stencil(TRUE, D3DCMP_EQUAL, 0x01, 0x81, 0);
			RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
			if (RImplementation.o.dx10_msaa_opt)
			{
				RCache.set_Element(s_combine_msaa[0]->E[0]);
				RCache.set_Stencil(TRUE, D3DCMP_EQUAL, 0x81, 0x81, 0);
				RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
			}
			else
			{
				for (u32 i = 0; i < RImplementation.o.dx10_msaa_samples; ++i)
				{
					RCache.set_Element(s_combine_msaa[i]->E[0]);
					StateManager.SetSampleMask(u32(1) << i);
					RCache.set_Stencil(TRUE, D3DCMP_EQUAL, 0x81, 0x81, 0);
					RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
				}
				StateManager.SetSampleMask(0xffffffff);
			}
			RCache.set_Stencil(FALSE, D3DCMP_EQUAL, 0x01, 0xff, 0);
		}
	}

	if (!_menu_pp)
		xrn_air_sky(*this, !Device.m_SecondViewport.IsSVPFrame());

	//Copy previous rt
	{
		PIX_EVENT(copy_generic_temp);
		if (!RImplementation.o.dx10_msaa)
			HW.pContext->CopyResource(rt_Generic_temp->pTexture->surface_peek(), rt_Generic_0->pTexture->surface_peek());
		else
			HW.pContext->CopyResource(rt_Generic_temp->pTexture->surface_peek(), rt_Generic_0_r->pTexture->surface_peek());
	}

	if (RImplementation.o.ssfx_ssr && !Device.m_SecondViewport.IsSVPFrame())
	{
		xrvk::GpuPassScope gpu_pass("ssr");
		PIX_EVENT(phase_ssfx_ssr);
		ssfx_PrevPos_Requiered = true;
		phase_ssfx_ssr(); // [SSFX] - New SSR Phase
	}

	// [SSFX] - Water SSR rendering
	if (RImplementation.o.ssfx_water && !xrn_water_on() && !Device.m_SecondViewport.IsSVPFrame())
	{
		xrvk::GpuPassScope gpu_pass("ssfx_water");
		PIX_EVENT(phase_ssfx_water);
		FLOAT ColorRGBA[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
		HW.pContext->ClearRenderTargetView(rt_ssfx_temp->pRT, ColorRGBA);
		HW.pContext->ClearRenderTargetView(rt_ssfx_temp2->pRT, ColorRGBA);

		if (!RImplementation.o.dx10_msaa)
			u_setrt(rt_ssfx_temp, 0, 0, 0);
		else
			u_setrt(rt_ssfx_temp, 0, 0, 0);

		float w = float(RenderScreenWidth());
		float h = float(RenderScreenHeight());

		// Render Scale
		// ssfx_water takes a res below 1 since 56f2a49f5 (as CnRJay's engine, which clamps the same way): a
		// viewport larger than the target, or an infinite one at 0, is invalid in Vulkan
		const float water_res = _max(ps_ssfx_water.x, 1.0f);
		set_viewport_size(HW.pContext, w / water_res, h / water_res);

		// Render Water SSR
		RCache.set_xform_world(Fidentity);
		RImplementation.GMBase.r_dsgraph_render_water_ssr();

		// Restore Viewport
		set_viewport_size(HW.pContext, w, h);

		// Save Frame
		HW.pContext->CopyResource(rt_ssfx_water->pTexture->surface_peek(), rt_ssfx_temp->pTexture->surface_peek());

		// Water SSR Blur
		{
			PIX_EVENT(phase_ssfx_water_blur);
			phase_ssfx_water_blur();
		}

		// Water waves
		{
			PIX_EVENT(phase_ssfx_water_waves);
			phase_ssfx_water_waves();
		}
	}

	if (!RImplementation.o.dx10_msaa)
		u_setrt(rt_Generic_0, 0, 0, dlss::SceneDepth());
	else
		u_setrt(rt_Generic_0_r, 0, 0, rt_MSAADepth->pZRT);

	// Final water rendering ( All the code above can be omitted if the Water module isn't installed )
	{
		xrvk::GpuPassScope gpu_pass("water");
		PIX_EVENT(render_water);
		RCache.set_xform_world(Fidentity);
		RImplementation.GMBase.r_dsgraph_render_water();
	}

	{
		if (RImplementation.o.ssfx_rain)
		{
			{
				xrvk::GpuPassScope gpu_pass("ssfx_rain");
				PIX_EVENT(phase_ssfx_rain);
				phase_ssfx_rain(); // Render a small color buffer to do the refraction and more
			}

			if (!RImplementation.o.dx10_msaa)
				u_setrt(rt_Generic_0, 0, rt_ssfx_motion_vectors, dlss::SceneDepth());
			else
				u_setrt(rt_Generic_0_r, 0, rt_ssfx_motion_vectors, rt_MSAADepth->pZRT);
		}
		if (!_menu_pp)
			xrn_downpour(*this);

		xrvk::GpuPassScope gpu_pass("rain_thunderbolts");
		PIX_EVENT(render_last);
		g_pGamePersistent->Environment().RenderLast(); // rain/thunder-bolts
	}

	/*if (ssfx_PrevPos_Requiered)
		HW.pContext->CopyResource(rt_ssfx_prevPos->pTexture->surface_peek(), rt_Position->pTexture->surface_peek());*/

	// Update rt_Generic_temp ( rain and water )
	if (RImplementation.o.ssfx_glass)
	{
		xrvk::GpuPassScope gpu_pass("glass_copy");
		PIX_EVENT(copy_glass);
		if (!RImplementation.o.dx10_msaa)
			HW.pContext->CopyResource(rt_Generic_temp->pTexture->surface_peek(), rt_Generic_0->pTexture->surface_peek());
		else
			HW.pContext->CopyResource(rt_Generic_temp->pTexture->surface_peek(), rt_Generic_0_r->pTexture->surface_peek());
	}

	// Forward rendering
	{
		xrvk::GpuPassScope gpu_pass("forward");
		PIX_EVENT(Forward_rendering);

		//--DSR-- HeatVision_start
		if (!RImplementation.o.dx10_msaa)
			u_setrt(rt_Generic_0, rt_Heat, rt_ssfx_motion_vectors, dlss::SceneDepth()); // LDR RT
		else
			u_setrt(rt_Generic_0_r, rt_Heat, rt_ssfx_motion_vectors, RImplementation.Target->rt_MSAADepth->pZRT); // LDR RT
		//--DSR-- HeatVision_end

		RCache.set_CullMode(CULL_CCW);
		RCache.set_Stencil(FALSE);
		RCache.set_ColorWriteEnable();
		//	TODO: DX10: CHeck this!
		//g_pGamePersistent->Environment().RenderClouds	();
		RImplementation.render_forward();
		if (g_pGamePersistent) g_pGamePersistent->OnRenderPPUI_main(); // PP-UI
	}
	if (RImplementation.o.ssfx_glass && !_menu_pp) // the copy above is the frame without it
		xrn_glow_pass(*this);

	//	Igor: for volumetric lights
	//	combine light volume here
	const bool volumetric = RImplementation.o.ssfx_volumetric ?
		m_bHasActiveVolumetric || m_bHasActiveVolumetric_spot : m_bHasActiveVolumetric;
	// With the post chain after reconstruction, the volumetric lights are added after it too,
	// unless sunshafts are set to go through the upscaler.
	const bool postAfterUpscale = DlssPostAfterUpscale();
	const bool sunshaftsBeforeUpscale = postAfterUpscale && ps_r_upscaler_sunshafts == UPSCALER_SUNSHAFTS_UPSCALED;
	const bool screenSpaceSunshafts = !_menu_pp && !xrn_own_beams(*this) &&
		(ps_sunshafts_mode == R2SS_SCREEN_SPACE || ps_sunshafts_mode == R2SS_COMBINE_SUNSHAFTS);
	if (volumetric && (!postAfterUpscale || sunshaftsBeforeUpscale))
		phase_combine_volumetric();

	if (!_menu_pp)
		xrn_msaa_edges(*this);

	// Perform blooming filter and distortion if needed
	RCache.set_Stencil(FALSE);

	if (RImplementation.o.dx10_msaa)
	{
		xrvk::GpuPassScope gpu_pass("msaa_resolve");
		PIX_EVENT(resolve_msaa);
		// we need to resolve rt_Generic_1 into rt_Generic_1_r
		HW.pContext->ResolveSubresource(rt_Generic_1->pTexture->surface_peek(), 0,
		                                rt_Generic_1_r->pTexture->surface_peek(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
		HW.pContext->ResolveSubresource(rt_Generic_0->pTexture->surface_peek(), 0,
		                                rt_Generic_0_r->pTexture->surface_peek(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
	}

	phase_bus(ShaderBus::stage_scene);

	bus_readback_capture(ShaderBus::readback_scene, rt_Generic_0->pSurface);
	// for msaa we need a resolved color buffer - Holger
	if (scope_lum_isolated)
	{
		// The r__true_pip scope pass adapts its own exposure one step from the main view's history (the shared
		// LUM pools, see exposure-pipeline-clear) but must not advance the main view's smoothed factors: the main
		// view of this game frame steps them once with the same fTimeDelta.
		const float bloom_factor = f_bloom_factor, luminance_adapt = f_luminance_adapt;
		xrvk::GpuPassScope gpu_pass("luminance_bloom"); // r__gpu_pass_stats: phase_bloom
		phase_bloom(); // HDR RT invalidated here
		f_bloom_factor = bloom_factor;
		f_luminance_adapt = luminance_adapt;
	}
	else
	{
		xrvk::GpuPassScope gpu_pass("luminance_bloom");
		phase_bloom(); // HDR RT invalidated here
	}

	//RImplementation.rmNormal();
	//u_setrt(rt_Generic_1,0,0,HW.pBaseZB);

	// Distortion filter
	BOOL bDistort = RImplementation.o.distortion_enabled; // This can be modified
	{
		if ((
			0 == RImplementation.GMBase.RGraph.mapStaticSorted.Distort.size() &&
			0 == RImplementation.GMBase.RGraph.mapDynamicSorted.Distort.size() &&
			0 == RImplementation.GMBase.RGraph.mapHUDSorted.Distort.size()
			) && !_menu_pp
		)		
			bDistort = FALSE;
		if (bDistort)
		{
			xrvk::GpuPassScope gpu_pass("distort");
			PIX_EVENT(render_distort_objects);
			FLOAT ColorRGBA[4] = {127.0f / 255.0f, 127.0f / 255.0f, 0.0f, 127.0f / 255.0f};
			if (!RImplementation.o.dx10_msaa)
			{
				u_setrt(rt_Generic_1, 0, 0, dlss::SceneDepth()); // Now RT is a distortion mask
				HW.pContext->ClearRenderTargetView(rt_Generic_1->pRT, ColorRGBA);
			}
			else
			{
				u_setrt(rt_Generic_1_r, 0, 0, RImplementation.Target->rt_MSAADepth->pZRT);
				// Now RT is a distortion mask
				HW.pContext->ClearRenderTargetView(rt_Generic_1_r->pRT, ColorRGBA);
			}
			RCache.set_CullMode(CULL_CCW);
			RCache.set_Stencil(FALSE);
			RCache.set_ColorWriteEnable();
			//CHK_DX(HW.pDevice->Clear	( 0L, NULL, D3DCLEAR_TARGET, color_rgba(127,127,0,127), 1.0f, 0L));
			RImplementation.GMBase.r_dsgraph_render_distort();
			if (g_pGamePersistent) g_pGamePersistent->OnRenderPPUI_PP(); // PP-UI
		}
	}

	/*
	   if( RImplementation.o.dx10_msaa )
	   {
	      // we need to resolve rt_Generic_1 into rt_Generic_1_r
	      if( bDistort )
	         HW.pDevice->ResolveSubresource( rt_Generic_1_r->pTexture->surface_peek(), 0, rt_Generic_1->pTexture->surface_peek(), 0, DXGI_FORMAT_R8G8B8A8_UNORM );
	   }
	   */
	RCache.set_Stencil(FALSE);

	// With an upscaler, reconstruct here: the rest of the post chain runs at display resolution.
	if (postAfterUpscale)
	{
		// Only scene passes read the previous positions: keep them render-sized.
		if (ssfx_PrevPos_Requiered)
			HW.pContext->CopyResource(rt_ssfx_prevPos->pTexture->surface_peek(), rt_Position->pTexture->surface_peek());
		// First in the post chain, so they can stay in the scene while the rest moves.
		if (sunshaftsBeforeUpscale && screenSpaceSunshafts)
		{
			xrvk::GpuPassScope gpu_pass("sunshafts"); PIX_EVENT(phase_sunshafts);
			phase_sunshafts();
		}
		dlss_post_upscale();
		dlss_post_effects(dlss_post_jitter.x, dlss_post_jitter.y);
		// Beams and the volumetric sun change on their own but carry the motion
		// of the scene behind them; in the upscaler's history they became grids.
		// A distortion mask now fills rt_Generic_1; it used to overwrite their
		// bloom overflow there, so skip that output.
		if (volumetric && !sunshaftsBeforeUpscale)
			phase_combine_volumetric(!bDistort);
	}

	if (screenSpaceSunshafts && !sunshaftsBeforeUpscale)
	{
		xrvk::GpuPassScope gpu_pass("sunshafts"); PIX_EVENT(phase_sunshafts);
		phase_sunshafts();
	}

	if (RImplementation.o.ssfx_fog && ps_ssfx_fog_scattering > 0)
	{
		xrvk::GpuPassScope gpu_pass("ssfx_fog");
		PIX_EVENT(phase_ssfx_fog_scattering);
		phase_ssfx_fog_scattering();
	}

	if (RImplementation.o.ssfx_motionblur && ps_ssfx_motionblur.y > 0)
	{
		xrvk::GpuPassScope gpu_pass("motion_blur");
		PIX_EVENT(phase_ssfx_motion_blur);
		phase_ssfx_motion_blur();
	}

	// With an upscaler, lenses are drawn after reconstruction (phase_dlss_scope)
	if (scope_3D_fake_enabled && !ScopeAfterUpscale())
	{
		xrvk::GpuPassScope gpu_pass("3dss_reticle");
		PIX_EVENT(phase_3DSSReticle);
		phase_3DSSReticle(); // Redotix99: for 3D Shader Based Scopes
	}
	else if (scope_3D_fake_enabled && Device.m_SecondViewport.IsSVPFrame() &&
		Device.dwFrame - g_scope_pip_3dss_frame <= 2)
	{
		// r__scope_pip_3dss with an upscaler: the lenses are drawn after reconstruction (phase_dlss_scope), but the
		// scope pass is not reconstructed: keep its frame and positions in the scope twins for them, as
		// phase_3DSSReticle does without an upscaler
		HW.pContext->CopyResource(rt_Generic_temp->pTexture->surface_peek(), rt_Generic_0->pTexture->surface_peek());
		HW.pContext->CopyResource(rt_Generic_2->pTexture->surface_peek(), rt_Position->pTexture->surface_peek());
	}

	//Compute blur textures
	if (!Device.m_SecondViewport.IsSVPFrame()) // Temp fix for blur buffer and SVP
	{
		xrvk::GpuPassScope gpu_pass("blur");
		PIX_EVENT(phase_blur);
		phase_blur();
	}

	//Compute bloom (new)
	if (RImplementation.o.ssfx_bloom)
	{
		if (!Device.m_SecondViewport.IsSVPFrame())
		{
			xrvk::GpuPassScope gpu_pass("ssfx_bloom");
			phase_ssfx_bloom();
		}
		else
			HW.pContext->ClearRenderTargetView(rt_ssfx_bloom1->pRT, ColorRGBA);
	}
	else
	{
		xrvk::GpuPassScope gpu_pass("bloom");
		PIX_EVENT(phase_pp_bloom);
		phase_pp_bloom();
	}
	
	if (ps_r2_ls_flags.test(R2FLAG_DOF))
	{
		xrvk::GpuPassScope gpu_pass("dof");
		PIX_EVENT(phase_dof);
		phase_dof();
	}

	{
		xrvk::GpuPassScope gpu_pass("lut");
		PIX_EVENT(phase_lut);
		phase_lut();
	}

	if(ps_r2_mask_control.x > 0 && !dlss::Configured())
	{
		{
			xrvk::GpuPassScope gpu_pass("gasmask");
			PIX_EVENT(phase_gasmask_dudv);
			phase_gasmask_dudv();
		}
		if (ps_r2_drops_control.x > 0)
		{
			xrvk::GpuPassScope gpu_pass("gasmask");
			PIX_EVENT(phase_gasmask_drops);
			phase_gasmask_drops();
		}
	}
	
	if(ps_r2_nightvision > 0 && !dlss::Configured())
	{
		xrvk::GpuPassScope gpu_pass("nightvision");
		PIX_EVENT(phase_nightvision);
		phase_nightvision();
	}

	//--DSR-- HeatVision_start
	if (ps_r2_heatvision > 0 && !dlss::Configured())
	{
		xrvk::GpuPassScope gpu_pass("heatvision");
		PIX_EVENT(phase_heatvision);
		phase_heatvision();
	}
	//--DSR-- HeatVision_end

	if (scope_fake_enabled && !dlss::Configured())
	{
		xrvk::GpuPassScope gpu_pass("fakescope");
		PIX_EVENT(phase_fakescope);
		phase_fakescope(); //crookr
	}

	if (ps_r__realistic_debug && rt_Material)
	{
		PIX_EVENT(xrn_debug);
		xrn_debug_pass(*this);
	}

    //SMAA
	if (ps_smaa_quality && !postAfterUpscale && !dlss::Active())
	{
        xrvk::GpuPassScope gpu_pass("smaa");
        PIX_EVENT(SMAA);
        phase_smaa();
        RCache.set_Stencil(FALSE);
    }    
	
	if (RImplementation.o.ssfx_taa && ps_ssfx_taa.x > 0 && !dlss::Configured())
	{
		xrvk::GpuPassScope gpu_pass("ssfx_taa");
		PIX_EVENT(phase_ssfx_taa);
		phase_ssfx_taa();
	}

	if (ssfx_PrevPos_Requiered && !postAfterUpscale)
	{
		PIX_EVENT(copy_prev_pos);
		HW.pContext->CopyResource(rt_ssfx_prevPos->pTexture->surface_peek(), rt_Position->pTexture->surface_peek());
	}

	// PP enabled ?
	//	Render to RT texture to be able to copy RT even in windowed mode.
	BOOL PP_Complex = u_need_PP() | (BOOL)RImplementation.m_bMakeAsyncSS;
	if (_menu_pp) PP_Complex = FALSE;

	// HOLGER - HACK
	PP_Complex = TRUE;

	// Combine everything + perform AA
	if (RImplementation.o.dx10_msaa)
	{
		if (PP_Complex) u_setrt(rt_Generic, 0, 0, dlss::SceneDepth()); // LDR RT
		else u_setrt(RenderScreenWidth(), RenderScreenHeight(), HW.pBaseRT,NULL,NULL, dlss::SceneDepth());
	}
	else
	{
		if (PP_Complex) u_setrt(rt_Color, 0, 0, dlss::SceneDepth()); // LDR RT
		else u_setrt(RenderScreenWidth(), RenderScreenHeight(), HW.pBaseRT,NULL,NULL, dlss::SceneDepth());
	}
	//. u_setrt				( Device.dwWidth,Device.dwHeight,HW.pBaseRT,NULL,NULL,HW.pBaseZB);
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);


	if (1)
	{
		xrvk::GpuPassScope gpu_pass("combine_2");
		PIX_EVENT_C(combine_2, dx10_marker_combine);
		// 
		struct v_aa
		{
			Fvector4 p;
			Fvector2 uv0;
			Fvector2 uv1;
			Fvector2 uv2;
			Fvector2 uv3;
			Fvector2 uv4;
			Fvector4 uv5;
			Fvector4 uv6;
		};

		float _w = float(RenderScreenWidth());
		float _h = float(RenderScreenHeight());
		float ddw = 1.f / _w;
		float ddh = 1.f / _h;
		p0.set(.5f / _w, .5f / _h);
		p1.set((_w + .5f) / _w, (_h + .5f) / _h);

		// Fill vertex buffer
		v_aa* pv = (v_aa*)RCache.Vertex.Lock(4, g_aa_AA->vb_stride, Offset);
		pv->p.set(EPS, float(_h + EPS), EPS, 1.f);
		pv->uv0.set(p0.x, p1.y);
		pv->uv1.set(p0.x - ddw, p1.y - ddh);
		pv->uv2.set(p0.x + ddw, p1.y + ddh);
		pv->uv3.set(p0.x + ddw, p1.y - ddh);
		pv->uv4.set(p0.x - ddw, p1.y + ddh);
		pv->uv5.set(p0.x - ddw, p1.y, p1.y, p0.x + ddw);
		pv->uv6.set(p0.x, p1.y - ddh, p1.y + ddh, p0.x);
		pv++;
		pv->p.set(EPS, EPS, EPS, 1.f);
		pv->uv0.set(p0.x, p0.y);
		pv->uv1.set(p0.x - ddw, p0.y - ddh);
		pv->uv2.set(p0.x + ddw, p0.y + ddh);
		pv->uv3.set(p0.x + ddw, p0.y - ddh);
		pv->uv4.set(p0.x - ddw, p0.y + ddh);
		pv->uv5.set(p0.x - ddw, p0.y, p0.y, p0.x + ddw);
		pv->uv6.set(p0.x, p0.y - ddh, p0.y + ddh, p0.x);
		pv++;
		pv->p.set(float(_w + EPS), float(_h + EPS), EPS, 1.f);
		pv->uv0.set(p1.x, p1.y);
		pv->uv1.set(p1.x - ddw, p1.y - ddh);
		pv->uv2.set(p1.x + ddw, p1.y + ddh);
		pv->uv3.set(p1.x + ddw, p1.y - ddh);
		pv->uv4.set(p1.x - ddw, p1.y + ddh);
		pv->uv5.set(p1.x - ddw, p1.y, p1.y, p1.x + ddw);
		pv->uv6.set(p1.x, p1.y - ddh, p1.y + ddh, p1.x);
		pv++;
		pv->p.set(float(_w + EPS), EPS, EPS, 1.f);
		pv->uv0.set(p1.x, p0.y);
		pv->uv1.set(p1.x - ddw, p0.y - ddh);
		pv->uv2.set(p1.x + ddw, p0.y + ddh);
		pv->uv3.set(p1.x + ddw, p0.y - ddh);
		pv->uv4.set(p1.x - ddw, p0.y + ddh);
		pv->uv5.set(p1.x - ddw, p0.y, p0.y, p1.x + ddw);
		pv->uv6.set(p1.x, p0.y - ddh, p0.y + ddh, p1.x);
		pv++;
		RCache.Vertex.Unlock(4, g_aa_AA->vb_stride);

		//	Set up variable


		// Draw COLOR
		if (!RImplementation.o.dx10_msaa)
		{
			if (ps_r2_ls_flags.test(R2FLAG_AA)) RCache.set_Element(s_combine->E[bDistort ? 3 : 1]);
				// look at blender_combine.cpp
			else RCache.set_Element(s_combine->E[bDistort ? 4 : 2]); // look at blender_combine.cpp
		}
		else
		{
			if (ps_r2_ls_flags.test(R2FLAG_AA)) RCache.set_Element(s_combine_msaa[0]->E[bDistort ? 3 : 1]);
				// look at blender_combine.cpp
			else RCache.set_Element(s_combine_msaa[0]->E[bDistort ? 4 : 2]); // look at blender_combine.cpp
		}
		RCache.set_c("e_barrier", ps_r2_aa_barier.x, ps_r2_aa_barier.y, ps_r2_aa_barier.z, 0);
		RCache.set_c("e_weights", ps_r2_aa_weight.x, ps_r2_aa_weight.y, ps_r2_aa_weight.z, 0);
		RCache.set_c("e_kernel", ps_r2_aa_kernel, ps_r2_aa_kernel, ps_r2_aa_kernel, 0);
		RCache.set_c("m_current", Matrix_current);
		RCache.set_c("m_previous", Matrix_previous);
		RCache.set_c("m_blur", m_blur_scale.x, m_blur_scale.y, 0, 0);
		/////lvutner		
		RCache.set_c("mask_control", ps_r2_mask_control.x, ps_r2_mask_control.y, ps_r2_mask_control.z, ps_r2_mask_control.w);

		RCache.set_c("tnmp_a", ps_r2_tnmp_a);
		RCache.set_c("tnmp_b", ps_r2_tnmp_b);
		RCache.set_c("tnmp_c", ps_r2_tnmp_c);
		RCache.set_c("tnmp_d", ps_r2_tnmp_d);
		RCache.set_c("tnmp_e", ps_r2_tnmp_e);
		RCache.set_c("tnmp_f", ps_r2_tnmp_f);
		RCache.set_c("tnmp_w", ps_r2_tnmp_w);

		RCache.set_c("tnmp_exposure", ps_r2_tnmp_exposure);
		RCache.set_c("tnmp_gamma", ps_r2_tnmp_gamma);
		RCache.set_c("tnmp_onoff", ps_r2_tnmp_onoff);

		//////////

		RCache.set_Geometry(g_aa_AA);
		RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
	}
	RCache.set_Stencil(FALSE);

	if (RImplementation.o.dx11_hdr10) {
		// TODO: we should be able to avoid a copy if both are enabled
		if (ps_r4_hdr10_bloom_on) {
			xrvk::GpuPassScope gpu_pass("hdr10_bloom");
			PIX_EVENT(phase_hdr10_bloom);
			HW.pContext->CopyResource(rt_Generic_0->pTexture->surface_peek(), rt_Color->pTexture->surface_peek());
			phase_hdr10_bloom(); // samples from rt_Generic_0, writes to rt_Color
		}
		if (ps_r4_hdr10_flare_on) {
			xrvk::GpuPassScope gpu_pass("hdr10_flare");
			PIX_EVENT(phase_hdr10_lens_flare);
			HW.pContext->CopyResource(rt_Generic_0->pTexture->surface_peek(), rt_Color->pTexture->surface_peek());
			phase_hdr10_lens_flare(); // samples from rt_Generic_0, writes to rt_Color
		}
	}

	//	if FP16-BLEND !not! supported - draw flares here, overwise they are already in the bloom target
	/* if (!RImplementation.o.fp16_blend)*/
	// With an upscaler, flares are drawn after reconstruction (phase_dlss_postprocess)
	if (ps_r2_anomaly_flags.test(R2_AN_FLAG_FLARES) && ps_r2_heatvision == 0 && !dlss::Configured()) //--DSR-- HeatVision
	{
		xrvk::GpuPassScope gpu_pass("flares");
		PIX_EVENT(render_flares);
		g_pGamePersistent->Environment().RenderFlares(); // lens-flares
	}

	phase_bus(ShaderBus::stage_post);

	//	PP-if required
	if (PP_Complex)
	{
		xrvk::GpuPassScope gpu_pass("pp");
		PIX_EVENT_C(phase_pp, dx10_marker_post);
		phase_pp();
	}

#ifdef XR_DX12_BRIDGE
    // Display-sized postprocessed scene, before the ordinary 2D HUD is drawn.
    fg::CaptureHudless(fg_hudless_image());
#elif defined(USE_VK)
    fg::CaptureHudless(); // the back buffer as it is now (FrameGenerationVK.cpp)
#endif
	//	Re-adapt luminance
	RCache.set_Stencil(FALSE);

	//*** exposure-pipeline-clear
	{
		// phase_luminance adapted pool[0] (history) into pool[1]; the swap commits it as the next history. The
		// r__true_pip scope pass keeps its result in pool[1] (the scope optics read it after this pass) and leaves
		// the history to the main view, which overwrites pool[1] and commits once per game frame.
		if (!scope_lum_isolated)
			std::swap(rt_LUM_pool[0], rt_LUM_pool[1]);
		t_LUM_src->surface_set(NULL);
		t_LUM_dest->surface_set(NULL);
	}

#ifdef DEBUG
	RCache.set_CullMode	( CULL_CCW );
	static	xr_vector<Fplane>		saved_dbg_planes;
	if (bDebug)		saved_dbg_planes= dbg_planes;
	else			dbg_planes		= saved_dbg_planes;
	if (1) for (u32 it=0; it<dbg_planes.size(); it++)
	{
		Fplane&		P	=	dbg_planes[it];
		Fvector		zero	;
		zero.mul	(P.n,P.d);
		
		Fvector             L_dir,L_up=P.n,L_right;
		L_dir.set           (0,0,1);                if (_abs(L_up.dotproduct(L_dir))>.99f)  L_dir.set(1,0,0);
		L_right.crossproduct(L_up,L_dir);           L_right.normalize       ();
		L_dir.crossproduct  (L_right,L_up);         L_dir.normalize         ();

		Fvector				p0,p1,p2,p3;
		float				sz	= 100.f;
		p0.mad				(zero,L_right,sz).mad	(L_dir,sz);
		p1.mad				(zero,L_right,sz).mad	(L_dir,-sz);
		p2.mad				(zero,L_right,-sz).mad	(L_dir,-sz);
		p3.mad				(zero,L_right,-sz).mad	(L_dir,+sz);
		RCache.dbg_DrawTRI	(Fidentity,p0,p1,p2,0xffffffff);
		RCache.dbg_DrawTRI	(Fidentity,p2,p3,p0,0xffffffff);
	}

	static	xr_vector<dbg_line_t>	saved_dbg_lines;
	if (bDebug)		saved_dbg_lines	= dbg_lines;
	else			dbg_lines		= saved_dbg_lines;
	if (1) for (u32 it=0; it<dbg_lines.size(); it++)
	{
		RCache.dbg_DrawLINE		(Fidentity,dbg_lines[it].P0,dbg_lines[it].P1,dbg_lines[it].color);
	}
#endif

	// ********************* Debug
	/*
	if (0)		{
		u32		C					= color_rgba	(255,255,255,255);
		float	_w					= float(RenderScreenWidth())/3;
		float	_h					= float(RenderScreenHeight())/3;

		// draw light-spheres
#ifdef DEBUG
		if (0) for (u32 it=0; it<dbg_spheres.size(); it++)
		{
			Fsphere				S	= dbg_spheres[it].first;
			Fmatrix				M;	
			u32				ccc		= dbg_spheres[it].second.get();
			M.scale					(S.R,S.R,S.R);
			M.translate_over		(S.P);
			RCache.dbg_DrawEllipse	(M,ccc);
			RCache.dbg_DrawAABB		(S.P,.05f,.05f,.05f,ccc);
		}
#endif
		// Draw quater-screen quad textured with our direct-shadow-map-image
		if (1) 
		{
			u32							IX=0,IY=1;
			p0.set						(.5f/_w, .5f/_h);
			p1.set						((_w+.5f)/_w, (_h+.5f)/_h );

			// Fill vertex buffer
			FVF::TL* pv					= (FVF::TL*) RCache.Vertex.Lock	(4,g_combine->vb_stride,Offset);
			pv->set						((IX+0)*_w+EPS,	(IY+1)*_h+EPS,	EPS,	1.f, C, p0.x, p1.y);	pv++;
			pv->set						((IX+0)*_w+EPS,	(IY+0)*_h+EPS,	EPS,	1.f, C, p0.x, p0.y);	pv++;
			pv->set						((IX+1)*_w+EPS,	(IY+1)*_h+EPS,	EPS,	1.f, C, p1.x, p1.y);	pv++;
			pv->set						((IX+1)*_w+EPS,	(IY+0)*_h+EPS,	EPS,	1.f, C, p1.x, p0.y);	pv++;
			RCache.Vertex.Unlock		(4,g_combine->vb_stride);

			// Draw COLOR
			RCache.set_Shader			(s_combine_dbg_0);
			RCache.set_Geometry			(g_combine);
			RCache.Render				(D3DPT_TRIANGLELIST,Offset,0,4,0,2);
		}

		// Draw quater-screen quad textured with our accumulator
		if (0)
		{
			u32							IX=1,IY=1;
			p0.set						(.5f/_w, .5f/_h);
			p1.set						((_w+.5f)/_w, (_h+.5f)/_h );

			// Fill vertex buffer
			FVF::TL* pv					= (FVF::TL*) RCache.Vertex.Lock	(4,g_combine->vb_stride,Offset);
			pv->set						((IX+0)*_w+EPS,	(IY+1)*_h+EPS,	EPS,	1.f, C, p0.x, p1.y);	pv++;
			pv->set						((IX+0)*_w+EPS,	(IY+0)*_h+EPS,	EPS,	1.f, C, p0.x, p0.y);	pv++;
			pv->set						((IX+1)*_w+EPS,	(IY+1)*_h+EPS,	EPS,	1.f, C, p1.x, p1.y);	pv++;
			pv->set						((IX+1)*_w+EPS,	(IY+0)*_h+EPS,	EPS,	1.f, C, p1.x, p0.y);	pv++;
			RCache.Vertex.Unlock		(4,g_combine->vb_stride);

			// Draw COLOR
			RCache.set_Shader			(s_combine_dbg_1);
			RCache.set_Geometry			(g_combine);
			RCache.Render				(D3DPT_TRIANGLELIST,Offset,0,4,0,2);
		}
	}
	*/
#ifdef DEBUG
	dbg_spheres.clear	();
	dbg_lines.clear		();
	dbg_planes.clear	();
#endif
	bus_readback_capture(ShaderBus::readback_backbuffer, nullptr);
}

void CRenderTarget::phase_wallmarks()
{
	// Targets
	RCache.set_RT(NULL, 2);
	RCache.set_RT(NULL, 1);
	if (!RImplementation.o.dx10_msaa)
		u_setrt(rt_Color,NULL,NULL, dlss::SceneDepth());
	else
		u_setrt(rt_Color,NULL,NULL, rt_MSAADepth->pZRT);
	// Stencil	- draw only where stencil >= 0x1
	RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0xff, 0x00);
	RCache.set_CullMode(CULL_CCW);
	RCache.set_ColorWriteEnable(D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
}

void CRenderTarget::phase_combine_volumetric(bool high)
{
	vrs_scope vrs(kVrsVolumetric);
	xrvk::GpuPassScope gpu_pass("volumetric"); // r__gpu_pass_stats
	PIX_EVENT(phase_combine_volumetric);
	u32 Offset = 0;
	// With smoothed sunshafts after reconstruction, the combine reads the volumetric
	// lights over time: already display-sized and unjittered.
	ID3DBaseTexture* raw = DlssVolumetricOverTime() ?
		dlss_volumetric_over_time(dlss_post_jitter.x, dlss_post_jitter.y) : nullptr;
	//Fvector2	p0,p1;

	//	TODO: DX10: Remove half pixel offset here

	//u_setrt(rt_Generic_0,0,0,HW.pBaseZB );			// LDR RT
	if (!RImplementation.o.dx10_msaa)
		u_setrt(rt_Generic_0, high ? rt_Generic_1 : ref_rt(), 0, dlss::SceneDepth());
	else
		u_setrt(rt_Generic_0_r, rt_Generic_1_r, 0, RImplementation.Target->rt_MSAADepth->pZRT);
	//	Sets limits to both render targets
	RCache.set_ColorWriteEnable(D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
	{
		// Fill VB
		//float scale_X = float(Device.dwWidth) / float(TEX_jitter);
		//float scale_Y = float(Device.dwHeight) / float(TEX_jitter);

		// Fill vertex buffer
		FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_combine->vb_stride, Offset);
		pv->set(-1, 1, 0, 1, 0, 0, 1); pv++;
		pv->set(-1, -1, 0, 0, 0, 0, 0); pv++;
		pv->set(1, 1, 1, 1, 0, 1, 1); pv++;
		pv->set(1, -1, 1, 0, 0, 1, 0); pv++;
		RCache.Vertex.Unlock(4, g_combine->vb_stride);

		// Draw
		RCache.set_Element(s_combine_volumetric->E[0]);
		if (raw)
			RCache.set_c("dlss_volumetric_params", 0.f, 0.f, 1.f, 0.f);
		else if (dlss_post_swapped)
			RCache.set_c("dlss_volumetric_params", dlss_post_jitter.x / float(dlss::RenderWidth()),
				dlss_post_jitter.y / float(dlss::RenderHeight()), 1.f, 0.f);
		else
			RCache.set_c("dlss_volumetric_params", 0.f, 0.f, 0.f, 0.f);
		//RCache.set_Geometry			(g_combine_VP		);
		RCache.set_Geometry(g_combine);
		RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
	}
	RCache.set_ColorWriteEnable();
	if (raw)
	{
		rt_Generic_2->pTexture->surface_set(raw);
		_RELEASE(raw);
		RCache.InvalidateTextures();
	}
}
