#include "stdafx.h"
#include "../../xrEngine/IGame_Persistent.h"
#include "../../xrEngine/IRenderable.h"
#include "FBasicVisual.h"

#include "R_sun_support.h"
#include "vkCore.h"
float grass_shadow_cascades(); // xrRender_console.cpp
#ifdef USE_VK
#include "../../xrEngine/Fmesh.h"
#include "FVisual.h"
#include <array>
#include "ab_select.h"
#endif

constexpr float tweak_COP_initial_offs = 1200.f;

float OLES_SUN_LIMIT_27_01_07 = 100.f;

//////////////////////////////////////////////////////////////////////////
// tables to calculate view-frustum bounds in world space
// note: D3D uses [0..1] range for Z
static Fvector3 corners[8] = {
	{-1, -1, 0}, {-1, -1, +1},
	{-1, +1, +1}, {-1, +1, 0},
	{+1, +1, +1}, {+1, +1, 0},
	{+1, -1, +1}, {+1, -1, 0}
};
static int facetable[6][4] = {
	{6, 7, 5, 4}, {1, 0, 7, 6},
	{1, 2, 3, 0}, {3, 2, 4, 5},
	// near and far planes
	{0, 3, 5, 7}, {1, 6, 4, 2},
};

//////////////////////////////////////////////////////////////////////////
Fvector3 wform(Fmatrix& m, Fvector3 const& v)
{
	Fvector4 r;
	r.x = v.x * m._11 + v.y * m._21 + v.z * m._31 + m._41;
	r.y = v.x * m._12 + v.y * m._22 + v.z * m._32 + m._42;
	r.z = v.x * m._13 + v.y * m._23 + v.z * m._33 + m._43;
	r.w = v.x * m._14 + v.y * m._24 + v.z * m._34 + m._44;
	// VERIFY		(r.w>0.f);
	float invW = 1.0f / r.w;
	Fvector3 r3 = { r.x * invW, r.y * invW, r.z * invW };
	return r3;
}

#if RENDER == R_R4
// r4_sun_cascade_cache: the far cascade holds most of the sun's casters (a 160 m map), and while the view and the
// sun barely change its map stays the same. After it is drawn the map is copied aside; for the next frames it is
// copied back instead of culled and drawn again. Its fit follows the view direction (compute_caster_model_fixed),
// so turning invalidates it too. Moving objects in the far range show their shadow up to that many frames late.
// The fit also follows the view's projection: the frustum rays that build the far cascade's side planes and its
// shift come from the projection (compute_caster_model_fixed), so a narrow scope view (r__true_pip pass or stock
// SVP frame) fits a different far map than the wide main view. So each view keeps its own copy (main view:
// rt_smap_depth_far, scope view: rt_smap_depth_far_scope) and never touches the other's, the main view's copy survives
// ADS, and each copy is keyed on the projection it was fitted with (a FOV change of the view itself, zoom or aspect,
// misses). The scope copy target is made on the scope view's first stored far map and dropped after the scope view
// has not drawn for sun_far_scope_idle_frames. A device reset drops both copies: a new copy target may get the old
// surface pointer back. r4_sun_cascade_cache_legacy 1 restores the old key (one copy shared by both views) for the A/B.
extern int ps_r4_sun_cascade_cache;
extern int ps_r4_sun_cascade_cache_legacy;
extern int ps_r4_sun_middle_static_cache;
namespace
{
	struct SunFarCache
	{
		bool valid = false;
		u32 frame = 0;
		u32 reset_gen = 0;
		Fvector cam_pos{}, cam_dir{}, sun_dir{};
		Fmatrix project{};
		Fmatrix xform{};
		ID3DTexture2D* saved_in = nullptr; // a new copy target (device reset, smap size) holds nothing yet
	} s_sun_far[2]; // [0] main view, [1] scope view

	// Re-aiming within a few seconds keeps the scope copy instead of allocating a far-map-sized target per ADS
	constexpr u32 sun_far_scope_idle_frames = 600;
	u32 s_sun_far_scope_frame = 0; // Device.dwFrame the scope view last took the sun view with its own copy

	// The view the cascades are fitted to is a scope view: taken with sun_view on the main thread, so the culling
	// part (worker under r4_sun_parallel_cull) and the draw part agree on it
	bool s_sun_view_scope = false;
	bool s_sun_view_legacy = false; // r4_sun_cascade_cache_legacy, taken with the view for the same reason

	struct SunFarCacheReset : public pureDeviceReset
	{
		u32 gen = 0;
		bool registered = false;
		void OnDeviceReset() override { ++gen; }
	} s_sun_far_reset;

	// the legacy key shares the main view's copy with the scope view (the old behaviour)
	u32 sun_far_slot()
	{
		return s_sun_view_scope && !s_sun_view_legacy ? 1 : 0;
	}

	ref_rt& sun_far_copy(CRenderTarget* target)
	{
		return sun_far_slot() ? target->rt_smap_depth_far_scope : target->rt_smap_depth_far;
	}

	void sun_far_cache_take_view()
	{
		s_sun_view_scope = Device.m_SecondViewport.IsSVPFrame();
		s_sun_view_legacy = ps_r4_sun_cascade_cache_legacy != 0;
		if (!s_sun_far_reset.registered) // main thread, before the first far map is stored
		{
			Device.seqDeviceReset.Add(&s_sun_far_reset, REG_PRIORITY_HIGH);
			s_sun_far_reset.registered = true;
		}
		if (sun_far_slot())
			s_sun_far_scope_frame = Device.dwFrame;
	}

	// Main thread, with no cascade culling on a worker (it reads the copy targets). Runs for every scene view, also
	// when the sun pass is skipped, so the scope copy goes away once the scope view stops drawing its sun
	void sun_far_cache_evict_idle(CRenderTarget* target)
	{
		if (!target->rt_smap_depth_far_scope || Device.dwFrame - s_sun_far_scope_frame <= sun_far_scope_idle_frames)
			return;
		target->rt_smap_depth_far_scope.destroy();
		s_sun_far[1].valid = false;
		s_sun_far[1].saved_in = nullptr;
	}

	bool same_projection(const Fmatrix& a, const Fmatrix& b)
	{
		// FOV (_11, _22), depth range (_33, _43) and the perspective/ortho switch (_34, _44)
		const float m[] = { a._11 - b._11, a._22 - b._22, a._33 - b._33, a._43 - b._43, a._34 - b._34, a._44 - b._44 };
		const float s[] = { a._11, a._22, a._33, a._43, 1.f, 1.f };
		for (u32 i = 0; i < 6; ++i)
			if (_abs(m[i]) > 1e-3f * _max(1.f, _abs(s[i])))
				return false;
		return true;
	}

	bool sun_far_cache_fresh(const light* sun, CRenderTarget* target, const sun::view& view)
	{
		const SunFarCache& c = s_sun_far[sun_far_slot()];
		const ref_rt& copy = sun_far_copy(target);
		const bool legacy = s_sun_view_legacy;
		return ps_r4_sun_cascade_cache > 0 && copy && c.valid && c.saved_in == copy->pSurface &&
			(legacy || (c.reset_gen == s_sun_far_reset.gen && same_projection(view.project, c.project))) &&
			Device.dwFrame - c.frame < u32(ps_r4_sun_cascade_cache) &&
			view.position.distance_to_sqr(c.cam_pos) < 4.f * 4.f &&
			view.direction.dotproduct(c.cam_dir) > 0.996f && // ~5 degrees
			sun->direction.dotproduct(c.sun_dir) > 0.99999f;
	}

#ifdef USE_VK
	// Probe only. Static capture includes wind-animated trees, progressive meshes and mod passes.
	// Measure the ordinary single-pass depth subset without changing any queues or reusing depth.
	// Even a matching shader name is insufficient to certify a replacement shader.
	bool middle_depth_candidate(const R_dsgraph::RenderPacket& p, u32& base_draws)
	{
		const auto& item = p.item;
		const auto* v = item.pVisual;
		if (!v || v->Type != MT_NORMAL || item.pMatrix || item.pObject || item.b_hud_mode || item.fov != 0 ||
			p.pGS || p.pHS || p.pDS || !p.pVS || !p.pPS || !v->shader)
			return false;

		const auto* sh = v->shader->E[SE_R2_SHADOW]._get();
		if (!sh || sh->passes.size() != 1 || !sh->passes[0] || sh->flags.isWater || sh->flags.bStrictB2F)
			return false;
		const auto& pass = *sh->passes[0];
		if (!pass.ps || !pass.state || !p.pVS->vs || pass.vs._get() != p.pVS ||
			pass.ps->ps != p.pPS || pass.state->state != p.pState || pass.constants._get() != p.pCS ||
			xr_strcmp(*p.pVS->cName, "shadow_direct_base") || xr_strcmp(*pass.ps->cName, "dumb"))
			return false;
		++base_draws;

		const auto& state = pass.state->state_code;
		if (!state.get_RS(D3DRS_ZWRITEENABLE, FALSE) || !state.get_RS(D3DRS_ZENABLE, TRUE) ||
			state.get_RS(D3DRS_ZFUNC, 0) != D3DCMP_LESSEQUAL ||
			state.get_RS(D3DRS_ALPHABLENDENABLE, TRUE) || state.get_RS(D3DRS_ALPHATESTENABLE, TRUE) ||
			state.get_RS(D3DRS_STENCILENABLE, FALSE) || state.get_RS(D3DRS_COLORWRITEENABLE, ~0u) ||
			(p.pTextures && !p.pTextures->empty()) || !p.pCS || p.pCS->table.size() != 1)
			return false;
		const auto& matrix = *p.pCS->table.front();
		return matrix.type == RC_float && matrix.vs.cls == RC_4x4 && matrix.vs.size == sizeof(Fmatrix) &&
			(matrix.destination & ~RC_dest_vertex_cb_index_mask) == RC_dest_vertex &&
			(!xr_strcmp(*matrix.name, "m_WVP") || !xr_strcmp(*matrix.name, "m_VP"));
	}

	// The level loader uses DEFAULT buffers. No level buffer is certified immutable, so matching
	// bindings only identify potential reuse. Compare sorted multisets without dereferencing old resources.
	using MiddleCaster = std::array<uintptr_t, 14>;
	struct MiddleProbe
	{
		std::vector<MiddleCaster> previous, current;
		u32 start_calls = 0, start_polys = 0;
		Fmatrix xform{}, project{};
		Fvector direction{}, position{};
		u32 generation = 0;
		const void* level = nullptr;
		const void* sector = nullptr;
		const void* depth = nullptr;
		struct
		{
			u32 first_frame = 0, samples = 0, transforms = 0, projections = 0, suns = 0, sets = 0, matches = 0;
			u32 base_draws = 0, candidates = 0, nonempty = 0, invalid = 0;
			u32 static_draws = 0, dynamic_draws = 0, total_draws = 0;
			u64 total_primitives = 0, candidate_primitives = 0, matched_primitives = 0;
		} counts;
	};

	MiddleProbe* begin_middle_probe(sun::cascade& cascade, const sun::view& view, const light& sun,
		CRenderTarget* target, const CSector* sector)
	{
		static MiddleProbe probes[2];
		if (!ps_r4_sun_middle_static_cache)
		{
			for (auto& probe : probes)
				if (probe.depth || probe.counts.samples)
					probe = {};
			return nullptr;
		}

		auto& probe = probes[s_sun_view_scope];
		auto& n = probe.counts;
		// Count renders of this view. Core.dwFrame stays common to both halves of True PiP.
		if (!n.samples)
			n.first_frame = Core.dwFrame;
		const auto* depth = target->rt_smap_depth ? target->rt_smap_depth->pSurface : nullptr;
		const bool valid = depth && g_pGameLevel && sector && _valid(cascade.xform) && _valid(view.project) &&
			_valid(sun.direction) && _valid(sun.position);
		const bool comparable = valid && probe.depth == depth && probe.generation == s_sun_far_reset.gen &&
			probe.level == g_pGameLevel && probe.sector == sector;
		n.invalid += !valid;
		probe.current.clear();
		const auto& graph = cascade.GMCascade.RGraph;
		n.static_draws += u32(graph.mapStaticPasses[0][0].size());
		n.dynamic_draws += u32(graph.mapDynamicPasses[0][0].size());
		u64 primitives = 0;
		for (const auto& packet : graph.mapStaticPasses[0][0])
		{
			if (!middle_depth_candidate(packet, n.base_draws))
				continue;
			const auto* visual = static_cast<const Fvisual*>(packet.item.pVisual);
			const IRender_Mesh* mesh = visual->m_fast ? visual->m_fast : visual;
			const auto* geom = mesh->rm_geom._get();
			if (!geom || !geom->dcl || !geom->vb || !geom->ib || !geom->vb_stride || !mesh->dwPrimitives)
				continue;
			primitives += mesh->dwPrimitives;
			probe.current.push_back({uintptr_t(visual), uintptr_t(geom), uintptr_t(geom->dcl._get()),
				geom->vb_stride, uintptr_t(geom->vb), uintptr_t(geom->ib), mesh->vBase, mesh->vCount,
				mesh->iBase, mesh->dwPrimitives, uintptr_t(packet.pVS->vs), uintptr_t(packet.pPS),
				uintptr_t(packet.pState), uintptr_t(packet.pCS)});
		}
		std::sort(probe.current.begin(), probe.current.end());
		const bool same_transform = comparable && !memcmp(&probe.xform, &cascade.xform, sizeof(Fmatrix));
		const bool same_projection = comparable && !memcmp(&probe.project, &view.project, sizeof(Fmatrix));
		const bool same_sun = comparable && !memcmp(&probe.direction, &sun.direction, sizeof(Fvector)) &&
			!memcmp(&probe.position, &sun.position, sizeof(Fvector));
		const bool same_set = comparable && !probe.current.empty() && probe.previous == probe.current;
		const bool match = same_transform && same_projection && same_sun && same_set;
		n.transforms += same_transform;
		n.projections += same_projection;
		n.suns += same_sun;
		n.sets += same_set;
		n.matches += match;
		n.candidate_primitives += primitives;
		if (match)
			n.matched_primitives += primitives;
		n.candidates += u32(probe.current.size());
		n.nonempty += !probe.current.empty();
		probe.previous.swap(probe.current);
		probe.generation = s_sun_far_reset.gen;
		probe.depth = valid ? depth : nullptr;
		probe.level = g_pGameLevel;
		probe.sector = sector;
		probe.xform = cascade.xform;
		probe.project = view.project;
		probe.direction = sun.direction;
		probe.position = sun.position;
		probe.start_calls = RCache.stat.calls;
		probe.start_polys = RCache.stat.polys;
		return &probe;
	}

	void end_middle_probe(MiddleProbe& probe)
	{
		// Queue counts above cover priority zero, pass zero. Backend deltas include the actual
		// LODs, all material passes, dynamic geometry, grass instances and forward shadows.
		auto& n = probe.counts;
		n.total_draws += RCache.stat.calls - probe.start_calls;
		n.total_primitives += RCache.stat.polys - probe.start_polys;
		if (++n.samples == 600)
		{
			Msg("* sun middle probe view=%s frames=%u..%u samples=%u invalid=%u "
				"xform_repeats=%u projection_repeats=%u sun_repeats=%u "
				"static_draws=%u dynamic_draws=%u total_draws=%u "
				"base_draws=%u candidate_draws=%u nonempty=%u set_repeats=%u would_hit=%u would_miss=%u "
				"total_primitives=%llu candidate_primitives=%llu matched_primitives=%llu mode=count_only",
				s_sun_view_scope ? "scope" : "main", n.first_frame, Core.dwFrame, n.samples, n.invalid,
				n.transforms, n.projections, n.suns,
				n.static_draws, n.dynamic_draws, n.total_draws,
				n.base_draws, n.candidates, n.nonempty, n.sets, n.matches, n.samples - n.matches,
				static_cast<unsigned long long>(n.total_primitives), static_cast<unsigned long long>(n.candidate_primitives),
				static_cast<unsigned long long>(n.matched_primitives));
			n = {};
		}
	}
#endif
}
#endif

void CRender::init_cacades()
{
	u32 cascade_count = 3;
	m_sun_cascades.resize(cascade_count);

	float fBias = -0.0000025f;
	//	float size = MAP_SIZE_START;
	m_sun_cascades[0].reset_chain = true;
	m_sun_cascades[0].size = ps_ssfx_shadow_cascades.x; //20
	m_sun_cascades[0].bias = m_sun_cascades[0].size * fBias;

	m_sun_cascades[1].size = ps_ssfx_shadow_cascades.y; //40
	m_sun_cascades[1].bias = m_sun_cascades[1].size * fBias;

	m_sun_cascades[2].size = ps_ssfx_shadow_cascades.z; //160
	m_sun_cascades[2].bias = m_sun_cascades[2].size * fBias;

	// 	for( u32 i = 0; i < cascade_count; ++i )
	// 	{
	// 		m_sun_cascades[i].size = size;
	// 		size *= MAP_GROW_FACTOR;
	// 	}
	/// 	m_sun_cascades[m_sun_cascades.size()-1].size = 80;
}

// r4_sun_parallel_cull: the cascades' culling (frustum fit, sector walk, static geometry) needs only the camera and
// the sun of this frame and writes only the cascades' own graphs, so it runs on a worker while the main thread
// culls and draws the scene; the sun pass then only captures dynamic objects and draws. With XR_VK_AB only
// variant B culls on the worker, so one run compares both.
extern int ps_r4_sun_parallel_cull;
static bool sun_parallel_cull()
{
	if (xrvk::ab_old_path("sun_cull"))
		return false;
	return ps_r4_sun_parallel_cull != 0;
}

void CRender::render_sun_cascades_begin()
{
	render_sun_cascades_wait(); // a frame that never reached the sun pass
	sun_cull_started = sun_parallel_cull();
	if (!sun_cull_started)
		return;
	sun_view.take(); // the HUD and 3D icons swap Device's matrices while the worker runs
#if RENDER == R_R4
	sun_far_cache_take_view();
#endif
	sun_chain_saved = m_sun_cascades.back().reset_chain;
	if (Target->need_to_render_sunshafts())
		m_sun_cascades.back().reset_chain = true;
	sun_cascades_task.run([this]()
	{
		for (u32 i = 0; i < m_sun_cascades.size(); ++i)
			render_sun_cascade(i, 1);
	});
}

void CRender::render_sun_cascades_wait()
{
	if (sun_cull_started)
	{
		sun_cascades_task.wait();
		sun_cull_started = false;
		m_sun_cascades.back().reset_chain = sun_chain_saved;
	}
#if RENDER == R_R4
	// RenderScene calls this for every view before the combine, with or without a sun pass
	sun_far_cache_evict_idle(Target);
#endif
}

void CRender::render_sun_cascades()
{
	const bool culled = sun_cull_started;
	if (culled)
		sun_cascades_task.wait();
	else
	{
		sun_view.take();
#if RENDER == R_R4
		sun_far_cache_take_view();
#endif
		sun_chain_saved = m_sun_cascades.back().reset_chain;
		if (Target->need_to_render_sunshafts())
			m_sun_cascades.back().reset_chain = true;
	}
	sun_cull_started = false;

	for (u32 i = 0; i < m_sun_cascades.size(); ++i)
		render_sun_cascade(i, culled ? 2 : 3);

	m_sun_cascades.back().reset_chain = sun_chain_saved;
}

void CRender::render_sun_cascade(u32 cascade_ind, u32 parts)
{
	PROF_EVENT("Render Cascade", PROF_CAT(Rendering));
	light* fuckingsun = (light*)Lights.sun_adapted._get();
	sun::cascade& cascade = m_sun_cascades[cascade_ind];

	CFrustum& cull_frustum = cascade.cull_frustum;
	xr_vector<Fplane> cull_planes;
	Fvector3& cull_COP = cascade.cull_COP;
	Fmatrix& cull_xform = cascade.cull_xform;

#if RENDER == R_R4
	const bool far_cascade = cascade_ind == m_sun_cascades.size() - 1;
	if (parts & 1)
		cascade.far_cached = far_cascade && sun_far_cache_fresh(fuckingsun, Target, sun_view);
	const bool far_cached = cascade.far_cached;
	if (far_cached && (parts & 2))
	{
		xrvk::GpuPassScope gpu_pass("smap"); // r__gpu_pass_stats (the cached map's copy)
		PROF_EVENT("Render Cascade: cached far map", PROF_CAT(Rendering));
		const SunFarCache& c = s_sun_far[sun_far_slot()];
		cascade.xform = c.xform;
		fuckingsun->X.D.combine = c.xform;
		HW.pContext->CopyResource(Target->rt_smap_depth->pSurface, sun_far_copy(Target)->pSurface);
	}
#else
	const bool far_cached = false;
#endif
	if (!far_cached && (parts & 1))
	{
		{
			PROF_EVENT("Render Cascade: Prepass", PROF_CAT(Rendering));

			// calculate view-frustum bounds in world space
			Fmatrix ex_project, ex_full, ex_full_inverse;
			{
				ex_project = sun_view.project;
				ex_full.mul(ex_project, sun_view.view);
				D3DXMatrixInverse((D3DXMATRIX*)&ex_full_inverse, 0, (D3DXMATRIX*)&ex_full);
			}

			// Compute volume(s) - something like a frustum for infinite directional light
			// Also compute virtual light position and sector it is inside
			{
				FPU::m64r();
				// Lets begin from base frustum
				Fmatrix fullxform_inv = ex_full_inverse;
				//******************************* Need to be placed after cuboid built **************************

				// COP - 100 km away
				cull_COP.mad(sun_view.position, fuckingsun->direction, -tweak_COP_initial_offs);			

				// Create approximate ortho-xform
				// view: auto find 'up' and 'right' vectors
				Fmatrix mdir_View, mdir_Project;
				Fvector L_dir, L_up, L_right, L_pos;
				L_pos.set(fuckingsun->position);
				L_dir.set(fuckingsun->direction).normalize();
				L_right.set(1, 0, 0);
				if (_abs(L_right.dotproduct(L_dir)) > .99f) L_right.set(0, 0, 1);
				L_up.crossproduct(L_dir, L_right).normalize();
				L_right.crossproduct(L_up, L_dir).normalize();
				mdir_View.build_camera_dir(L_pos, L_dir, L_up);


				//////////////////////////////////////////////////////////////////////////
		#ifdef	_DEBUG
				typedef FixedConvexVolume<true> t_cuboid;
		#else
				typedef FixedConvexVolume<false> t_cuboid;
		#endif

				static t_cuboid light_cuboid;
				light_cuboid.view_frustum_rays.clear();
				{
					// Initialize the first cascade rays, then each cascade will initialize rays for next one.
					if (cascade_ind == 0 || cascade.reset_chain)
					{
						Fvector3 near_p, edge_vec;
						for (int p = 0; p < 4; p++)
						{
							// 					Fvector asd = sun_view.direction;
							// 					asd.mul(-2);
							// 					asd.add(sun_view.position);
							// 					near_p		= sun_view.position;//wform		(fullxform_inv,asd); //
							near_p = wform(fullxform_inv, corners[facetable[4][p]]);

							edge_vec = wform(fullxform_inv, corners[facetable[5][p]]);
							edge_vec.sub(near_p);
							edge_vec.normalize();

							light_cuboid.view_frustum_rays.push_back(sun::ray(near_p, edge_vec));
						}
					}
					else
						light_cuboid.view_frustum_rays = cascade.rays;

					light_cuboid.view_ray.P = sun_view.position;
					light_cuboid.view_ray.D = sun_view.direction;
					light_cuboid.light_ray.P = L_pos;
					light_cuboid.light_ray.D = L_dir;
				}

				// THIS NEED TO BE A CONSTATNT
				Fplane light_top_plane;
				light_top_plane.build_unit_normal(L_pos, L_dir);
				float dist = light_top_plane.classify(sun_view.position);

				float map_size = cascade.size;
				D3DXMatrixOrthoOffCenterLH((D3DXMATRIX*)&mdir_Project, -map_size * 0.5f, map_size * 0.5f, -map_size * 0.5f,
																	map_size * 0.5f, 0.1, dist + map_size);

				// build viewport xform
				float view_dim = float(o.smapsize);
				Fmatrix m_viewport = {
					view_dim / 2.f, 0.0f, 0.0f, 0.0f,
					0.0f, -view_dim / 2.f, 0.0f, 0.0f,
					0.0f, 0.0f, 1.0f, 0.0f,
					view_dim / 2.f, view_dim / 2.f, 0.0f, 1.0f
				};
				Fmatrix m_viewport_inv;
				D3DXMatrixInverse((D3DXMATRIX*)&m_viewport_inv, 0, (D3DXMATRIX*)&m_viewport);

				// snap view-position to pixel
				cull_xform.mul(mdir_Project, mdir_View);
				Fmatrix cull_xform_inv;
				cull_xform_inv.invert(cull_xform);


				//		light_cuboid.light_cuboid_points.reserve		(9);
				for (int p = 0; p < 8; p++)
					light_cuboid.light_cuboid_points[p] = wform(cull_xform_inv, corners[p]);

				// only side planes
				for (int plane = 0; plane < 4; plane++)
				{
					for (int pt = 0; pt < 4; pt++)
						light_cuboid.light_cuboid_polys[plane].points[pt] = facetable[plane][pt];
				}


				Fvector lightXZshift;
				light_cuboid.compute_caster_model_fixed(cull_planes, lightXZshift, cascade.size, cascade.reset_chain);
				Fvector proj_view = sun_view.direction;
				proj_view.y = 0;
				proj_view.normalize();
				//			lightXZshift.mad(proj_view, 20);

				// Initialize rays for the next cascade
				if (cascade_ind < m_sun_cascades.size() - 1)
					m_sun_cascades[cascade_ind + 1].rays = light_cuboid.view_frustum_rays;

	#ifdef _DEBUG
				static bool draw_debug = false;
				if (draw_debug && cascade_ind == 0)
					for (u32 it = 0; it < cull_planes.size(); it++)
						Target->dbg_addplane(cull_planes[it], it * 0xFFF);
	#endif

				Fvector cam_shifted = L_pos;
				cam_shifted.add(lightXZshift);

				// rebuild the view transform with the shift.
				mdir_View.identity();
				mdir_View.build_camera_dir(cam_shifted, L_dir, L_up);
				cull_xform.identity();
				cull_xform.mul(mdir_Project, mdir_View);
				cull_xform_inv.invert(cull_xform);


				// Create frustum for query
				cull_frustum._clear();
				for (u32 p = 0; p < cull_planes.size(); p++)
					cull_frustum._add(cull_planes[p]);

				{
					Fvector cam_proj = sun_view.position;
					const float align_aim_step_coef = 4.f;
					cam_proj.set(floorf(cam_proj.x / align_aim_step_coef) + align_aim_step_coef / 2,
											floorf(cam_proj.y / align_aim_step_coef) + align_aim_step_coef / 2,
											floorf(cam_proj.z / align_aim_step_coef) + align_aim_step_coef / 2);
					cam_proj.mul(align_aim_step_coef);
					Fvector cam_pixel = wform(cull_xform, cam_proj);
					cam_pixel = wform(m_viewport, cam_pixel);
					Fvector shift_proj = lightXZshift;
					cull_xform.transform_dir(shift_proj);
					m_viewport.transform_dir(shift_proj);

					const float align_granularity = 4.f;
					shift_proj.x = shift_proj.x > 0 ? align_granularity : -align_granularity;
					shift_proj.y = shift_proj.y > 0 ? align_granularity : -align_granularity;
					shift_proj.z = 0;

					cam_pixel.x = cam_pixel.x / align_granularity - floorf(cam_pixel.x / align_granularity);
					cam_pixel.y = cam_pixel.y / align_granularity - floorf(cam_pixel.y / align_granularity);
					cam_pixel.x *= align_granularity;
					cam_pixel.y *= align_granularity;
					cam_pixel.z = 0;

					cam_pixel.sub(shift_proj);

					m_viewport_inv.transform_dir(cam_pixel);
					cull_xform_inv.transform_dir(cam_pixel);
					Fvector diff = cam_pixel;
					static float sign_test = -1.f;
					diff.mul(sign_test);
					Fmatrix adjust;
					adjust.translate(diff);
					cull_xform.mulB_44(adjust);
				}

				cascade.xform = cull_xform;

				s32 limit = o.smapsize - 1;
				fuckingsun->X.D.minX = 0;
				fuckingsun->X.D.maxX = limit;
				fuckingsun->X.D.minY = 0;
				fuckingsun->X.D.maxY = limit;

				// full-xform
				FPU::m24r();
			}
		}

		// Begin SMAP-render
	    {
	        PROF_EVENT("Render Cascade: SMAP traverse", PROF_CAT(Rendering));
	        cascade.GMCascade.traverse(pOutdoorSector, cascade.cull_frustum, cascade.cull_COP, cascade.cull_xform, PHASE_SMAP);
	        cascade.GMCascade.r_dsgraph_capture_static();
	    }
	}
	if (!far_cached && (parts & 2))
	{
		// per cascade, so the cost of each (near, middle, far) can be told apart in the main and the scope view
		static const char* const smap_names[] = {"smap0", "smap1", "smap2", "smap"};
		xrvk::GpuPassScope gpu_pass(smap_names[cascade_ind < 3 ? cascade_ind : 3]); // r__gpu_pass_stats; parts & 2 runs on the render thread
	    {
	        PROF_EVENT("Render Cascade: SMAP dynamic", PROF_CAT(Rendering));
	        phase = PHASE_SMAP;
	        cascade.GMCascade.r_dsgraph_capture_dynamic();
	    }

#if RENDER == R_R4 && defined(USE_VK)
		// Both queues are populated now, and rendering will consume them.
		auto* middle = cascade_ind == 1 ? begin_middle_probe(cascade, sun_view, *fuckingsun, Target, pOutdoorSector) : nullptr;
#endif

	    // with no casters the map is neither cleared nor drawn: it still holds the previous cascade
	    bool smap_drawn = false;

	    // Finalize & Cleanup
	    {
	        PROF_EVENT("Render Cascade: SMAP Finalize", PROF_CAT(Rendering));

	        fuckingsun->X.D.combine = cull_xform;

	        // Render shadow-map
	        //. !!! We should clip based on shrinked frustum (again)
	        {
	            bool bDeffered_Shadows = cascade.GMCascade.RGraph.mapStaticPasses[0][0].size() || cascade.GMCascade.RGraph.mapDynamicPasses[0][0].size();
	            bool bForward_Shadows = cascade.GMCascade.RGraph.mapStaticPasses[1][0].size() || cascade.GMCascade.RGraph.mapDynamicPasses[1][0].size() || cascade.GMCascade.RGraph.mapStaticSorted.Sorted.size() || cascade.GMCascade.RGraph.mapDynamicSorted.Sorted.size();
	            if (bDeffered_Shadows || bForward_Shadows)
	            {
	#if defined(USE_DX10) || defined(USE_DX11)
	                PIX_EVENT(SE_SUN_SMAP);
	#endif
	                Target->phase_smap_direct(fuckingsun, SE_SUN_FAR);
	                smap_drawn = true;
	                RCache.set_xform_world(Fidentity);
	                RCache.set_xform_view(Fidentity);
	                RCache.set_xform_project(fuckingsun->X.D.combine);
	                cascade.GMCascade.r_dsgraph_render_graph(0);

	                if (cascade_ind < grass_shadow_cascades())
	                {
	#if defined(USE_DX10) || defined(USE_DX11)
	                    PIX_EVENT(SE_SUN_SMAP_GRASS);
	#endif
	                    float fade = dm_fade * dm_fade * _max(ps_ssfx_grass_shadows.y, .35f);
	                    // Blades beyond the box of the cascade only cost vertices. The box is that wide across the
	                    // light: the lower the sun, the farther it reaches over the ground
	                    if (!xrvk::ab_old_path("grass_near"))
	                        fade = _min(fade, _sqr(cascade.size * 1.5f / _max(_abs(fuckingsun->direction.y), .25f) + 4.f));
	                    Details->fade_distance = fade;
	                    Details->Render();
	                }

	                fuckingsun->X.D.transluent = FALSE;
	                if (bForward_Shadows)
	                {
	                    fuckingsun->X.D.transluent = TRUE;
	                    Target->phase_smap_direct_tsh(fuckingsun, SE_SUN_FAR);
	                    cascade.GMCascade.r_dsgraph_render_graph(1);			// normal level, secondary priority
	                    cascade.GMCascade.r_dsgraph_render_sorted();			// strict-sorted geoms
	                }
	            }
	        }

	        // End SMAP-render
	    }	
#if RENDER == R_R4
#ifdef USE_VK
		if (middle)
			end_middle_probe(*middle);
#endif
		if (far_cascade && Target->rt_smap_depth_far) // no main copy: the cache was off when the targets were made
		{
			// translucent casters draw into a colour map the other cascades overwrite: such a frame is not kept.
			// transluent is only set by a drawn map, so it is checked after smap_drawn.
			SunFarCache& c = s_sun_far[sun_far_slot()];
			c.valid = ps_r4_sun_cascade_cache > 0 && smap_drawn && !fuckingsun->X.D.transluent;
			if (c.valid && sun_far_slot())
				Target->create_smap_depth_far_scope();
			const ref_rt& copy = sun_far_copy(Target);
			c.valid = c.valid && copy;
			if (c.valid)
			{
				HW.pContext->CopyResource(copy->pSurface, Target->rt_smap_depth->pSurface);
				c.frame = Device.dwFrame;
				c.cam_pos = sun_view.position;
				c.cam_dir = sun_view.direction;
				c.sun_dir = fuckingsun->direction;
				c.project = sun_view.project;
				c.reset_gen = s_sun_far_reset.gen;
				c.xform = cascade.xform;
				c.saved_in = copy->pSurface;
			}
		}
#endif
	}

	if (!(parts & 2))
		return;

	// Accumulate
	xrvk::GpuPassScope gpu_pass("accum"); // r__gpu_pass_stats, to the end of the cascade
	PROF_EVENT("Render Cascade: Accumulate", PROF_CAT(Rendering));
	Target->phase_accumulator();

#if defined(USE_DX10) || defined(USE_DX11)
	if (Target->use_minmax_sm_this_frame())
	{
#if defined(USE_DX10) || defined(USE_DX11)
		PIX_EVENT(SE_SUN_NEAR_MINMAX_GENERATE);
#endif
		Target->create_minmax_SM();
	}
#endif

#if defined(USE_DX10) || defined(USE_DX11)
	PIX_EVENT(SE_SUN_NEAR);
#endif

	if (cascade_ind == 0)
		Target->accum_direct_cascade(SE_SUN_NEAR, cascade.xform, cascade.xform,
		                             cascade.bias);
	else if (cascade_ind < m_sun_cascades.size() - 1)
		Target->accum_direct_cascade(SE_SUN_MIDDLE, cascade.xform,
		                             m_sun_cascades[cascade_ind - 1].xform, cascade.bias);
	else
		Target->accum_direct_cascade(SE_SUN_FAR, cascade.xform,
		                             m_sun_cascades[cascade_ind - 1].xform, cascade.bias);

	// Restore XForms
	RCache.set_xform_world(Fidentity);
	RCache.set_xform_view(sun_view.view);
	RCache.set_xform_project(sun_view.project);
}
