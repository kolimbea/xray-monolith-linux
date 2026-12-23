#include "stdafx.h"

// r4_rendertarget_xrn_passes.cpp
bool xrn_msaa_on();
ID3DDepthStencilView* xrn_scene_depth();
void xrn_msaa_resolve(CRenderTarget& T, bool early);

#include "r4_gpu_grass_cull.h"
#include "r4_texture_streamer.h"

void ssfx_terrain_heights_build();
#include "vkCore.h"
#include "../../xrCore/xr_overlay_stats.h"
#include <optional>

// r_cpu_stats: CPU zones of the scene passes on the render thread, split between the main and the scope view (the
// scope pass runs the same RenderScene). The pip zone index is the main one plus (r_pip_scene - r_scene).
#ifdef __linux__
static ::xr_cpu::zone scene_zone(::xr_cpu::zone z)
{
	return ::xr_cpu::zone(z + (Device.m_SecondViewport.inPass ? ::xr_cpu::r_pip_scene - ::xr_cpu::r_scene : 0));
}
#define XR_CPU_SCENE_SCOPE(z) ::xr_cpu::scope cpu_scene_##z(scene_zone(::xr_cpu::z))
#else
#define XR_CPU_SCENE_SCOPE(z)
#endif
#ifdef __linux__
#include "../../Common/linux/matrix_inverse.h"
#endif
#include "../../xrEngine/IGame_Persistent.h"
#include "../../xrEngine/EngineThreading.h"
#include "../xrRender/FBasicVisual.h"
#include "../xrRender/vrs_scope.h"
#include "../../xrEngine/CustomHUD.h"
#include "../../xrEngine/xr_object.h"
#include "../xrRender/SkeletonCustom.h"
#include "../../xrParticles/ParticlesAsyncManager.h"

#include "../xrRender/QueryHelper.h"

#include	"../xrRender/dxRenderDeviceRender.h"
#include "../xrRenderDX10/dx10GpuTimeline.h"
namespace xrvk { void scope_targets_made(bool made); } // vkDXGI.cpp

namespace
{
bool ui_3d_icon_atlas_active = false;
Fmatrix ui_3d_icon_project_saved;
Fmatrix ui_3d_icon_full_transform_saved;
}

#if XRCORE_PROFILER == PROFILER_OPTICK
extern CRender::_stats g_prof_stats_tagged;
#endif

void CRender::render_menu()
{
	PIX_EVENT(render_menu);
	//	Globals
	RCache.set_CullMode(CULL_CCW);
	RCache.set_Stencil(FALSE);
	RCache.set_ColorWriteEnable();

	// Main Render
	{
		Target->u_setrt(dlss::Configured() ? Target->rt_dlss_post_source : Target->rt_Generic_0, 0, 0, HW.pBaseZB);
		rmNormal();
		g_pGamePersistent->OnRenderPPUI_main(); // PP-UI
	}

	// Distort
	{
		FLOAT ColorRGBA[4] = {127.0f / 255.0f, 127.0f / 255.0f, 0.0f, 127.0f / 255.0f};
		const ref_rt& distort = dlss::Configured() ? Target->rt_dlss_post_color : Target->rt_Generic_1;
		Target->u_setrt(distort, 0, 0, HW.pBaseZB);
		HW.pContext->ClearRenderTargetView(distort->pRT, ColorRGBA);
		g_pGamePersistent->OnRenderPPUI_PP(); // PP-UI
	}

	// Actual Display
	Target->u_setrt(RenderScreenWidth(), RenderScreenHeight(), HW.pBaseRT,NULL,NULL, dlss::SceneDepth());
	RCache.set_Shader(Target->s_menu);
	RCache.set_Geometry(Target->g_menu);

	Fvector2 p0, p1;
	u32 Offset;
	auto C = color_rgba(255, 255, 255, 255);
	float _w = float(RenderScreenWidth());
	float _h = float(RenderScreenHeight());
	float d_Z = EPS_S;
	float d_W = 1.f;
	p0.set(.5f / _w, .5f / _h);
	p1.set((_w + .5f) / _w, (_h + .5f) / _h);

	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, Target->g_menu->vb_stride, Offset);
	pv->set(EPS, float(_h + EPS), d_Z, d_W, C, p0.x, p1.y);
	pv++;
	pv->set(EPS, EPS, d_Z, d_W, C, p0.x, p0.y);
	pv++;
	pv->set(float(_w + EPS), float(_h + EPS), d_Z, d_W, C, p1.x, p1.y);
	pv++;
	pv->set(float(_w + EPS), EPS, d_Z, d_W, C, p1.x, p0.y);
	pv++;
	RCache.Vertex.Unlock(4, Target->g_menu->vb_stride);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}

extern u32 g_r;

// r__vrs 256: more than about 100 degrees a second, a pixel of the picture runs over dozens of others in a frame
static bool view_turns_fast()
{
	static Fvector before = {0.f, 0.f, 1.f};
	static u32 frame = 0;
	static bool fast = false;
	if (frame != Device.dwFrame && !Device.m_SecondViewport.IsSVPFrame())
	{
		const float turn = acosf(clampr(before.dotproduct(Device.vCameraDirection), -1.f, 1.f));
		fast = Device.fTimeDelta > EPS_S && turn / Device.fTimeDelta > 1.75f;
		before = Device.vCameraDirection;
		frame = Device.dwFrame;
	}
	return fast && !Device.m_SecondViewport.IsSVPFrame();
}
void xrn_load_update();
void xrn_steps_update();
void xrn_probes_update(const xr_set<light*>& lights); // r4_rendertarget_xrn_probes.cpp
extern bool xrn_contact_shadows(bool sun); // r4_rendertarget_xrn_passes.cpp

void CRender::Render()
{
	// r__gpu_pass_stats: takes the switch over and closes "outside_scene" of the previous frame
	xrvk::gpu_pass_frame();
	// r__true_pip: the scope view renders inside this frame (RenderScopePass), with or without an upscaler
	Device.m_SecondViewport.singleFrame = ps_r__true_pip != 0;
	PIX_EVENT_C(CRender_Render, dx10_marker_frame);
	dx10_annotate_frame();
	dlss::EndScene();
	GMBase.RGraph.mapHUDNativeUi.clear(); // Never retain packets across views/menu/reset.
	GMBase.RGraph.mapDlssEffects.clear();
	GMBase.RGraph.mapDlssHudEffects.clear();
	GMBase.RGraph.hasNativeHudAttachments = false;
	// 3D scope packets are drained only by the pass that draws them (render_Reticle / phase_dlss_scope); a frame
	// that skips it (thermal / other scope mode, upscaler path change) left them for a later frame, whose scope pass
	// then drew packets of destroyed objects (tester crash v0.2.7: SIGSEGV in r_dsgraph_render_ScopeSorted after
	// "scope flir -> none"). Start every frame with empty scope queues.
	GMBase.RGraph.mapScopeHUD.clear();
	GMBase.RGraph.mapScopeCamAttached.clear();
	GMBase.RGraph.mapScopeHUDSorted.clear();
	GMBase.RGraph.mapScopeCamAttachedSorted.clear();
	// XR_TEX_STREAM: commit finished mip promotions / demotions once per main frame, before anything binds textures
	if (CTextureStreamer::Instance().Active() && !Device.m_SecondViewport.inPass)
	{
		static Fvector s_last_cam = {0.f, 0.f, 0.f};
		static bool s_have_cam = false;
		if (s_have_cam && s_last_cam.distance_to_sqr(Device.vCameraPosition) > 100.f * 100.f)
			CTextureStreamer::Instance().NotifyCameraTeleport(Device.dwFrame);
		s_last_cam = Device.vCameraPosition;
		s_have_cam = true;
		CTextureStreamer::Instance().Update(Device.dwFrame);
	}
	CDSGraphManager::bus_live_bits = ShaderBus::mask_live_bits(&CDSGraphManager::bus_layer_bits, &CDSGraphManager::bus_hidden_bits, &CDSGraphManager::bus_forward_bits);
	// tagged world items keep their queue 0 packets for the mask pass after the scene
	GMBase.bus_mask_on = CDSGraphManager::bus_live_bits && Target->rt_bus_mask && !Device.m_SecondViewport.IsSVPFrame();
	if (!GMBase.bus_mask_on || !Target->rt_bus_mask_layer)
		CDSGraphManager::bus_layer_bits = 0;
	if (!GMBase.bus_mask_on || !Target->rt_bus_cover_mask)
	{
		CDSGraphManager::bus_hidden_bits = 0;
		CDSGraphManager::bus_forward_bits = 0;
	}

	rmNormal();

	bool _menu_pp = g_pGamePersistent ? g_pGamePersistent->OnRenderPPUI_query() : false;
	if (_menu_pp)
	{
		dlss::EndScene(true);
		render_menu();
		return;
	};

	IMainMenu* pMainMenu = g_pGamePersistent ? g_pGamePersistent->m_pMainMenu : 0;
	bool bMenu = pMainMenu ? pMainMenu->CanSkipSceneRendering() : false;

	if (!(g_pGameLevel && g_hud)
		|| bMenu)
	{
		dlss::EndScene(true);
		Target->u_setrt(RenderScreenWidth(), RenderScreenHeight(), HW.pBaseRT,NULL,NULL, dlss::SceneDepth());
		return;
	}

	if (m_bFirstFrameAfterReset)
	{
		for (light* L : v_all_lights)//critical!!!
			L->m_moving_frames = 0;

		m_bFirstFrameAfterReset = false;
		return;
	}

	if (!Device.m_SecondViewport.IsSVPFrame())
	{
		xrn_steps_update();
		xrn_load_update();
		xrn_probes_update(v_all_lights);
	}

	if ((Device.dwFrame % (u32)ps_r__tex_evict_interval) == 0)
		dxRenderDeviceRender::Instance().Resources->EvictStalledTextures();
	dxRenderDeviceRender::Instance().Resources->PromoteStagedTextures();

	//.	VERIFY					(g_pGameLevel && g_pGameLevel->pHUD);

	dlss::BeginScene();
	// r__svp_twin_test: the whole scene goes through the scope twins at full size; any target the
	// twins miss or any cached view shows up as a difference against r__svp_twin_test 0
	const bool twin_test = ps_r__svp_twin_test != 0;
	if (twin_test)
	{
		const u32 w = dlss::RenderWidth(), h = dlss::RenderHeight();
		if (!svp_rts.Matches(Target, w, h, 1.f))
			svp_rts.Build(Target, w, h, 1.f);
		if (svp_rts.Built())
			svp_rts.Swap();
	}
	Target->phase_bus(ShaderBus::stage_frame);

	bool scope_shown = false;
	if (Device.m_SecondViewport.singleFrame && Device.m_SecondViewport.IsSVPActive() && !twin_test)
		scope_shown = RenderScopePass() && ps_r__svp_show;
	if (!scope_shown)
	{
		// a hidden scope frame of the stock mode (r__true_pip 0) is grouped like the true PiP scope pass
		const bool stock_scope_frame = !Device.m_SecondViewport.singleFrame && Device.m_SecondViewport.IsSVPFrame();
		if (stock_scope_frame)
			xrvk::gpu_pass_begin("pip");
		RenderScene();
		if (stock_scope_frame)
			xrvk::gpu_pass_end();
	}

	xrvk::scope_targets_made(svp_rts.Built());
	if (svp_rts.Swapped())
		svp_rts.Swap();
	else if (!twin_test && !Device.m_SecondViewport.singleFrame && svp_rts.Built())
		svp_rts.Destroy(); // kept while r__true_pip is on: built once on the first aim
	// r__gpu_pass_stats: what the GPU runs from here to the next frame's Render (post after the upscale, the HUD and
	// UI scopes of xrGame, then whatever the next frame draws before its scene); gpu_pass_frame() closes it
	xrvk::gpu_pass_begin("outside_scene");

#if XRCORE_PROFILER == PROFILER_OPTICK
	// Counts since the last tag, the stats screen zeroes these counters
	PROF_TAG("lights visible", stats.l_visible - g_prof_stats_tagged.l_visible);
	PROF_TAG("lights shadowed", stats.ls_shadowed_rendered - g_prof_stats_tagged.ls_shadowed_rendered);
	PROF_TAG("occlusion queries", stats.o_queries - g_prof_stats_tagged.o_queries);
	PROF_TAG("occlusion culled", stats.o_culled - g_prof_stats_tagged.o_culled);
	g_prof_stats_tagged = stats;
#endif
}
#include "../xrRender/CHudInitializer.h"

// r__pip_static_clip (diagnostic; r__dsgraph_render.cpp counts the draws and never skips one)
extern int ps_r__pip_static_clip;
void pip_static_clip_arm(const CDSGraphManager* graph, const Fmatrix& xform, const Fvector4& ndc);
void pip_static_clip_disarm(u32& draws, u32& eligible, u32& outside);

namespace
{
// size of mip 0 of a single-layer 2D target, the only views whose extent is the texture's
bool pip_static_clip_texture_size(ID3D11View* view, u32& w, u32& h)
{
	ID3D11Resource* res = nullptr;
	view->GetResource(&res);
	if (!res)
		return false;
	D3D11_TEXTURE2D_DESC desc{};
	static_cast<ID3D11Texture2D*>(res)->GetDesc(&desc); // as u_setrt reads the depth target's size
	_RELEASE(res);
	w = desc.Width, h = desc.Height;
	return desc.ArraySize <= 1;
}

bool pip_static_clip_target_size(ID3D11RenderTargetView* rt, u32 w, u32 h)
{
	D3D11_RENDER_TARGET_VIEW_DESC d{};
	rt->GetDesc(&d);
	if (!(d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMS ||
		(d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D && d.Texture2D.MipSlice == 0)))
		return false;
	u32 tw, th;
	return pip_static_clip_texture_size(rt, tw, th) && tw == w && th == h;
}

bool pip_static_clip_depth_size(ID3D11DepthStencilView* zb, u32 w, u32 h)
{
	D3D11_DEPTH_STENCIL_VIEW_DESC d{};
	zb->GetDesc(&d);
	if (!(d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMS ||
		(d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2D && d.Texture2D.MipSlice == 0)))
		return false;
	u32 tw, th;
	return pip_static_clip_texture_size(zb, tw, th) && tw == w && th == h;
}

// r__pip_static_clip: totals over 600 consecutive scope passes counted with the switch on. A scope pass with it off
// discards the incomplete window, so a logged window never spans a change of the switch.
struct
{
	u32 passes = 0, clipped = 0, armed = 0, draws = 0, eligible = 0, outside = 0;
} s_pip_static_clip_stats;
} // namespace

// The scope pass's static opaque G-buffer submission (after phase_scene_begin): when its draws are scissored to the
// lens box (r__scope_scissor), r__dsgraph_render.cpp counts those wholly outside it (all are still drawn). The
// rendering-scope scissor of vkContext applies only to a render area of exactly clip_size, and the render area is
// the smallest bound attachment, so every bound target must be that size; the box test needs the scope pass's own
// view-projection and the viewport the draws map through. Anything else is not tested.
static bool pip_static_clip_begin(const CDSGraphManager* graph)
{
	if (!Device.m_SecondViewport.inPass)
		return false;
	auto& st = s_pip_static_clip_stats;
	if (!ps_r__pip_static_clip)
	{
		st = {}; // switched off: the next window starts from zero
		return false;
	}
	++st.passes;
	const xrvk::Core* vk = xrvk::core();
	if (!(vk->clip_gen & 1))
		return false;
	++st.clipped;
	const u32 w = vk->clip_size.width, h = vk->clip_size.height;
	const VkRect2D k = vk->clip_rect;
	if (!w || !h || !k.extent.width || !k.extent.height)
		return false;
	// the targets the next draw binds (RCache applies them lazily); at least one, none of another size
	bool any = false;
	for (u32 i = 0; i < XR_RT_SLOTS; ++i)
		if (ID3DRenderTargetView* rt = RCache.get_RT(i))
		{
			if (!pip_static_clip_target_size(rt, w, h))
				return false;
			any = true;
		}
	if (ID3DDepthStencilView* zb = RCache.get_ZB())
	{
		if (!pip_static_clip_depth_size(zb, w, h))
			return false;
		any = true;
	}
	if (!any)
		return false;
	// the scope pass's projection (a perspective one) and view, as RCache hands them to the static draws
	const Fmatrix& P = RCache.xforms.m_p;
	const Fmatrix& VP = RCache.xforms.m_vp;
	if (P._34 != 1.f || P._44 != 0.f || P._14 != 0.f || P._24 != 0.f)
		return false;
	const float* a = &VP._11;
	const float* b = &Device.mFullTransform._11;
	for (int i = 0; i < 16; ++i)
		if (!(_abs(a[i] - b[i]) <= 1e-4f * (1.f + _abs(b[i]))))
			return false;
	// the viewport vkContext maps clip space through (none set: the whole render area)
	D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
	UINT n = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
	HW.pContext->RSGetViewports(&n, vp);
	const D3D11_VIEWPORT v = n ? vp[0] : D3D11_VIEWPORT{0.f, 0.f, float(w), float(h), 0.f, 1.f};
	if (!(v.Width > 0.f && v.Height > 0.f))
		return false;
	// every pixel centre the scissor passes lies in [left + 0.5, right - 0.5]; 4 pixels more on each side hold
	// sub-pixel jitter that shaders add in clip space (ssfx_jitter, upscaler jitter), sample positions and rounding
	const float m = 4.f;
	const float l = float(k.offset.x) - m, r = float(k.offset.x + int32_t(k.extent.width)) + m;
	const float t = float(k.offset.y) - m, bt = float(k.offset.y + int32_t(k.extent.height)) + m;
	// D3D11 viewport, y down: px = X + (x + 1) W / 2, py = Y + (1 - y) H / 2 (vkContext flips Vulkan's y to match)
	const Fvector4 ndc = {(l - v.TopLeftX) / v.Width * 2.f - 1.f, (r - v.TopLeftX) / v.Width * 2.f - 1.f,
		1.f - (bt - v.TopLeftY) / v.Height * 2.f, 1.f - (t - v.TopLeftY) / v.Height * 2.f};
	pip_static_clip_arm(graph, VP, ndc);
	++st.armed;
	return true;
}

static void pip_static_clip_end(bool armed)
{
	auto& st = s_pip_static_clip_stats;
	if (armed)
	{
		u32 draws, eligible, outside;
		pip_static_clip_disarm(draws, eligible, outside);
		st.draws += draws, st.eligible += eligible, st.outside += outside;
	}
	if (!ps_r__pip_static_clip)
	{
		st = {}; // switched off between begin and end: drop the window
		return;
	}
	if (st.passes < 600)
		return;
	// candidates only: no draw is skipped (skipped is always 0 until vertex shader bounds can be verified)
	Msg("* [SVP] static clip (count only): %u scope passes, scissor on %u (%.1f%%), tested %u; static draws %u, "
		"eligible %u, outside candidates %u (%.1f%% of draws, %.1f per tested pass), skipped 0",
		st.passes, st.clipped, 100.f * st.clipped / st.passes, st.armed, st.draws, st.eligible, st.outside,
		st.draws ? 100.f * st.outside / st.draws : 0.f, st.armed ? float(st.outside) / st.armed : 0.f);
	st = {};
}

extern int g_scope_recoil_trace;

// The scene of one view: gbuffer, shadows, lights, combine and post-process into the base target.
void CRender::RenderScene()
{
	XR_CPU_SCENE_SCOPE(r_scene);
	if (g_scope_recoil_trace)
	{
		const auto jitter = dlss::RasterJitter();
		const int taa = !dlss::Configured() && o.ssfx_taa && ps_ssfx_taa.x > 0 ? int(Device.dwFrame % 4) : -1;
		const auto& dir = Device.vCameraDirection;
		Msg("* [scope_recoil] view logical=%u render=%u svp=%d pip=%d fov=%.3f axis=%.7f,%.7f,%.7f up_jitter_px=%.6f,%.6f taa_phase=%d",
			Core.dwFrame, Device.dwFrame, Device.m_SecondViewport.IsSVPFrame(), Device.m_SecondViewport.singleFrame,
			Device.fFOV, dir.x, dir.y, dir.z, jitter.x, jitter.y, taa);
	}
	// Configure
	RImplementation.o.distortion = FALSE; // disable distorion
	Fcolor sun_color = ((light*)Lights.sun_adapted._get())->color;
	BOOL bSUN = ps_r2_ls_flags.test(R2FLAG_SUN) && (u_diffuse2s(sun_color.r, sun_color.g, sun_color.b)>EPS) && !Core.ParamsData.test(ECoreParams::r4_dev);
	if (o.sunstatic) bSUN = FALSE;
	// Msg						("sstatic: %s, sun: %s",o.sunstatic?;"true":"false", bSUN?"true":"false");

	// HOM
	ViewBase.CreateFromMatrix(Device.mFullTransform, FRUSTUM_P_LRTB + FRUSTUM_P_FAR);
#ifdef __linux__
	std::optional<::xr_cpu::scope> cpu_vis(std::in_place, scene_zone(::xr_cpu::r_vis)); // HOM, traversal, captures
#endif
    HOM.MT_RENDER();

	// r__gpu_pass_stats: terrain heights, target clears, sky motion vectors (ends before the G-buffer)
	xrvk::gpu_pass_begin("prepare");
	ssfx_terrain_heights_build();
	Target->phase_scene_prepare();


	//******* Main calc - DEFERRER RENDERER
	phase = PHASE_NORMAL;
	
	/*if (RImplementation.o.ssfx_core) // SSS23: DEPRECATED
	{
		// HUD Masking rendering
		FLOAT ColorRGBA[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
		HW.pContext->ClearRenderTargetView(Target->rt_ssfx_hud->pRT, ColorRGBA);

		Target->u_setrt(Target->rt_ssfx_hud, NULL, NULL, dlss::SceneDepth());
		r_dsgraph_render_hud(true);

		// Reset Depth
		HW.pContext->ClearDepthStencilView(dlss::SceneDepth(), D3D_CLEAR_DEPTH, 1.0f, 0);
	}*/

    if (bSUN)
        render_sun_cascades_begin();
    GMBase.traverse(RImplementation.pLastSector, ViewBase, Device.vCameraPosition, Device.mFullTransform);
    GMBase.r_dsgraph_capture_static();
    GMBase.r_dsgraph_capture_dynamic();
#ifdef __linux__
    cpu_vis.reset();
#endif

    if (RImplementation.o.ssfx_motionvectors)
    {
        PIX_EVENT(DEFER_SKY_MVECTORS);
        Target->u_setrt(RenderScreenWidth(), RenderScreenHeight(), 0, 0, Target->rt_ssfx_motion_vectors->pRT, 0);

        FLOAT ColorRGBA[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        HW.pContext->ClearRenderTargetView(Target->rt_ssfx_motion_vectors->pRT, ColorRGBA);

        RCache.set_Stencil(FALSE);
        g_pGamePersistent->Environment().RenderSky(true);

        RCache.Index.Flush();
        RCache.Vertex.Flush();

        RCache.set_xform_world(Fidentity);
    }

	if (ps_r2_ls_flags.test(R2FLAG_TERRAIN_PREPASS))
	{
		Target->u_setrt(RenderScreenWidth(), RenderScreenHeight(), NULL, NULL, NULL, !RImplementation.o.dx10_msaa ? xrn_scene_depth() : Target->rt_MSAADepth->pZRT);
	}

	xrvk::gpu_pass_end(); // prepare
	//******* Main render :: PART-0	-- first
	xrvk::gpu_pass_begin("gbuffer");
	{
		XR_CPU_SCENE_SCOPE(r_gbuffer);
		PIX_EVENT_C(DEFER_PART0_SPLIT, dx10_marker_gbuffer);
		// level, SPLIT
		Target->phase_scene_begin();
		const bool static_clip = pip_static_clip_begin(&GMBase); // r__pip_static_clip, scope pass only
		vrs_scope turning(view_turns_fast() && !xrn_msaa_on() ? kVrsTurn : 0);
		GMBase.r_dsgraph_render_static(0);
		turning.end();
		pip_static_clip_end(static_clip);
		if (GMBase.bus_mask_runs())
			GMBase.r_dsgraph_bus_keep_xforms();
		GMBase.r_dsgraph_render_dynamic(0, !GMBase.bus_mask_runs());
		Target->disable_aniso();
	}

	// they read the scene as it is without weapon and hands
	if (scope_3D_fake_enabled || o.ssfx_special_pos)
		xrn_msaa_resolve(*Target, true);

	//  Redotix99: for 3D Shader Based Scopes 	
	if (scope_3D_fake_enabled)
	{
		PIX_EVENT(DEFER_SCOPE_ZB_COPY);
		ID3D11Resource* zbuffer_res;
		dlss::SceneDepth()->GetResource(&zbuffer_res);
		HW.pContext->CopyResource(RImplementation.Target->rt_tempzb->pSurface, zbuffer_res);
		zbuffer_res->Release();
	}
	xrvk::gpu_pass_end(); // gbuffer

	if (RImplementation.o.dx10_msaa)
		RCache.set_ZB(RImplementation.Target->rt_MSAADepth->pZRT);

	{
		xrvk::GpuPassScope gpu_pass("light_occlusion_queries");
		PIX_EVENT(DEFER_TEST_LIGHT_VIS);
		//******* Occlusion testing of volume-limited light-sources
		Target->phase_occq();
		LP_normal.clear();
		LP_pending.clear();
		GMBase.r_dsgraph_capture_lights();
	}

	//******* Main render :: PART-1 (second)
	{
		xrvk::GpuPassScope gpu_pass("gbuffer_hud_lods_grass");
		XR_CPU_SCENE_SCOPE(r_gbuffer);
		PIX_EVENT_C(DEFER_PART1_SPLIT, dx10_marker_gbuffer);
		// level
		Target->phase_scene_begin();
		GMBase.r_dsgraph_capture_hud();
		if (dlss::Configured()) GMBase.r_dsgraph_extract_native_ui();
		if (Target->DlssEffectsAfterUpscale()) GMBase.r_dsgraph_extract_dlss_effects();
#ifdef XR_DX12_BRIDGE
		if (Target->FgMaskWanted()) GMBase.r_dsgraph_extract_fg_reticles();
#endif
		// SSS24: accum holds the depth without HUD for ssfx_special_pos (its engine copies it here)
		if (o.ssfx_special_pos)
			HW.pContext->CopyResource(Target->rt_Accumulator->pTexture->surface_peek(), Target->rt_Position->pTexture->surface_peek());
		GMBase.r_dsgraph_render_hud();
		GMBase.r_dsgraph_render_lods(true,true);
		{
			vrs_scope turning(view_turns_fast() && !xrn_msaa_on() ? kVrsTurn : 0);
			if (Details) Details->Render();
		}
		Target->phase_scene_end();
		// XR_GRASS_GPU_CULL: Hi-Z pyramid of this frame's G-buffer depth for the next frame's grass cull (only built
		// while a main-view cull consumes it), and the culler's periodic log
		if (!Device.m_SecondViewport.inPass && CGpuGrassCuller::Mode())
			CGpuGrassCuller::Instance().FrameEnd(Target->rt_Position->pTexture->get_SRView(), Target->rt_Position->dwWidth,
				Target->rt_Position->dwHeight, o.dx10_msaa);
		if (GMBase.bus_mask_runs()) GMBase.r_dsgraph_render_bus_mask();
	}

	// Wall marks
	if (Wallmarks)
	{
		xrvk::GpuPassScope gpu_pass("wallmarks");
		PIX_EVENT(DEFER_WALLMARKS);
		Target->phase_wallmarks();

		Wallmarks->Render(); // wallmarks has priority as normal geometry
	}

	// full screen pass to mark msaa-edge pixels in highest stencil bit
	if (RImplementation.o.dx10_msaa)
	{
		xrvk::GpuPassScope gpu_pass("msaa_edges");
		PIX_EVENT(MARK_MSAA_EDGES);
		Target->mark_msaa_edges();
	}

	if (o.ssfx_special_pos)
	{
		xrvk::GpuPassScope gpu_pass("ssfx_special_pos");
		PIX_EVENT(phase_ssfx_special_pos);
		Target->phase_ssfx_special_pos();
	}

	//	TODO: DX10: Implement DX10 rain.
	if (ps_r2_ls_flags.test(R3FLAG_DYN_WET_SURF))
	{
		xrvk::GpuPassScope gpu_pass("rain");
		PIX_EVENT(DEFER_RAIN);
		render_rain();
	}

	Target->phase_bus(ShaderBus::stage_gbuffer);

	{
		// Save previus and current matrices
		{
			static Fmatrix mm_saved_viewproj;

			if (!Device.m_SecondViewport.IsSVPFrame())
			{
				Target->Matrix_previous.mul(mm_saved_viewproj, Device.mInvView);
				Target->Matrix_current.set(Device.mProject);
				mm_saved_viewproj.set(Device.mFullTransform);
			}
		}

		if (RImplementation.o.ssfx_sss && !Device.m_SecondViewport.IsSVPFrame())
		{
			xrvk::GpuPassScope gpu_pass("ssfx_sss");
			static bool sss_rendered = true, sss_extended_rendered = true; // an effect off from the start needs a white buffer too

			// SSS Shadows
			if (ps_ssfx_sss_quality.z > 0 && xrn_contact_shadows(true))
			{
				PIX_EVENT(phase_ssfx_sss);
				Target->phase_ssfx_sss();
				sss_rendered = true;
			}
			else
			{
				if (sss_rendered) // Clear buffer
				{
					sss_rendered = false;
					FLOAT ColorRGBA[4] = { 1,1,1,1 };
					HW.pContext->ClearRenderTargetView(Target->rt_ssfx_sss->pRT, ColorRGBA);
				}
			}

			if (ps_ssfx_sss_quality.w > 0 && xrn_contact_shadows(false))
			{
				// Extra lights
				PIX_EVENT(phase_ssfx_sss_ext);
				Target->phase_ssfx_sss_ext(RImplementation.LP_normal);
				sss_extended_rendered = true;
			}
			else
			{
				if (sss_extended_rendered) // Clear buffer
				{
					sss_extended_rendered = false;
					FLOAT ColorRGBA[4] = { 1,1,1,1 };
					HW.pContext->ClearRenderTargetView(Target->rt_ssfx_sss_tmp->pRT, ColorRGBA);
				}
			}
		}
	}

	// Directional light - fucking sun
	if (bSUN) //bSUN && Device.dwFrame & 1 --Delayed sun update. Worth to check it in future
	{
		// R_sun.cpp splits it into sun/smap and sun/accum per cascade
		xrvk::GpuPassScope gpu_pass("sun");
		XR_CPU_SCENE_SCOPE(r_sun);
		PIX_EVENT_C(DEFER_SUN, dx10_marker_lights);
		RImplementation.stats.l_visible ++;
		render_sun_cascades();
		Target->increment_light_marker();
		Target->accum_direct_blend();
	}

	phase = PHASE_NORMAL;

	{
		xrvk::GpuPassScope gpu_pass("emissive");
		PIX_EVENT_C(DEFER_SELF_ILLUM, dx10_marker_lights);
		Target->phase_accumulator();
		// Render emissive geometry, stencil - write 0x0 at pixel pos
		RCache.set_xform_project(Device.mProject);
		RCache.set_xform_view(Device.mView);
		// Stencil - write 0x1 at pixel pos - 
		if (!RImplementation.o.dx10_msaa)
			RCache.set_Stencil(TRUE, D3DCMP_ALWAYS, 0x01, 0xff, 0xff, D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE,
			                   D3DSTENCILOP_KEEP);
		else
			RCache.set_Stencil(TRUE, D3DCMP_ALWAYS, 0x01, 0xff, 0x7f, D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE,
			                   D3DSTENCILOP_KEEP);
		//RCache.set_Stencil				(TRUE,D3DCMP_ALWAYS,0x00,0xff,0xff,D3DSTENCILOP_KEEP,D3DSTENCILOP_REPLACE,D3DSTENCILOP_KEEP);
		RCache.set_CullMode(CULL_CCW);
		RCache.set_ColorWriteEnable();
		GMBase.r_dsgraph_render_emissive(RImplementation.o.ssfx_bloom ? false : true);
	}

	// XR_PIP_SCALE: rt_ssfx_bloom_emissive is shared with the main view at its size, not mirrored: a scaled scope
	// pass would bind it with its smaller depth. Nothing reads it there (the scope view skips phase_ssfx_bloom).
	if (RImplementation.o.ssfx_bloom && !dlss::SecondViewScaled())
	{
		xrvk::GpuPassScope gpu_pass("emissive");
		PIX_EVENT(DEFER_EMISSIVE_BLOOM);
		// Render Emissive on `rt_ssfx_bloom_emissive`
		FLOAT ColorRGBA[4] = { 0,0,0,0 };
		HW.pContext->ClearRenderTargetView(Target->rt_ssfx_bloom_emissive->pRT, ColorRGBA);
		Target->u_setrt(Target->rt_ssfx_bloom_emissive, NULL, NULL, !RImplementation.o.dx10_msaa ? dlss::SceneDepth() : Target->rt_MSAADepth->pZRT);
		// Keep regular HUD geometry out of the emissive target. It is already
		// present in the scene texture sampled by the bloom build pass; drawing it
		// here again treats every strict-sorted HUD surface as an emissive source.
		GMBase.r_dsgraph_render_emissive(true, false);
	}

	// Lighting, non dependant on OCCQ
	{
		// lights_render.cpp splits it into lights/smap, lights/accum and lights/accum/volumetric
		xrvk::GpuPassScope gpu_pass("lights");
		XR_CPU_SCENE_SCOPE(r_lights);
		PIX_EVENT_C(DEFER_LIGHT_NO_OCCQ, dx10_marker_lights);
		Target->phase_accumulator();
		render_lights(LP_normal);
	}

	// Lighting, dependant on OCCQ
	{
		xrvk::GpuPassScope gpu_pass("lights");
		XR_CPU_SCENE_SCOPE(r_lights);
		PIX_EVENT_C(DEFER_LIGHT_OCCQ, dx10_marker_lights);
		render_lights(LP_pending);
	}

	{
		if (RImplementation.o.ssfx_volumetric)
		{
			xrvk::GpuPassScope gpu_pass("ssfx_volumetric_blur");
			PIX_EVENT(phase_ssfx_volumetric_blur);
			Target->phase_ssfx_volumetric_blur();
		}
	}

	phase = PHASE_NORMAL;

	// Postprocess
	{
		// r4_rendertarget_phase_combine.cpp splits it (ao, ssr, water, forward, volumetric, bloom, sunshafts, post...)
		xrvk::GpuPassScope gpu_pass("combine");
		XR_CPU_SCENE_SCOPE(r_combine);
		PIX_EVENT_C(DEFER_LIGHT_COMBINE, dx10_marker_lights);
		render_sun_cascades_wait();
		Target->phase_combine();
	}

	if (Details)
		Details->details_clear();
}

// r__true_pip: the scope view is drawn inside this frame, before the main view whose lens shaders
// sample it (rtSVP), instead of every other frame being a hidden scope frame. The scene renders into
// the scope twins of the screen-size targets, so the main view's targets and histories stay intact.
// After TheLostInPlace's xray-monolith-pip (renderViewports); this first step still renders the scope
// view's own culling and shadows.
#include "../xrRender/svp_lens.h"
extern int ps_r__true_pip_vrs;

#include "vkScopeOptics.h"
#include "../../xrEngine/Environment.h"
#include "../xrRender/ab_select.h"
extern int ps_r__scope_light, ps_r__scope_dof, ps_r__scope_eye, ps_r__scope_parallax, ps_r__scope_glare;
extern float ps_r__scope_objective;
extern float ps_r__scope_eye_k, ps_r__scope_dof_k, ps_r__scope_glare_k;
extern float g_scope_objective_mm;
extern Fvector g_scope_aim_dir;
extern u32 g_scope_aim_frame;
extern int ps_r__scope_axis;
extern float g_scope_eye_fov;
extern u32 g_scope_eye_fov_frame;
extern Fvector4 ps_s3ds_param_3;

// Riflescope optics in the scope view (xrvk::scope_optics). The eye looks through a scope as through a telescope of
// magnification k with an objective of diameter D: the exit pupil is D / k. Daylight eye pupils (2-3 mm) are smaller
// than most exit pupils and see only the glass loss; at dusk the eye pupil opens to 6-7 mm, and a 12x scope with a
// 4 mm exit pupil passes (4/7)^2 of the light of the naked eye. The objective is focused at one distance (the shooter
// turns the focus knob onto the target): other distances blur by D * |1/d - 1/focus| radians, which the scope
// magnifies with the image. Scope view depth and scene luminance come back from the GPU a few frames late (no stall).
namespace scope_optics
{
	constexpr float transmission = 0.90f; // good multicoated riflescopes, 88-92 %
	constexpr float min_focus = 10.f; // m: the nearest the focus knobs of hunting and sniper scopes go
	constexpr float accommodation = 1.f; // diopters the eye adds for a target nearer than the knob goes
	constexpr u32 ring = 3, patch = 5;
	constexpr float lag_mm = 4.f; // eye lag behind the scope per rad/s of turn
	constexpr float eyepiece_radius_mm = 15.f; // a lens radius on screen, as an eye offset // readback copies in flight; the depth patch at the centre (median)

	struct Readback
	{
		ID3D11Texture2D* lum_copy[ring] = {};
		ID3D11Texture2D* depth[ring] = {};
		bool lum_full[ring] = {}, depth_full[ring] = {};
		DXGI_FORMAT depth_format = DXGI_FORMAT_UNKNOWN;
		u32 next = 0;
		float pupil = 3.f; // mm, the eye's
		float lum = -1.f; // game units, the tonemapper's adapted scene luminance
		float target = -1.f; // m, at the centre of the scope view
		float inv_focus = 0.f; // diopters
		float last_time = -100.f;
		bool depth_ok = false; // the position target is single sampled RGBA16F: the pass may read it
		Fvector prev_dir{0.f, 0.f, 1.f}, prev_right{1.f, 0.f, 0.f}, prev_up{0.f, 1.f, 0.f};
		Fvector2 eye{0.f, 0.f}; // mm, the eye from the scope's axis (lag in turns and recoil)
		float lens_radius = 0.f; // its steady size on screen (eye relief)
		Fvector2 lens_centre{0.f, 0.f}; // its steady place on screen, lens radii
	} g;

	float half_to_float(u16 h)
	{
		const u32 sign = u32(h >> 15) << 31, exp = (h >> 10) & 0x1f, mant = h & 0x3ff;
		u32 bits;
		if (exp == 0)
			return (h >> 15 ? -1.f : 1.f) * float(mant) * (1.f / 16777216.f); // subnormal: mant * 2^-24
		if (exp == 31)
			bits = sign | 0x7f800000u | (mant << 13);
		else
			bits = sign | ((exp + 112) << 23) | (mant << 13);
		float f;
		memcpy(&f, &bits, 4);
		return f;
	}

	ID3D11Texture2D* staging(u32 w, u32 h, DXGI_FORMAT format)
	{
		D3D11_TEXTURE2D_DESC d{};
		d.Width = w;
		d.Height = h;
		d.MipLevels = d.ArraySize = 1;
		d.Format = format;
		d.SampleDesc.Count = 1;
		d.Usage = D3D11_USAGE_STAGING;
		d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		ID3D11Texture2D* t = nullptr;
		return SUCCEEDED(HW.pDevice->CreateTexture2D(&d, nullptr, &t)) ? t : nullptr;
	}

	// The oldest copy, if the GPU has written it; then a new copy into its slot.
	void readback(ID3D11Texture2D* position)
	{
		ID3D11DeviceContext* ctx = HW.pContext;
		const u32 slot = g.next;
		g.next = (g.next + 1) % ring;
		D3D11_MAPPED_SUBRESOURCE m;
		if (g.lum_full[slot] && ctx->Map(g.lum_copy[slot], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m) == S_OK)
		{
			float scale;
			memcpy(&scale, m.pData, 4);
			ctx->Unmap(g.lum_copy[slot], 0);
			// bloom_luminance_3: scale = middlegray / (lum * 1 + lowlum), with the tonemap amount mixed in
			const bool on = ps_r2_ls_flags.test(R2FLAG_TONEMAP) && ps_r2_tonemap_amount > 0.f;
			const float a = ps_r2_tonemap_amount;
			const float mg = 1.f + (ps_r2_tonemap_middlegray - 1.f) * a, ll = 1.f + (ps_r2_tonemap_low_lum - 1.f) * a;
			g.lum = on && scale > 0.f ? _max((mg / scale - ll) / a, 0.f) : -1.f;
		}
		if (g.depth_full[slot] && ctx->Map(g.depth[slot], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m) == S_OK)
		{
			float z[patch * patch];
			for (u32 y = 0; y < patch; ++y)
			{
				const u8* row = static_cast<const u8*>(m.pData) + y * m.RowPitch;
				for (u32 x = 0; x < patch; ++x)
				{
					u16 h;
					memcpy(&h, row + x * 8 + 4, 2); // RGBA16F: z
					const float v = half_to_float(h);
					z[y * patch + x] = v > 0.05f ? v : 1e6f; // sky: nothing written
				}
			}
			ctx->Unmap(g.depth[slot], 0);
			std::nth_element(z, z + patch * patch / 2, z + patch * patch);
			g.target = z[patch * patch / 2];
		}

		if (!g.lum_copy[slot])
			g.lum_copy[slot] = staging(1, 1, DXGI_FORMAT_R32_FLOAT);
		ID3D11Resource* lum = RImplementation.Target->rt_LUM_pool[1] ? RImplementation.Target->rt_LUM_pool[1]->pSurface : nullptr;
		if (g.lum_copy[slot] && lum)
		{
			ctx->CopyResource(g.lum_copy[slot], lum);
			g.lum_full[slot] = true;
		}
		g.depth_full[slot] = false;
		g.depth_ok = false;
		if (!position)
			return;
		D3D11_TEXTURE2D_DESC pd;
		position->GetDesc(&pd);
		if (pd.SampleDesc.Count != 1 || pd.Width < patch || pd.Height < patch)
		{
			g.target = -1.f; // the pass samples it as a single sampled texture: no blur
			return;
		}
		if (g.depth_format != pd.Format)
		{
			for (auto& t : g.depth)
				_RELEASE(t);
			g.depth_format = pd.Format;
		}
		if (pd.Format != DXGI_FORMAT_R16G16B16A16_FLOAT)
		{
			g.target = -1.f;
			return;
		}
		g.depth_ok = true;
		if (!g.depth[slot])
			g.depth[slot] = staging(patch, patch, pd.Format);
		if (!g.depth[slot])
			return;
		D3D11_BOX box{pd.Width / 2 - patch / 2, pd.Height / 2 - patch / 2, 0, 0, 0, 1};
		box.right = box.left + patch;
		box.bottom = box.top + patch;
		ctx->CopySubresourceRegion(g.depth[slot], 0, 0, 0, 0, position, 0, &box);
		g.depth_full[slot] = true;
	}

	// view: the scope pass's image the lens shows. A 3DSS lens (r__scope_pip_3dss) samples it around the screen
	// centre and draws the exit pupil's shadow itself: no shadow or ring here then.
	void apply(float k, float scope_fov_deg, CRT* view, bool lens_3dss)
	{
		// night vision and thermal sights show a screen, not the scene through glass (3DSS image and reticle types)
		const int image_type = iFloor(ps_s3ds_param_3.x + 0.5f), reticle_type = iFloor(ps_s3ds_param_3.y + 0.5f);
		const bool any = ps_r__scope_light || ps_r__scope_dof || ps_r__scope_eye || ps_r__scope_parallax || ps_r__scope_glare;
		if (!any || image_type != 0 || reticle_type == 6 || reticle_type == 8 || k < 1.01f)
			return;
		CRT* position = RImplementation.Target->rt_Position._get();
		if (!view || !view->pSurface || !view->dwHeight)
			return;
		const bool want_depth = ps_r__scope_dof || ps_r__scope_parallax || ps_r__scope_glare;
		readback(want_depth && position ? static_cast<ID3D11Texture2D*>(position->pSurface) : nullptr);

		const float dt_raw = Device.fTimeGlobal - g.last_time;
		const bool resumed = dt_raw > 1.f; // aimed again: start from the current state, not the old
		const float dt = clampr(dt_raw, 0.001f, 0.1f);
		g.last_time = Device.fTimeGlobal;

		// scene luminance in cd/m2 from the game's adapted luminance. The game squeezes the 5 decades between a sunny
		// noon and a moonlit night into one (GAMMA, l05_bar outdoors: noon 0.18, 19:00 0.085, 20:00 0.045, 21:00 0.019,
		// 23:00 0.025), so a power law: noon 4000 cd/m2, 20:00 (end of civil twilight) ~2, 21:00 ~0.02 (night).
		// Tonemapping off: no measure, a bright day. The eye pupil from it (Moon and Spencer 1944), at most 7 mm (an
		// adult); it narrows within a fraction of a second and opens over seconds.
		const float cd = g.lum > 0.f ? _max(4000.f * powf(g.lum / 0.18f, 5.37f), 1e-5f) : 4000.f;
		const float pupil_target = _min(4.9f - 3.f * tanhf(0.4f * log10f(cd)), 7.f);
		const float tau = pupil_target < g.pupil ? 0.3f : 3.f;
		g.pupil = resumed ? pupil_target : g.pupil + (pupil_target - g.pupil) * (1.f - expf(-dt / tau));

		// the console's value, else the real scope's (xrGame's table of GAMMA's scopes), else an estimate
		const float objective = ps_r__scope_objective > 0.f ? ps_r__scope_objective
			: g_scope_objective_mm > 0.f ? g_scope_objective_mm : clampr(14.f + 3.2f * k, 24.f, 56.f);
		const float exit_pupil = objective / k;
		const float h = float(view->dwHeight);
		const float pixel = 2.f * tanf(deg2rad(scope_fov_deg) * 0.5f) / h; // object space angle of a view pixel
		xrvk::ScopeOptics o;
		if (ps_r__scope_light)
			o.light = transmission * _min(1.f, (exit_pupil / g.pupil) * (exit_pupil / g.pupil));

		// the camera's turn since the last scope frame, rad/s in screen axes (x right, y down)
		Fvector2 turn{(Device.vCameraDirection.dotproduct(g.prev_right)) / dt, -(Device.vCameraDirection.dotproduct(g.prev_up)) / dt};
		// a teleport or a level change is not a swing: no human turns faster than ~10 rad/s
		if (resumed || turn.magnitude() > 10.f)
			turn.set(0.f, 0.f);
		g.prev_dir = Device.vCameraDirection;
		g.prev_right = Device.vCameraRight;
		g.prev_up = Device.vCameraTop;

		// The head follows the rifle through the cheek weld, a little late: in a swing or the recoil's kick the eye
		// leaves the axis against the turn, ~4 mm at 1 rad/s, and settles back within a quarter second
		const Fvector2 eye_target{-lag_mm * ps_r__scope_eye_k * turn.x, -lag_mm * ps_r__scope_eye_k * turn.y};
		const float follow = 1.f - expf(-dt / 0.12f);
		if (resumed)
			g.eye.set(0.f, 0.f);
		g.eye.x += (eye_target.x - g.eye.x) * follow;
		g.eye.y += (eye_target.y - g.eye.y) * follow;

		const svp_lens_info& lens = g_svp_lens;
		const bool lens_known = lens.radius > 0.f && Device.dwFrame - lens.frame <= 4;
		if (ps_r__scope_eye)
		{
			// the exit pupil's shadow: none while the eye's pupil stays inside the exit pupil, then a crescent
			const float off = g.eye.magnitude();
			const float slack = _max(0.f, 0.5f * (exit_pupil - g.pupil));
			const float shift = _max(0.f, off - slack) / (0.5f * exit_pupil);
			o.shadow = !lens_3dss;
			o.shadow_x = off > 1e-4f ? g.eye.x / off * shift : 0.f;
			o.shadow_y = off > 1e-4f ? g.eye.y / off * shift : 0.f;
			o.penumbra = 0.12f;
			// eye relief: the rifle nearer or farther than its steady place (the lens larger or smaller on screen)
			// narrows the field to a black ring, the more the higher the magnification
			if (lens_known && !lens_3dss)
			{
				g.lens_radius = resumed || g.lens_radius <= 0.f ? lens.radius : g.lens_radius + (lens.radius - g.lens_radius) * (1.f - expf(-dt / 1.5f));
				const float relief = _abs(lens.radius / g.lens_radius - 1.f);
				o.ring = 1.f + o.penumbra - clampr((relief - 0.03f) * k * 0.8f, 0.f, 0.5f);
			}
			// smear: the image runs while the eye takes it in (~1/50 s: more smeared micro corrections of the
			// mouse read as blur, not as motion)
			o.smear_x = turn.x * 0.02f * ps_r__scope_eye_k / pixel;
			o.smear_y = turn.y * 0.02f * ps_r__scope_eye_k / pixel;
			const float smear = _sqrt(o.smear_x * o.smear_x + o.smear_y * o.smear_y);
			if (smear > 64.f)
			{
				o.smear_x *= 64.f / smear;
				o.smear_y *= 64.f / smear;
			}
		}

		if (ps_r__scope_dof && g.target > 0.f)
		{
			// the knob follows the target over a fraction of a second; near targets: the knob's end plus the eye
			const float near_limit = 1.f / min_focus + accommodation / (k * k);
			const float want = _min(1.f / g.target, near_limit);
			g.inv_focus = resumed ? want : g.inv_focus + (want - g.inv_focus) * (1.f - expf(-dt / 0.35f));
			const float aperture = _min(g.pupil, exit_pupil) * 0.001f; // m, the beam that enters the eye
			const float q = h / 1080.f;
			o.dof = true;
			o.inv_focus = g.inv_focus;
			o.defocus_gain = k * k;
			o.coc_scale = aperture / k / pixel * ps_r__scope_dof_k;
			o.max_radius = 16.f * q;
			o.step = _max(q, 0.5f);
		}

		if (ps_r__scope_parallax)
		{
			// the eye e off the axis sees the image against the reticle turned by e * k * (1/parallax - 1/d) (the
			// objective's beam is k times the exit pupil); parallax free at 100 m, or where the focus knob is set
			// the eye: its lag, plus the lens moving off its steady place on screen (sway, recoil; aimed steadily the eye
			// is on the axis, wherever the weapon's aim position puts the lens)
			Fvector2 e = g.eye;
			if (lens_known)
			{
				const float settle = resumed ? 1.f : 1.f - expf(-dt / 1.5f);
				g.lens_centre.x += (lens.centre_x - g.lens_centre.x) * settle;
				g.lens_centre.y += (lens.centre_y - g.lens_centre.y) * settle;
				e.add(Fvector2().set((lens.centre_x - g.lens_centre.x) * eyepiece_radius_mm, (lens.centre_y - g.lens_centre.y) * eyepiece_radius_mm));
			}
			o.parallax = true;
			o.parallax_x = e.x * 0.001f * k / pixel;
			o.parallax_y = e.y * 0.001f * k / pixel;
			o.inv_parallax = k >= 6.f && ps_r__scope_dof && g.inv_focus > 0.f ? g.inv_focus : 0.01f;
		}

		if (ps_r__scope_glare && g_pGamePersistent && g_pGamePersistent->Environment().CurrentEnv)
		{
			const CEnvDescriptor& env = *g_pGamePersistent->Environment().CurrentEnv;
			Fvector to_sun;
			to_sun.invert(env.sun_dir);
			const float sun = clampr((env.sun_color.x * 0.2126f + env.sun_color.y * 0.7152f + env.sun_color.z * 0.0722f) / 1.5f, 0.f, 1.f);
			const float elevation = to_sun.y;
			if (elevation > 0.f && sun > 0.01f)
			{
				// glare: light scattered in the tube and the glass when the sun is in or near the field
				const float angle = acosf(clampr(Device.vCameraDirection.dotproduct(to_sun), -1.f, 1.f));
				const float outside = _max(0.f, angle - deg2rad(scope_fov_deg) * 0.5f);
				Fvector4 sp;
				Fvector far_point;
				far_point.mad(Device.vCameraPosition, to_sun, 1000.f);
				Device.mFullTransform.transform(sp, far_point);
				if (Device.vCameraDirection.dotproduct(to_sun) > 0.f)
				{
					o.glare = true;
					o.sun_u = sp.x * 0.5f + 0.5f;
					o.sun_v = -sp.y * 0.5f + 0.5f;
					o.veil = 0.06f * ps_r__scope_glare_k * sun * expf(-outside / 0.1f);
					o.halo = 0.35f * ps_r__scope_glare_k * sun * expf(-outside / 0.05f);
					const float m = _max(_max(env.sun_color.x, env.sun_color.y), _max(env.sun_color.z, 1e-3f));
					o.glare_r = env.sun_color.x / m;
					o.glare_g = env.sun_color.y / m;
					o.glare_b = env.sun_color.z / m;
				}
				// heat shimmer over a sunny, high-sun day: the far field boils by ~0.04 mrad
				const float heat = clampr((elevation - 0.25f) / 0.5f, 0.f, 1.f) * sun;
				o.mirage = 4e-5f * ps_r__scope_glare_k * heat / pixel;
				o.time = Device.fTimeGlobal;
			}
		}

		static const bool debug = getenv("XR_SCOPE_DEBUG") != nullptr;
		static u32 s_calls = 0; // the scope pass runs on every other frame number
		if (debug && ++s_calls % 30 == 0)
			Msg("* [SVP] optics: x%.2f objective %.0f mm exit pupil %.1f mm, lum %.4f (%.3g cd/m2) eye pupil %.1f mm, light %.2f, target %.1f m focus %.1f m, coc/diopter %.1f px; eye %.2f %.2f mm shadow %.2f %.2f ring %.2f smear %.1f %.1f px; parallax %.2f %.2f px/D; glare %.3f %.3f sun %.2f %.2f; mirage %.2f px",
				k, objective, exit_pupil, g.lum, cd, g.pupil, o.light, g.target, g.inv_focus > 0.f ? 1.f / g.inv_focus : -1.f, o.coc_scale,
				g.eye.x, g.eye.y, o.shadow_x, o.shadow_y, o.ring, o.smear_x, o.smear_y, o.parallax_x, o.parallax_y, o.veil, o.halo, o.sun_u, o.sun_v, o.mirage);
		xrvk::scope_optics(HW.pContext, view->pSurface, want_depth && g.depth_ok && position ? position->pSurface : nullptr, o);
	}
} // namespace scope_optics

extern int ps_r__scope_true_mag;
// The vertical minify of the largest lens, smoothed: it changes while the weapon is raised to the eye. 1 = off/unknown.
static float scope_true_mag_minify()
{
	static float s_minify = 1.f, s_time = -100.f;
	const float dt = Device.fTimeGlobal - s_time;
	s_time = Device.fTimeGlobal;
	const svp_lens_info& lens = g_svp_lens;
	if (!ps_r__scope_true_mag || lens.minify_v <= 1.f || Device.dwFrame - lens.frame > 4)
		return s_minify = 1.f;
	const float want = clampr(lens.minify_v, 1.f, 20.f);
	s_minify = dt > 1.f || s_minify <= 1.f ? want : s_minify + (want - s_minify) * (1.f - expf(-dt / 0.15f));
	return s_minify;
}

// vid_restart and shutdown: the readback copies belong to the device
void scope_optics_release()
{
	for (u32 i = 0; i < scope_optics::ring; ++i)
	{
		_RELEASE(scope_optics::g.lum_copy[i]);
		_RELEASE(scope_optics::g.depth[i]);
		scope_optics::g.lum_full[i] = scope_optics::g.depth_full[i] = false;
	}
}

// XR_SCOPE_DEBUG (T-0025, coarse shading against the lens detail): what the last scope pass was drawn with. Every
// 60th pass is printed; the lens phases of the main view that reads a printed pass print their own record with the
// pass's number and frame, so each lens record has the rate, sizes, minification and scissor it was made with.
struct scope_pass_record
{
	u32 seq = 0; // scope passes drawn, the first is 1
	u32 frame = 0; // Device.dwFrame the pass drew on (the main view after it takes frame + 1)
	u32 rate = 1, w = 0, h = 0;
	float minify = 0.f; // g_svp_lens.minify when current (lens pixels at the screen size), 0 = unknown
	float minify_render = 0.f; // the same at the render size: what scope_shading_rate compares
	bool lens_3dss = false, clipped = false;
	VkRect2D clip{};
	bool printed = false;
};
static scope_pass_record s_scope_pass;

static bool scope_debug()
{
	static const bool debug = getenv("XR_SCOPE_DEBUG") != nullptr;
	return debug;
}

// Fragment shading rate for the scope pass: the lens shows the view minified, so a shaded block of 2x2 (4x4)
// pixels still maps to about one lens pixel. GAMMA's lenses magnify their sharp centre about twice the average
// (wpn_val_tac_pka, average 3.5: 4x4 was visibly blocky there, 2x2 matched 1x1; wpn_scar_siber_m2_custom, about 3:
// 2x2 a little coarser, kept 1x1). 1 when the lens is unknown. A step back needs a clear drop: the estimate moves
// a little with the weapon sway and the rate must not flicker.
static u32 scope_shading_rate(u32 render_h)
{
	static u32 s_rate = 1;
	const svp_lens_info& lens = g_svp_lens;
	if (!ps_r__true_pip_vrs || lens.minify <= 0.f || Device.dwFrame - lens.frame > 4 || !Device.dwHeight)
		return s_rate = 1;
	// the scope view is drawn at the render size, the lens at the screen size (upscalers)
	const float m = lens.minify * float(render_h) / float(Device.dwHeight);
	const float back = 0.9f; // hysteresis
	if (m >= 7.f || (s_rate == 4 && m >= 7.f * back))
		s_rate = 4;
	else if (m >= 3.4f || (s_rate >= 2 && m >= 3.4f * back))
		s_rate = 2;
	else
		s_rate = 1;
	return s_rate;
}

extern int ps_r__scope_pip_3dss;
extern u32 g_scope_pip_3dss_frame, g_scope_pass_failed_frame;
// r__scope_pip_3dss: the frame number the main view drawing after a scope pass for a 3DSS scope carries
static u32 s_pip_3dss_frame = 0;

// The scope pass's copies of the 3DSS lens inputs (frame, positions, heat), for the main view after it: the
// stock targets hold the main view's, their twins keep what the scope pass wrote until its next run
bool scope_pip_3dss_inputs(ID3DBaseTexture* twins[3])
{
	if (!ps_r__scope_pip_3dss || s_pip_3dss_frame != Device.dwFrame || !RImplementation.svp_rts.Built() ||
		RImplementation.svp_rts.Swapped())
		return false;
	const char* names[] = {"$user$generic_temp$svp", r2_RT_generic2 "$svp", r2_RT_heat "$svp"};
	const auto& targets = DEV->RenderTargets();
	for (u32 i = 0; i < 3; ++i)
	{
		const auto it = targets.find(names[i]);
		if (it == targets.end() || !it->second || !it->second->pSurface)
			return false;
		twins[i] = it->second->pSurface;
	}
	return true;
}

bool scope_3dss_lens_reads_frame(); // rendertarget_phase_nightvision.cpp

// XR_SCOPE_DEBUG: which colour input a main-view 3DSS lens phase selected (slot 0 phase_3DSSReticle, 1
// phase_dlss_scope), and whether a lens drawn there samples the frame at all. scope_3dss_lens_reads_frame is asked
// here, whatever r__scope_pip_3dss is, only for the log: reflex sights and scopes without a frame-sampling lens get
// the input bound but never read it ("not sampled").
// The scope pass's twin selected: printed once for each printed pass (scope_pass_record), with that pass's state.
// The main view's own frame selected (stock input): every 60th call of the phase, with the last pass's number.
void scope_lens_input_note(u32 slot, const char* phase, bool scope_twin)
{
	if (!scope_debug() || slot > 1 || Device.m_SecondViewport.IsSVPFrame())
		return;
	static u32 s_printed_seq[2] = {}, s_stock_calls[2] = {};
	const scope_pass_record& p = s_scope_pass;
	if (scope_twin)
	{
		if (!p.printed || s_printed_seq[slot] == p.seq)
			return;
		s_printed_seq[slot] = p.seq;
		Msg("* [SVP] %s frame %u: input scope pass #%u (frame %u), %s: rate %ux%u, render %ux%u, screen %ux%u, lens minify "
			"%.2f (render-size %.2f), %s lens, scissor %s %d,%d %ux%u",
			phase, Device.dwFrame, p.seq, p.frame, scope_3dss_lens_reads_frame() ? "sampled by a lens" : "not sampled", p.rate,
			p.rate, p.w, p.h, Device.dwWidth, Device.dwHeight, p.minify, p.minify_render, p.lens_3dss ? "3DSS" : "2D",
			p.clipped ? "on" : "off", p.clip.offset.x, p.clip.offset.y, p.clip.extent.width, p.clip.extent.height);
		return;
	}
	if (++s_stock_calls[slot] % 60 != 1)
		return;
	Msg("* [SVP] %s frame %u: input main view's own frame (stock 3DSS), %s, screen %ux%u; last scope pass #%u (frame %u)",
		phase, Device.dwFrame, scope_3dss_lens_reads_frame() ? "sampled by a lens" : "not sampled", Device.dwWidth,
		Device.dwHeight, p.seq, p.frame);
}

extern int ps_r__scope_scissor;
extern int ps_r__scope_native;
extern Fbox2 g_scope_lens_box; // r__dsgraph_render.cpp
extern u32 g_scope_lens_box_frame;

// r__scope_scissor: a 3DSS lens samples the scope frame only at about its own place on screen (scope_tc =
// (screen_tc - 0.5) / IMAGE_SIZE + 0.5, IMAGE_SIZE 0.8..1.3, plus a small parallax shift), so the scope pass
// renders the box around the lens the main view drew last frame, widened for that scaling, blurs and motion.
// Draws into targets of the pass size are scissored to it (shadow maps and smaller targets are not).
static bool scope_clip_rect(u32 w, u32 h, VkRect2D& rect)
{
	if (!ps_r__scope_scissor || Device.dwFrame - g_scope_lens_box_frame > 2 || xrvk::ab_old_path("scope_scissor"))
		return false;
	Fbox2 box = g_scope_lens_box, wide;
	wide.invalidate();
	for (const float s : {0.75f, 1.f, 1.25f})
		wide.modify(Fvector2().set(box.min.x * s, box.min.y * s)), wide.modify(Fvector2().set(box.max.x * s, box.max.y * s));
	const float margin = 0.08f, aspect = float(w) / float(h);
	wide.grow(Fvector2().set(margin / aspect, margin));
	const float l = std::max(0.f, 0.5f + wide.min.x), r = std::min(1.f, 0.5f + wide.max.x);
	const float t = std::max(0.f, 0.5f - wide.max.y), b = std::min(1.f, 0.5f - wide.min.y);
	if (r <= l || b <= t || (r - l) * (b - t) > 0.7f) // off screen, or too big to gain
		return false;
	rect.offset = {int32_t(l * w), int32_t(t * h)};
	rect.extent = {u32(ceilf(r * w)) - u32(rect.offset.x), u32(ceilf(b * h)) - u32(rect.offset.y)};
	return true;
}

extern Fbox2 g_scope_lens2d_view; // r__dsgraph_render.cpp
extern u32 g_scope_lens2d_frame;

// XR_PIP_SCISSOR_2D=1 (default off): the scope pass of a 2D lens (one sampling $user$viewport2) renders only the
// part of the scope view the lens showed in the last main view (g_scope_lens2d_view: its mesh texture coordinates
// as the lens maps them, with its screen box, held over two consecutive views with the same lenses and their motion
// carried on once more), widened by the 3DSS path's margin for blurs and parallax shifts. Nothing is published, and
// nothing clipped, on the first view after aiming, after the lenses change, when a lens can't be bounded or a
// scope-view sampler sits in a list not looked at; nor when the box covers more than 90 % of the view.
static bool pip_scissor_2d_env()
{
	static const bool on = [] {
		const char* v = getenv("XR_PIP_SCISSOR_2D");
		return !(v && v[0] == '0'); // default on (user decision 2026-12-20), =0 turns it off
	}();
	return on;
}

static bool scope_clip_rect_2d(u32 w, u32 h, VkRect2D& rect, float& area)
{
	if (!ps_r__scope_scissor || Device.dwFrame - g_scope_lens2d_frame > 2 || xrvk::ab_old_path("scope_scissor"))
		return false;
	Fbox2 v = g_scope_lens2d_view;
	const float margin = 0.08f, aspect = float(w) / float(h);
	v.grow(Fvector2().set(margin / aspect, margin));
	const float l = std::max(0.f, v.min.x), r = std::min(1.f, v.max.x);
	const float t = std::max(0.f, v.min.y), b = std::min(1.f, v.max.y);
	if (r <= l || b <= t || (r - l) * (b - t) > 0.9f) // nothing sure to bound, or too big to gain
		return false;
	area = (r - l) * (b - t);
	rect.offset = {int32_t(l * w), int32_t(t * h)};
	rect.extent = {u32(ceilf(r * w)) - u32(rect.offset.x), u32(ceilf(b * h)) - u32(rect.offset.y)};
	return rect.extent.width && rect.extent.height;
}

bool CRender::RenderScopePass()
{
	auto* constants = g_pGamePersistent ? g_pGamePersistent->m_pGShaderConstants : nullptr;
	const float scope_fov = constants ? constants->hud_params.y : 0.f;
	if (!(scope_fov > 0.f && scope_fov < 180.f) || !(Device.fFOV > 0.f))
	{
		g_scope_pass_failed_frame = Device.dwFrame;
		return false;
	}
	const u32 main_w = dlss::RenderWidth(), main_h = dlss::RenderHeight();
	const bool pass_3dss = Device.dwFrame - g_scope_pip_3dss_frame <= 2; // a 3DSS lens read the last scope pass
	// XR_PIP_SCALE: the scope view at a reduced size, same aspect. Not for 3D shader scopes: their lens phase
	// (phase_3DSSReticle, phase_dlss_scope) and the zbuffer copy for it bind the scope twins (frame, positions,
	// heat, rt_tempzb) beside main-size targets and Load them by screen pixel; not with MSAA (untested resolves)
	// r__scope_native: with an upscaler the main view renders at the scene size (1280x720 for 1080p quality) and
	// is reconstructed; the scope view is not, so the lens showed a magnified scene-size picture (soft, aliased).
	// At the display size it is as sharp as without an upscaler. The lens samples the scope frame by UV
	// (phase_dlss_scope); positions and heat stay the main view's display-size copies.
	const bool native = ps_r__scope_native && !RImplementation.o.dx10_msaa && main_w < Device.dwWidth &&
		main_h < Device.dwHeight && !xrvk::ab_old_path("scope_native");
	const float scale = native ? std::min(float(Device.dwWidth) / main_w, float(Device.dwHeight) / main_h) :
		scope_3D_fake_enabled || pass_3dss || RImplementation.o.dx10_msaa ||
		xrvk::ab_old_path("pip_scale") ? 1.f : dlss::PipScale(); // XR_VK_AB: variant B windows only
	if (!svp_rts.Matches(Target, main_w, main_h, scale) && !svp_rts.Build(Target, main_w, main_h, scale))
	{
		// the game then gives the main view its stock zoom back (weapon_scope_pip_3dss)
		g_scope_pass_failed_frame = Device.dwFrame;
		return false;
	}
	// the scope pass's render size: the scaled twins' size, or the main view's (bit for bit the stock path)
	const bool scaled = scale != 1.f && svp_rts.Depth();
	const u32 w = scaled ? svp_rts.Width() : main_w, h = scaled ? svp_rts.Height() : main_h;

	auto& vp = Device.m_SecondViewport;
	const Fmatrix project = Device.mProject, full = Device.mFullTransform, inv_full = Device.mInvFullTransform;
	const float fov = Device.fFOV, hud_w = constants->hud_params.w;

	// same camera and aspect, narrower field of view (CCameraManager builds the stock scope frame the same way)
	const float k = tanf(deg2rad(fov) * 0.5f) / tanf(deg2rad(scope_fov) * 0.5f);
	// r__scope_true_mag: the lens draws the whole view in a small disc and so takes the magnification back; a view
	// narrower by that much shows the target k times larger than the eye sees it, as a real scope does
	const float lens_minify = scope_true_mag_minify();
	const float view_fov = lens_minify > 1.f ? rad2deg(2.f * atanf(tanf(deg2rad(scope_fov) * 0.5f) / lens_minify)) : scope_fov;
	const float view_k = tanf(deg2rad(fov) * 0.5f) / tanf(deg2rad(view_fov) * 0.5f);
	// once per zoom change, not every few seconds of aiming
	static float s_logged_scope_fov = -1.f;
	if (!fsimilar(view_fov, s_logged_scope_fov, 0.05f * view_fov))
	{
		s_logged_scope_fov = view_fov;
		Msg("* [SVP] scope pass: main fov %.2f, scope fov %.2f, x%.2f, drawn at fov %.2f (lens minify %.2f)", fov, scope_fov, k,
			view_fov, lens_minify);
	}
	// r__scope_axis: a scope shows where it points, not where the head looks. The weapon model sways, lags behind
	// turns and kicks on its own; the view follows the direction the shot takes (the barrel with g_aimpos_zoom on)
	const Fmatrix view = Device.mView, inv_view = Device.mInvView;
	const Fvector cam_dir = Device.vCameraDirection, cam_top = Device.vCameraTop, cam_right = Device.vCameraRight;
	if (ps_r__scope_axis && g_scope_aim_frame == Device.dwFrame && g_scope_aim_dir.square_magnitude() > 0.5f &&
		g_scope_aim_dir.dotproduct(cam_dir) > 0.94f) // within 20 degrees: anything else is a stale or odd pick
	{
		// rigidly along the barrel: a scope is fixed to the weapon, so its picture moves with the hands at once
		// (a smoothed axis trailed sways, bob and turns by ~0.1 s: the picture looked detached from the weapon)
		Fvector dir = g_scope_aim_dir, top, right;
		dir.normalize();
		right.crossproduct(cam_top, dir).normalize();
		top.crossproduct(dir, right);
		Device.vCameraDirection = dir;
		Device.vCameraTop = top;
		Device.vCameraRight = right;
		Device.mView.build_camera_dir(Device.vCameraPosition, dir, top);
		Device.mInvView.invert(Device.mView);
		static u32 s_axis_calls = 0;
		if (getenv("XR_SCOPE_DEBUG") && ++s_axis_calls % 30 == 0)
			Msg("* [SVP] scope axis off the camera by %.2f mrad (yaw %.2f, pitch %.2f)",
				1000.f * acosf(_min(1.f, dir.dotproduct(cam_dir))), 1000.f * dir.dotproduct(cam_right),
				1000.f * dir.dotproduct(cam_top));
	}
	// the field of view the eye sees through the lens, for the mouse (CActor::IR_OnMouseMove): the main view no
	// longer zooms with true magnification or a 3DSS scope run as PiP
	{
		const float minify = lens_minify > 1.f ? 1.f : (g_svp_lens.minify > 1.f && Device.dwFrame - g_svp_lens.frame <= 4 ? g_svp_lens.minify : 1.f);
		g_scope_eye_fov = rad2deg(2.f * atanf(tanf(deg2rad(view_fov) * 0.5f) * minify));
		g_scope_eye_fov_frame = Device.dwFrame;
	}
	Device.mProject._11 *= view_k;
	Device.mProject._22 *= view_k;
	Device.fFOV = view_fov;
	Device.mFullTransform.mul(Device.mProject, Device.mView);
#ifdef __linux__
	xr_matrix_inverse4x4((float*)&Device.mInvFullTransform, (const float*)&Device.mFullTransform);
#else
	D3DXMatrixInverse((D3DXMATRIX*)&Device.mInvFullTransform, 0, (D3DXMATRIX*)&Device.mFullTransform);
#endif
	RCache.set_xform_view(Device.mView);
	RCache.set_xform_project(Device.mProject);
	vp.inPass = true;
	if (scaled)
		dlss::BeginSecondView(w, h, svp_rts.Depth());
	else
		dlss::BeginSecondView();
	constants->hud_params.w = 1.f;
	svp_rts.Swap();

	xrvk::Core* vk = xrvk::core();
	const u32 shading_rate = vk->vrs ? scope_shading_rate(h) : 1;
	static u32 s_logged_rate = 0;
	if (shading_rate != s_logged_rate)
	{
		s_logged_rate = shading_rate;
		Msg("* [SVP] scope pass shading rate %ux%u (lens minify %.2f)", shading_rate, shading_rate, g_svp_lens.minify);
	}
	vk->shading_rate = shading_rate;
	VkRect2D clip;
	bool clipped = pass_3dss && scope_clip_rect(w, h, clip);
	if (!pass_3dss && pip_scissor_2d_env())
	{
		static u32 s_frames = 0, s_clipped = 0;
		static double s_area = 0.0;
		float area = 1.f;
		clipped = scope_clip_rect_2d(w, h, clip, area);
		++s_frames;
		if (clipped)
			++s_clipped, s_area += area;
		if (s_frames >= 600)
		{
			Msg("* [SVP] pip scissor 2d: frames %u, clipped %u, mean area %.1f %%", s_frames, s_clipped,
				s_clipped ? 100.0 * s_area / s_clipped : 100.0);
			s_frames = s_clipped = 0;
			s_area = 0.0;
		}
	}
	{
		scope_pass_record& p = s_scope_pass;
		const bool known = g_svp_lens.minify > 0.f && Device.dwFrame - g_svp_lens.frame <= 4 && Device.dwHeight;
		++p.seq;
		p.frame = Device.dwFrame;
		p.rate = shading_rate;
		p.w = w;
		p.h = h;
		p.minify = known ? g_svp_lens.minify : 0.f;
		p.minify_render = known ? g_svp_lens.minify * float(h) / float(Device.dwHeight) : 0.f;
		p.lens_3dss = pass_3dss;
		p.clipped = clipped;
		p.clip = clipped ? clip : VkRect2D{{0, 0}, {w, h}};
		p.printed = scope_debug() && p.seq % 60 == 1;
		if (p.printed)
			Msg("* [SVP] scope pass #%u frame %u: rate %ux%u (vrs %d, r__true_pip_vrs %d), render %ux%u, screen %ux%u, lens "
				"minify %.2f (render-size %.2f), %s lens, scissor %s %d,%d %ux%u",
				p.seq, p.frame, p.rate, p.rate, int(vk->vrs), ps_r__true_pip_vrs, w, h, Device.dwWidth, Device.dwHeight,
				p.minify, p.minify_render, pass_3dss ? "3DSS" : "2D", clipped ? "on" : "off", p.clip.offset.x,
				p.clip.offset.y, p.clip.extent.width, p.clip.extent.height);
	}
	if (clipped)
	{
		vk->clip_size = {w, h};
		vk->clip_rect = clip;
		vk->clip_gen += (vk->clip_gen & 1) ? 2 : 1;
		static u32 s_clip_log = 0;
		if (getenv("XR_SCOPE_DEBUG") && ++s_clip_log % 60 == 1)
			Msg("* [SVP] scope scissor %d,%d %ux%u of %ux%u", clip.offset.x, clip.offset.y, clip.extent.width,
				clip.extent.height, w, h);
	}
	{
		// r__gpu_pass_stats: the scope view's passes are reported as "pip/<pass>", their total as group "pip"
		xrvk::GpuPassScope gpu_pass("pip");
#ifdef __linux__
		::xr_cpu::scope cpu_pip(::xr_cpu::r_pip); // the scope pass around its RenderScene (target copy, optics)
#endif
		PIX_EVENT(SVP_SCENE);
		RenderScene();
		RenderToTarget(rtSVP);
		// a 3DSS lens reads the frame copy its pass made (phase_3DSSReticle), the others the copy above
		const bool lens_3dss = Device.dwFrame - g_scope_pip_3dss_frame <= 2;
		scope_optics::apply(k, view_fov, lens_3dss ? Target->rt_Generic_temp._get() : Target->rt_secondVP._get(), lens_3dss);
		// effects held back for after the upscale (lasers, native HUD) belong to the view that queued them
		GMBase.RGraph.mapHUDNativeUi.clear();
		GMBase.RGraph.mapDlssEffects.clear();
		GMBase.RGraph.mapDlssHudEffects.clear();
		GMBase.RGraph.hasNativeHudAttachments = false;
	}

	vk->shading_rate = 1;
	if (vk->clip_gen & 1)
		++vk->clip_gen;
	svp_rts.Swap();
	constants->hud_params.w = hud_w;
	dlss::EndSecondView();
	vp.inPass = false;
	Device.mView = view;
	Device.mInvView = inv_view;
	Device.vCameraDirection = cam_dir;
	Device.vCameraTop = cam_top;
	Device.vCameraRight = cam_right;
	Device.fFOV = fov;
	Device.mProject = project;
	Device.mFullTransform = full;
	Device.mInvFullTransform = inv_full;
	RCache.set_xform_project(Device.mProject);
	RCache.set_xform_view(Device.mView);
	// once-per-frame caches (light visibility, details, bones) keyed on dwFrame hold the scope view now: the
	// main view takes the next number, as after a stock scope frame (scope N, main N + 1). The game thread runs
	// beside the render: it finishes its frame on N first (its once-per-frame guards would otherwise see two numbers)
	XRay::Engine::WaitGameThreadBody();
	++Device.dwFrame;
	// the game ran a 3DSS scope this way on the frame the scope pass drew (it does not advance during it)
	s_pip_3dss_frame = Device.dwFrame - g_scope_pip_3dss_frame <= 2 ? Device.dwFrame : 0;
	return true;
}

void CRender::RenderUI3DDirect()
{
	HW.pContext->ClearDepthStencilView(HW.pBaseZB, D3D_CLEAR_DEPTH | D3D_CLEAR_STENCIL, 1.0f, 0);

	RCache.set_Z(FALSE);
	RCache.set_RT(HW.pBaseRT, 0);
	GMUI3D.r_dsgraph_render_ui_3d();
}

bool CRender::GetUI3DIconAtlasInfo(u32& width, u32& height, float& resolution)
{
	if (!ps_r4_atlas || !Target || !Target->rt_ui_3d_icons)
		return false;
	width = Target->rt_ui_3d_icons->dwWidth;
	height = Target->rt_ui_3d_icons->dwHeight;
	resolution = clampr(ps_r4_atlas_resolution, 0.1f, 1.f);
	return true;
}

bool CRender::BeginUI3DIconAtlas()
{
	if (ui_3d_icon_atlas_active || !ps_r4_atlas || !Target || !Target->rt_ui_3d_icons)
		return false;

	ui_3d_icon_atlas_active = true;
	ui_3d_icon_project_saved = Device.mProject3DIcons;
	ui_3d_icon_full_transform_saved = Device.mFullTransform3DIcons;

	const u32 width = Target->rt_ui_3d_icons->dwWidth;
	const u32 height = Target->rt_ui_3d_icons->dwHeight;
	// Match the allocated atlas aspect ratio to keep model proportions intact.
	Device.mProject3DIcons.build_projection_ortho(UI_3D_ICON_ORTHO_HEIGHT * float(width) / float(height),
		UI_3D_ICON_ORTHO_HEIGHT, UI_3D_ICON_NEAR_PLANE, UI_3D_ICON_FAR_PLANE);
	Device.mFullTransform3DIcons.mul(Device.mProject3DIcons, Device.mView);

	const ref_rt& raw = Target->rt_ui_3d_icons_raw_msaa ?
		Target->rt_ui_3d_icons_raw_msaa : Target->rt_ui_3d_icons_raw;
	Target->u_setrt(raw, nullptr, nullptr, Target->rt_ui_3d_icons_depth->pZRT);
	Target->set_viewport_size(HW.pContext, width, height);

	const float clear_color[4] = {0.f, 0.f, 0.f, 0.f};
	HW.pContext->ClearRenderTargetView(raw->pRT, clear_color);
	HW.pContext->ClearDepthStencilView(Target->rt_ui_3d_icons_depth->pZRT,
		D3D_CLEAR_DEPTH | D3D_CLEAR_STENCIL, 1.f, 0);
	return true;
}

void CRender::BeginUI3DIconAtlasItem()
{
	// The MT graph retains every submission, including repeated visuals in different cells.
}

void CRender::EndUI3DIconAtlas()
{
	if (!ui_3d_icon_atlas_active)
		return;

	RCache.set_Z(FALSE);
	GMUI3D.r_dsgraph_render_ui_3d();

	// The postprocess expects an ordinary Texture2D. Resolve the multisampled
	// model atlas after all cells have been rendered, before sampling it.
	Target->u_setrt(Target->rt_ui_3d_icons->dwWidth, Target->rt_ui_3d_icons->dwHeight,
		nullptr, nullptr, nullptr, nullptr);
	if (Target->rt_ui_3d_icons_raw_msaa)
		HW.pContext->ResolveSubresource(Target->rt_ui_3d_icons_raw->pSurface, 0,
			Target->rt_ui_3d_icons_raw_msaa->pSurface, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
	Target->phase_ui_3d_icons_postprocess();

	Device.mProject3DIcons = ui_3d_icon_project_saved;
	Device.mFullTransform3DIcons = ui_3d_icon_full_transform_saved;
	Target->u_setrt(Device.dwWidth, Device.dwHeight, HW.pBaseRT, nullptr, nullptr, HW.pBaseZB);
	Target->set_viewport_size(HW.pContext, float(Device.dwWidth), float(Device.dwHeight));
	RCache.set_Z(FALSE);
	ui_3d_icon_atlas_active = false;
}

void CRender::render_forward()
{
	RImplementation.o.distortion = RImplementation.o.distortion_enabled; // enable distorion

	//******* Main render - second order geometry (the one, that doesn't support deffering)
	//.todo: should be done inside "combine" with estimation of of luminance, tone-mapping, etc.
	{
		// level
		phase = PHASE_NORMAL;
		//	Igor: we don't want to render old lods on next frame.
		GMBase.r_dsgraph_render_static(1); // normal level, secondary priority
		CParticlesAsync::Wait();
		if (GMBase.bus_mask_runs()) GMBase.r_dsgraph_bus_keep_forward();
		GMBase.r_dsgraph_render_dynamic(1);
		// Effects held for after the upscaler, if this frame is not reconstructed after all
		if (!Target->DlssEffectsAfterUpscale())
			GMBase.r_dsgraph_render_dlss_effects();
		GMBase.fade_render(); // faded-portals
		GMBase.r_dsgraph_render_sorted(false); // strict-sorted geoms
		if (GMBase.bus_mask_runs()) GMBase.r_dsgraph_render_bus_forward();
		//g_pGamePersistent->Environment().RenderLast(); // rain/thunder-bolts

		// Defer item/attachment UI only when wearable screen glass was captured
		// for this view. Other users keep their original UI timing and pass count.
		if (g_hud)
		{
			PROF_EVENT("render_hud", PROF_CAT(Rendering));
			if (!GMBase.RGraph.hasNativeHudAttachments && g_hud->RenderActiveItemUIQuery())
				GMBase.r_dsgraph_render_hud_ui();
			if (g_hud->RenderCamAttachedUIQuery())
				GMBase.r_dsgraph_render_cam_ui();
		}

		GMBase.r_dsgraph_render_sorted_hud();
	}

	RImplementation.o.distortion = FALSE; // disable distorion
}

// Redotix99: for 3D Shader Based Scopes
void CRender::render_Reticle()
{
	VERIFY(0 == GMBase.RGraph.mapHUDSorted.Distort.size() + GMBase.RGraph.mapStaticSorted.Distort.size() + GMBase.RGraph.mapDynamicSorted.Distort.size());
	RImplementation.o.distortion = RImplementation.o.distortion_enabled;

	GMBase.r_dsgraph_render_ScopeSorted();

	RImplementation.o.distortion = FALSE;
}

void CRender::RenderToTarget(RRT target)
{
	PIX_EVENT(render_to_target);
	ref_rt* RT = nullptr;

	switch (target)
	{
	case rtPDA:
		RT = &Target->rt_ui_pda;
		break;
	case rtSVP:
		RT = &Target->rt_secondVP;
		break;
	default:
		Debug.fatal(DEBUG_INFO, "None or wrong Target specified: %i", target);
		break;
	}

	ID3DTexture2D* pBuffer = nullptr;
#ifdef XR_DX12_BRIDGE
    // PDA and scope copies read the DX11 render image, not the DX12 swapchain.
    R_CHK(HW.GetPresentationSurface(&pBuffer));
#else
	HW.m_pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), (LPVOID*)&pBuffer);
#endif
	// XR_PIP_SCALE: a scaled scope pass still ends at display size (phase_pp draws the scaled scene over the whole
	// back buffer, sampling it by UV: that is the linear upscale), so rt_secondVP and the back buffer stay equal in
	// size and the lens shaders sample a display-size image as before. A copy between different sizes is invalid:
	// never issue one
	D3D_TEXTURE2D_DESC dst_desc, src_desc;
	(*RT)->pSurface->GetDesc(&dst_desc);
	pBuffer->GetDesc(&src_desc);
	if (dst_desc.Width == src_desc.Width && dst_desc.Height == src_desc.Height)
		HW.pContext->CopyResource((*RT)->pSurface, pBuffer);
	else
	{
		static u32 s_logged = 0;
		if (!s_logged++)
			Msg("! RenderToTarget: target %ux%u and back buffer %ux%u differ, copy skipped", dst_desc.Width,
				dst_desc.Height, src_desc.Width, src_desc.Height);
	}
	pBuffer->Release();
}

// r__gpu_pass_stats: the RENDER_SCOPE passes of xrGame and xrEngine (ui_hud, ui_pda_3d, console...) are passes too.
// Their names are wide literals; each gets one narrow copy for the rest of the run (there are a few dozen).
static const char* gpu_pass_scope_name(LPCWSTR name)
{
	struct Entry
	{
		LPCWSTR wide;
		char narrow[32];
	};
	static Entry s_names[48];
	static u32 s_count = 0;
	for (u32 i = 0; i < s_count; ++i)
		if (s_names[i].wide == name)
			return s_names[i].narrow;
	if (!name || s_count == sizeof(s_names) / sizeof(s_names[0]))
		return "render_scope";
	Entry& e = s_names[s_count++];
	e.wide = name;
	u32 n = 0;
	for (; name[n] && n + 1 < sizeof(e.narrow); ++n)
		e.narrow[n] = name[n] < 128 ? char(name[n]) : '?';
	e.narrow[n] = 0;
	return e.narrow;
}

// RENDER_SCOPE nests (it is a scoped object), so one bit per depth says whether that scope opened a pass
static u32 s_scope_pass_bits = 0, s_scope_depth = 0;

u32 CRender::ScopeBegin(LPCWSTR name)
{
	if (s_scope_depth < 32)
	{
		const bool pass = xrvk::gpu_pass_detail::active;
		if (pass)
		{
			xrvk::gpu_pass_begin(gpu_pass_scope_name(name));
			s_scope_pass_bits |= 1u << s_scope_depth;
		}
		else
			s_scope_pass_bits &= ~(1u << s_scope_depth);
	}
	++s_scope_depth;
	return ps_r__gpu_timeline ? gpu_timeline::scope_begin(name) : gpu_timeline::no_scope;
}

void CRender::ScopeEnd(u32 scope)
{
	if (scope != gpu_timeline::no_scope)
		gpu_timeline::scope_end(scope);
	if (!s_scope_depth)
		return;
	--s_scope_depth;
	if (s_scope_depth < 32 && (s_scope_pass_bits >> s_scope_depth & 1u))
		xrvk::gpu_pass_end();
}
