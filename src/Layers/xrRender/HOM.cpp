// HOM.cpp: implementation of the CHOM class.
//
//////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#include "HOM.h"
#include "occRasterizer.h"
#include "../../xrEngine/GameFont.h"

#include "../../xrCore/profiler.h"

#include "dxRenderDeviceRender.h"

float psOSSR = .001f;

void __stdcall CHOM::MT_RENDER()
{
	Build(false);
}

void __stdcall CHOM::MT_RENDER_FRAME_START()
{
	Build(true);
}

void CHOM::Build(bool frame_start_view)
{
	PROF_EVENT("Render HOM", PROF_CAT(Visibility));

	xrCriticalSectionGuard guard(m_mt_render_guard);
	const u32 current_frame = Device.dwFrame;

	bool b_main_menu_is_active = (g_pGamePersistent->m_pMainMenu && g_pGamePersistent->m_pMainMenu->IsActive());
	if (b_main_menu_is_active)
	{
		MT_frame_rendered.store(current_frame, std::memory_order_release);
		return;
	}

	if (MT_frame_rendered.load(std::memory_order_acquire) != current_frame)
	{
		// One read of the view for every build input. The parallel task runs beside the render thread, which may
		// swap the camera for the true PiP scope pass, so it reads the frame-start copies the device writes before
		// starting it (device.cpp, "Matrices"); they equal the live camera unless a swap overlaps the task.
		m_build.frame = current_frame;
		if (frame_start_view)
		{
			m_build.full = Device.mFullTransform_saved;
			m_build.view = Device.mView_saved;
			m_build.project = Device.mProject_saved;
			m_build.pos = Device.vCameraPosition_saved;
		}
		else
		{
			m_build.full = Device.mFullTransform;
			m_build.view = Device.mView;
			m_build.project = Device.mProject;
			m_build.pos = Device.vCameraPosition;
		}
		CFrustum ViewBase;
		ViewBase.CreateFromMatrix(m_build.full, FRUSTUM_P_LRTB + FRUSTUM_P_FAR);
		Enable();
		Render(ViewBase);
	}
}

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

CHOM::CHOM()
{
	bEnabled = FALSE;
	m_pModel = 0;
	m_pTris = 0;
    MT_frame_rendered.store(0, std::memory_order_relaxed);
	m_build.frame = u32(-1);
	m_build.full.identity();
	m_build.view.identity();
	m_build.project.identity();
	m_build.pos.set(0, 0, 0);
	for (hom_view& V : m_views)
		V = m_build;
	m_raster_frame = u32(-1);
	m_arm_frame = u32(-1);
	m_arm_state = arm_no_raster;
	m_arm_scope = false;
	m_arm_view = m_build;
	m_arm_xform_01.identity();
	for (hom_view& V : m_arm_views)
		V = m_build;
	// m_arm_raster: level 0 is filled by retest_arm before any use
	retest_reset();
#ifdef DEBUG
	Device.seqRender.Add(this,REG_PRIORITY_LOW-1000);
#endif
}

CHOM::~CHOM()
{
#ifdef DEBUG
	Device.seqRender.Remove(this);
#endif
}

#pragma pack(push,4)
struct HOM_poly
{
	Fvector v1, v2, v3;
	u32 flags;
};
#pragma pack(pop)

IC float Area(Fvector& v0, Fvector& v1, Fvector& v2)
{
	float e1 = v0.distance_to(v1);
	float e2 = v0.distance_to(v2);
	float e3 = v1.distance_to(v2);

	float p = (e1 + e2 + e3) / 2.f;
	return _sqrt(p * (p - e1) * (p - e2) * (p - e3));
}

void CHOM::Load()
{
	// Find and open file
	string_path fName;
	FS.update_path(fName, "$level$", "level.hom");
	if (!FS.exist(fName))
	{
		Msg(" WARNING: Occlusion map '%s' not found.", fName);
		return;
	}
	Msg("* Loading HOM: %s", fName);

	IReader* fs = FS.r_open(fName);
	IReader* S = fs->open_chunk(1);

	// Load tris and merge them
	CDB::Collector CL;
	while (!S->eof())
	{
		HOM_poly P;
		S->r(&P, sizeof(P));
		CL.add_face_packed_D(P.v1, P.v2, P.v3, P.flags, 0.01f);
	}

	// Determine adjacency
	xr_vector<u32> adjacency;
	CL.calc_adjacency(adjacency);

	// Create RASTER-triangles
	m_pTris = xr_alloc<occTri>(u32(CL.getTS()));
	for (u32 it = 0; it < CL.getTS(); it++)
	{
		CDB::TRI& clT = CL.getT()[it];
		occTri& rT = m_pTris[it];

		Fvector& v0 = CL.getV()[clT.verts[0]];
		Fvector& v1 = CL.getV()[clT.verts[1]];
		Fvector& v2 = CL.getV()[clT.verts[2]];

		rT.adjacent[0] = (0xffffffff == adjacency[3 * it + 0]) ? ((occTri*)(-1)) : (m_pTris + adjacency[3 * it + 0]);
		rT.adjacent[1] = (0xffffffff == adjacency[3 * it + 1]) ? ((occTri*)(-1)) : (m_pTris + adjacency[3 * it + 1]);
		rT.adjacent[2] = (0xffffffff == adjacency[3 * it + 2]) ? ((occTri*)(-1)) : (m_pTris + adjacency[3 * it + 2]);
		rT.flags = clT.dummy;
		rT.area = Area(v0, v1, v2);

		if (rT.area < EPS_L)
		{
			Msg("! Invalid HOM triangle (%f,%f,%f)-(%f,%f,%f)-(%f,%f,%f)", VPUSH(v0), VPUSH(v1), VPUSH(v2));
		}

		rT.plane.build(v0, v1, v2);
		rT.skip = 0;
		rT.center.add(v0, v1).add(v2).div(3.f);
	}

	// Create AABB-tree
	m_pModel = xr_new<CDB::MODEL>();
	m_pModel->build(CL.getV(), int(CL.getVS()), CL.getT(), int(CL.getTS()));
	bEnabled = TRUE;
	S->close();
	FS.r_close(fs);

	if (ps_r2_ls_flags.test(R2FLAG_EXP_MT_CALC))
	{
		// MT-HOM (@front)
		Device.seqParallelRender.push_back(xr_make_delegate(this, &CHOM::MT_RENDER_FRAME_START));
	}
}

void CHOM::Unload()
{
	xr_delete(m_pModel);
	xr_free(m_pTris);
	bEnabled = FALSE;

	auto I = std::find(Device.seqParallelRender.begin(), Device.seqParallelRender.end(), xr_make_delegate(this, &CHOM::MT_RENDER_FRAME_START));
	if (I != Device.seqParallelRender.end())
		Device.seqParallelRender.erase(I);
}

class pred_fb
{
public:
	occTri* m_pTris;
	Fvector camera;
public:
	pred_fb(occTri* _t) : m_pTris(_t)
	{
	}

	pred_fb(occTri* _t, Fvector& _c) : m_pTris(_t), camera(_c)
	{
	}

	ICF bool operator()(const CDB::RESULT& _1, const CDB::RESULT& _2) const
	{
		occTri& t0 = m_pTris[_1.id];
		occTri& t1 = m_pTris[_2.id];
		return camera.distance_to_sqr(t0.center) < camera.distance_to_sqr(t1.center);
	}

	ICF bool operator()(const CDB::RESULT& _1) const
	{
		occTri& T = m_pTris[_1.id];
		return T.skip > Device.dwFrame;
	}
};

void CHOM::Render_DB(CFrustum& base)
{
	//Update projection matrices on every frame to ensure valid HOM culling
	float view_dim = occ_dim_0;
	Fmatrix m_viewport = {
		view_dim / 2.f, 0.0f, 0.0f, 0.0f,
		0.0f, -view_dim / 2.f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f, 0.0f,
		view_dim / 2.f + 0 + 0, view_dim / 2.f + 0 + 0, 0.0f, 1.0f
	};
	Fmatrix m_viewport_01 = {
		1.f / 2.f, 0.0f, 0.0f, 0.0f,
		0.0f, -1.f / 2.f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f, 0.0f,
		1.f / 2.f + 0 + 0, 1.f / 2.f + 0 + 0, 0.0f, 1.0f
	};
	// every view input comes from the snapshot Build took (it built the query frustum from it as well)
	m_xform.mul(m_viewport, m_build.full);
	m_xform_01.mul(m_viewport_01, m_build.full);
	m_views[m_build.frame & (hom_view_history - 1)] = m_build;

	// Query DB
	xrc.frustum_options(0);
	xrc.frustum_query(m_pModel, base);
	if (0 == xrc.r_count()) return;

	// Prepare
	CDB::RESULT* it = xrc.r_begin();
	CDB::RESULT* end = xrc.r_end();

	Fvector COP = m_build.pos;
	end = std::remove_if(it, end, pred_fb(m_pTris));
	std::sort(it, end, pred_fb(m_pTris, COP));

	// Build frustum with near plane only
	CFrustum clip;
	clip.CreateFromMatrix(m_build.full,FRUSTUM_P_NEAR);
	sPoly src, dst;
	u32 _frame = Device.dwFrame;
#ifdef DEBUG
	tris_in_frame				= xrc.r_count();
	tris_in_frame_visible		= 0;
#endif

	// Perfrom selection, sorting, culling
	for (; it != end; it++)
	{
		// Control skipping
		occTri& T = m_pTris[it->id];
		u32 next = _frame + ::Random.randI(3, 10);

		// Test for good occluder - should be improved :)
		if (!(T.flags || (T.plane.classify(COP) > 0)))
		{
			T.skip = next;
			continue;
		}

		// Access to triangle vertices
		CDB::TRI& t = m_pModel->get_tris()[it->id];
		Fvector* v = m_pModel->get_verts();
		src.clear();
		dst.clear();
		src.push_back(v[t.verts[0]]);
		src.push_back(v[t.verts[1]]);
		src.push_back(v[t.verts[2]]);
		sPoly* P = clip.ClipPoly(src, dst);
		if (0 == P)
		{
			T.skip = next;
			continue;
		}

		// XForm and Rasterize
#ifdef DEBUG
		tris_in_frame_visible	++;
#endif
		u32 pixels = 0;
		int limit = int(P->size()) - 1;
		for (int v = 1; v < limit; v++)
		{
			m_xform.transform(T.raster[0], (*P)[0]);
			m_xform.transform(T.raster[1], (*P)[v + 0]);
			m_xform.transform(T.raster[2], (*P)[v + 1]);
			pixels += Raster.rasterize(&T);
		}
		if (0 == pixels)
		{
			T.skip = next;
			continue;
		}
	}
}

void CHOM::Render(CFrustum& base)
{
	if (!bEnabled) return;
	PROF_EVENT("CHOM::Render", PROF_CAT(Visibility));

	Device.Statistic->RenderCALC_HOM.Begin();
	// runs under m_mt_render_guard (only Build calls Render)
	Raster.clear();
	Render_DB(base);
	Raster.propagade();
	m_raster_frame = m_build.frame;
	MT_frame_rendered.store(Device.dwFrame, std::memory_order_release);
	Device.Statistic->RenderCALC_HOM.End();
}

ICF BOOL xform_b0(Fvector2& min, Fvector2& max, float& minz, Fmatrix& X, float _x, float _y, float _z)
{
	float z = _x * X._13 + _y * X._23 + _z * X._33 + X._43;
	if (z < EPS) return TRUE;
	float iw = 1.f / (_x * X._14 + _y * X._24 + _z * X._34 + X._44);
	min.x = max.x = (_x * X._11 + _y * X._21 + _z * X._31 + X._41) * iw;
	min.y = max.y = (_x * X._12 + _y * X._22 + _z * X._32 + X._42) * iw;
	minz = 0.f + z * iw;
	return FALSE;
}

ICF BOOL xform_b1(Fvector2& min, Fvector2& max, float& minz, Fmatrix& X, float _x, float _y, float _z)
{
	float t;
	float z = _x * X._13 + _y * X._23 + _z * X._33 + X._43;
	if (z < EPS) return TRUE;
	float iw = 1.f / (_x * X._14 + _y * X._24 + _z * X._34 + X._44);
	t = (_x * X._11 + _y * X._21 + _z * X._31 + X._41) * iw;
	if (t < min.x) min.x = t;
	else if (t > max.x) max.x = t;
	t = (_x * X._12 + _y * X._22 + _z * X._32 + X._42) * iw;
	if (t < min.y) min.y = t;
	else if (t > max.y) max.y = t;
	t = 0.f + z * iw;
	if (t < minz) minz = t;
	return FALSE;
}

// R: the shared raster, or the copy r__hom_static_retest tests against (occRasterizer::test reads level 0 only)
IC BOOL _visible(Fbox& B, Fmatrix& m_xform_01, occRasterizer& R = Raster)
{
	// Find min/max points of xformed-box
	Fvector2 min, max;
	float z;
	if (xform_b0(min, max, z, m_xform_01, B.min.x, B.min.y, B.min.z)) return TRUE;
	if (xform_b1(min, max, z, m_xform_01, B.min.x, B.min.y, B.max.z)) return TRUE;
	if (xform_b1(min, max, z, m_xform_01, B.max.x, B.min.y, B.max.z)) return TRUE;
	if (xform_b1(min, max, z, m_xform_01, B.max.x, B.min.y, B.min.z)) return TRUE;
	if (xform_b1(min, max, z, m_xform_01, B.min.x, B.max.y, B.min.z)) return TRUE;
	if (xform_b1(min, max, z, m_xform_01, B.min.x, B.max.y, B.max.z)) return TRUE;
	if (xform_b1(min, max, z, m_xform_01, B.max.x, B.max.y, B.max.z)) return TRUE;
	if (xform_b1(min, max, z, m_xform_01, B.max.x, B.max.y, B.min.z)) return TRUE;
	return R.test(min.x, min.y, max.x, max.y, z);
}

BOOL CHOM::visible(Fbox3& B)
{
	if (!bEnabled) return TRUE;
	if (B.contains(Device.vCameraPosition)) return TRUE;
	return _visible(B, m_xform_01);
}

BOOL CHOM::visible(Fbox2& B, float depth)
{
	if (!bEnabled) return TRUE;
	return Raster.test(B.min.x, B.min.y, B.max.x, B.max.y, depth);
}

BOOL CHOM::visible(Fsphere& S)
{
	Fbox B;
	B.setb(S.P,Fvector().set(S.R, S.R, S.R));
	return visible(B);
}

BOOL CHOM::visible(vis_data& vis)
{
	if (Device.dwFrame < vis.hom_frame) return TRUE; // not at this time :)
	if (!bEnabled) return TRUE; // return - everything visible

	// Now, the test time comes
	// 0. The object was hidden, and we must prove that each frame	- test		| frame-old, tested-new, hom_res = false;
	// 1. The object was visible, but we must to re-check it		- test		| frame-new, tested-???, hom_res = true;
	// 2. New object slides into view								- delay test| frame-old, tested-old, hom_res = ???;
	u32 frame_current = Device.dwFrame;
	// u32	frame_prev		= frame_current-1;

#ifdef DEBUG
	Device.Statistic->RenderCALC_HOM.Begin	();
#endif
	BOOL result = _visible(vis.box, m_xform_01);
	u32 delay = 1;
	if (result)
	{
		// visible	- delay next test
		delay = ::Random.randI(5 * 2, 5 * 5);
	}
	else
	{
		// hidden	- shedule to next frame
	}
	vis.hom_frame = frame_current + delay;
	vis.hom_tested = frame_current;
#ifdef DEBUG
	Device.Statistic->RenderCALC_HOM.End	();
#endif

	return result;
}

extern int ps_r__hom_static_retest;

// Decides once per view, on the traversing render thread, whether this view may be retested, and copies what the
// retests read (level-0 depth, box transform, view history) under the guard, so the per-visual tests read only
// this thread's data and never a raster a build is writing. Valid only when the last completed build is for this
// frame number and its view snapshot is bit-identical to this thread's live view (view, projection, their product,
// eye). Otherwise, e.g. the true PiP scope pass reusing the raster built for the main view, a main menu frame
// marked rendered without a build, or a projection changed after the build (jitter), nothing is retested.
void CHOM::retest_arm(retest_counts& C)
{
	const u32 frame = Device.dwFrame;
	m_arm_frame = frame;
	m_arm_state = arm_no_raster;
	{
		xrCriticalSectionGuard guard(m_mt_render_guard);
		const hom_view& V = m_views[frame & (hom_view_history - 1)];
		if (bEnabled && m_raster_frame == frame && MT_frame_rendered.load(std::memory_order_relaxed) == frame &&
			V.frame == frame)
		{
			m_arm_state = arm_other_view;
			if (0 == memcmp(&V.full, &Device.mFullTransform, sizeof(Fmatrix)) &&
				0 == memcmp(&V.view, &Device.mView, sizeof(Fmatrix)) &&
				0 == memcmp(&V.project, &Device.mProject, sizeof(Fmatrix)) &&
				0 == memcmp(&V.pos, &Device.vCameraPosition, sizeof(Fvector)))
			{
				m_arm_state = arm_valid;
				m_arm_view = V;
				m_arm_xform_01 = m_xform_01;
				std::copy(std::begin(m_views), std::end(m_views), m_arm_views);
				CopyMemory(m_arm_raster.get_depth_level(0), Raster.get_depth_level(0),
					sizeof(occD) * occ_dim_0 * occ_dim_0);
			}
		}
	}
	++C.views[m_arm_state];
}

void CHOM::retest_reset()
{
	m_retest_start = u32(-1);
	m_arm_frame = u32(-1);
	ZeroMemory(m_retest, sizeof(m_retest));
}

// '[HOM] static retest' for every 600 elapsed engine frames (Core.dwFrame steps once per frame, while Device.dwFrame
// also steps between the true PiP scope pass and the main view), frames without candidates included; main and
// scope counts are reported apart. Checked before the current frame counts anything.
void CHOM::retest_window()
{
	const u32 now = Core.dwFrame;
	if (m_retest_start == u32(-1))
	{
		m_retest_start = now;
		return;
	}
	if (now - m_retest_start < 600)
		return;
	const retest_counts& M = m_retest[0];
	const retest_counts& S = m_retest[1];
	Msg("* [HOM] static retest: engine frames %u..%u | main: views valid %u, other view %u, no raster %u, "
		"deferred %u, skipped %u, retests %u, occluded %u | scope: views valid %u, other view %u, no raster %u, "
		"deferred %u, skipped %u, retests %u, occluded %u",
		m_retest_start, m_retest_start + 599, M.views[arm_valid], M.views[arm_other_view], M.views[arm_no_raster],
		M.deferred, M.skipped, M.tests, M.occluded, S.views[arm_valid], S.views[arm_other_view],
		S.views[arm_no_raster], S.deferred, S.skipped, S.tests, S.occluded);
	ZeroMemory(m_retest, sizeof(m_retest));
	m_retest_start += 600;
	if (now - m_retest_start >= 600) // a long stretch without static traversal (menu, loading): restart here
		m_retest_start = now;
}

BOOL CHOM::visible_static(vis_data& vis)
{
	if (!ps_r__hom_static_retest)
	{
		if (m_retest_start != u32(-1))
			retest_reset();
		return visible(vis);
	}
	retest_window();

	// Scheduled tests run exactly as before (same delays, same ::Random draws)
	if (Device.dwFrame >= vis.hom_frame || !bEnabled)
		return visible(vis);

	// Deferred "visible" result. The retest only reads: hom_frame/hom_tested stay as scheduled and a rejection
	// holds for this view alone, so the scope pass and the main view never feed each other's decisions.
	if (m_arm_frame != Device.dwFrame)
	{
		m_arm_scope = Device.m_SecondViewport.IsSVPFrame();
		retest_arm(m_retest[m_arm_scope ? 1 : 0]);
	}
	retest_counts& C = m_retest[m_arm_scope ? 1 : 0];
	++C.deferred;
	if (m_arm_state != arm_valid)
	{
		++C.skipped;
		return TRUE;
	}

	// Retest only when the camera moved, turned or zoomed since the raster that produced the deferred result. An
	// unknown one (no build on that frame) counts as changed: the test itself is the stock conservative one.
	const hom_view& now = m_arm_view;
	const hom_view& then = m_arm_views[vis.hom_tested & (hom_view_history - 1)];
	if (then.frame == vis.hom_tested)
	{
		constexpr float pos_eps_sqr = 0.1f * 0.1f; // metres
		constexpr float dir_cos = 0.99985f; // ~1 degree
		constexpr float proj_rel = 0.01f;
		const bool moved = now.pos.distance_to_sqr(then.pos) > pos_eps_sqr;
		// the view matrix's third column is the camera direction (Fmatrix::build_camera_dir)
		const float dir_dot = now.view._13 * then.view._13 + now.view._23 * then.view._23 + now.view._33 * then.view._33;
		const bool turned = dir_dot < dir_cos;
		const bool zoomed = _abs(now.project._11 - then.project._11) > proj_rel * _abs(then.project._11) ||
			_abs(now.project._22 - then.project._22) > proj_rel * _abs(then.project._22);
		if (!moved && !turned && !zoomed)
			return TRUE;
	}

	++C.tests;
	const BOOL result = _visible(vis.box, m_arm_xform_01, m_arm_raster);
	if (!result)
		++C.occluded;
	return result;
}

BOOL CHOM::visible(sPoly& P)
{
	if (!bEnabled) return TRUE;

	// Find min/max points of xformed-box
	Fvector2 min, max;
	float z;

	if (xform_b0(min, max, z, m_xform_01, P.front().x, P.front().y, P.front().z)) return TRUE;
	for (u32 it = 1; it < P.size(); it++)
		if (xform_b1(min, max, z, m_xform_01, P[it].x, P[it].y, P[it].z)) return TRUE;
	return Raster.test(min.x, min.y, max.x, max.y, z);
}

void CHOM::Disable()
{
	bEnabled = FALSE;
}

void CHOM::Enable()
{
	bEnabled = m_pModel ? TRUE : FALSE;
}

#ifdef DEBUG
void CHOM::OnRender	()
{
	Raster.on_dbg_render();

	if (psDeviceFlags.is(rsOcclusionDraw)){
		if (m_pModel){
			DEFINE_VECTOR		(FVF::L,LVec,LVecIt);
			static LVec	poly;	poly.resize(m_pModel->get_tris_count()*3);
			static LVec	line;	line.resize(m_pModel->get_tris_count()*6);
			for (int it=0; it<m_pModel->get_tris_count(); it++){
				CDB::TRI* T		= m_pModel->get_tris()+it;
				Fvector* verts	= m_pModel->get_verts();
				poly[it*3+0].set(*(verts+T->verts[0]),0x80FFFFFF);
				poly[it*3+1].set(*(verts+T->verts[1]),0x80FFFFFF);
				poly[it*3+2].set(*(verts+T->verts[2]),0x80FFFFFF);
				line[it*6+0].set(*(verts+T->verts[0]),0xFFFFFFFF);
				line[it*6+1].set(*(verts+T->verts[1]),0xFFFFFFFF);
				line[it*6+2].set(*(verts+T->verts[1]),0xFFFFFFFF);
				line[it*6+3].set(*(verts+T->verts[2]),0xFFFFFFFF);
				line[it*6+4].set(*(verts+T->verts[2]),0xFFFFFFFF);
				line[it*6+5].set(*(verts+T->verts[0]),0xFFFFFFFF);
			}
			RCache.set_xform_world(Fidentity);
			// draw solid
			Device.SetNearer(TRUE);
			RCache.set_Shader	(dxRenderDeviceRender::Instance().m_SelectionShader);
			RCache.dbg_Draw		(D3DPT_TRIANGLELIST,&*poly.begin(),poly.size()/3);
			Device.SetNearer(FALSE);
			// draw wire
			if (bDebug){
				RImplementation.rmNear();
			}else{
				Device.SetNearer(TRUE);
			}
			RCache.set_Shader	(dxRenderDeviceRender::Instance().m_SelectionShader);
			RCache.dbg_Draw		(D3DPT_LINELIST,&*line.begin(),line.size()/2);
			if (bDebug){
				RImplementation.rmNormal();
			}else{
				Device.SetNearer(FALSE);
			}
		}
	}
}
void CHOM::stats()
{
	if (m_pModel){
		CGameFont& F		= *Device.Statistic->Font();
		F.OutNext			(" **** HOM-occ ****");
		F.OutNext			("  visible:  %2d", tris_in_frame_visible);
		F.OutNext			("  frustum:  %2d", tris_in_frame);
		F.OutNext			("    total:  %2d", m_pModel->get_tris_count());
	}
}
#endif
