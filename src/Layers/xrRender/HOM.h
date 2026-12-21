// HOM.h: interface for the CHOM class.
//
//////////////////////////////////////////////////////////////////////
#pragma once

#include "../../xrEngine/IGame_Persistent.h"
#include "occRasterizer.h"

class CHOM
#ifdef DEBUG
	: public pureRender
#endif
{
private:
	xrXRC xrc;
	CDB::MODEL* m_pModel;
	occTri* m_pTris;
	BOOL bEnabled;
	Fmatrix m_xform;
	Fmatrix m_xform_01;
#ifdef DEBUG
	u32						tris_in_frame_visible	;
	u32						tris_in_frame			;
#endif

	xr_atomic_u32 MT_frame_rendered;
	xrCriticalSection m_mt_render_guard;

	void Render_DB(CFrustum& base);

	// One snapshot of the view per raster build: every build input (query frustum, near clip, sort origin, raster
	// transforms) comes from it. The parallel task takes it from the device's frame-start copies (*_saved, written
	// before the task starts and not during the frame), the render thread from the live camera it owns, so neither
	// reads a camera another thread is writing. Written and read under m_mt_render_guard only.
	struct hom_view
	{
		u32 frame;
		Fmatrix full;
		Fmatrix view;
		Fmatrix project;
		Fvector pos;
	};
	hom_view m_build;
	// r__hom_static_retest: views of the last raster builds, so a deferred "visible" result can be retested once
	// the camera has moved away from the one that produced it
	static constexpr u32 hom_view_history = 32; // power of two, longer than the longest deferral (25 frames)
	hom_view m_views[hom_view_history];
	u32 m_raster_frame; // m_build.frame of the last completed build

	void Build(bool frame_start_view);

	// Retest state of the view being traversed, decided once per view under the guard (retest_arm)
	enum retest_arm_state : u8
	{
		arm_valid, // the raster was built for this frame number from exactly this view: retests allowed
		arm_other_view, // a raster of this frame number but another view (e.g. the true PiP scope pass reusing the
						// main view's raster)
		arm_no_raster, // no raster built for this frame number (main menu, HOM disabled)
	};
	u32 m_arm_frame; // Device.dwFrame the arm decision belongs to
	retest_arm_state m_arm_state;
	bool m_arm_scope; // the view is a scope view (IsSVPFrame)
	// copies taken under the guard, read only by the traversing thread
	hom_view m_arm_view; // the current view's record
	hom_view m_arm_views[hom_view_history];
	Fmatrix m_arm_xform_01;
	// level-0 depth of the current view's raster (static storage like Raster: CHOM lives in the global CRender,
	// constructed before the memory manager)
	occRasterizer m_arm_raster;

	struct retest_counts
	{
		u32 views[3]; // view traversals by retest_arm_state
		u32 deferred; // deferred "visible" candidates seen (terminal static visuals only)
		u32 skipped; // deferred candidates in views without a valid raster
		u32 tests; // extra box tests run
		u32 occluded; // extra rejections
	};
	retest_counts m_retest[2]; // [0] main view, [1] scope view
	u32 m_retest_start; // Core.dwFrame that starts the current 600-frame window (u32(-1): no window)

	void retest_arm(retest_counts& C);
	void retest_window();
	void retest_reset();
public:
	void Load();
	void Unload();
	void Render(CFrustum& base);
	void Render_ZB();
	//	void					Debug		();

	void occlude(Fbox2& space)
	{
	}

	void Disable();
	void Enable();

	// the render thread's call (RenderScene): builds from the live camera
	void __stdcall MT_RENDER();
	// the parallel task (seqParallelRender): builds from the device's frame-start camera copies
	void __stdcall MT_RENDER_FRAME_START();

	BOOL visible(vis_data& vis);
	// visible(vis_data&) for normal-phase static geometry; with r__hom_static_retest it also rechecks deferred results
	BOOL visible_static(vis_data& vis);
	BOOL visible(Fbox3& B);
	BOOL visible(Fsphere& S);
	BOOL visible(sPoly& P);
	BOOL visible(Fbox2& B, float depth); // viewport-space (0..1)

	CHOM();
	~CHOM();

#ifdef DEBUG
	virtual void			OnRender	();
			void			stats		();
#endif
};
