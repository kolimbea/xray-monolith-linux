// SkeletonX.cpp: implementation of the CSkeletonX class.
//
//////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#pragma hdrstop

#pragma warning(disable:4995)
#include <d3dx9.h>
#pragma warning(default:4995)

#ifndef _EDITOR
#include	"../../xrEngine/Render.h"
#else
	#include "../../Include/xrAPI/xrAPI.h"
#endif

#include "SkeletonX.h"
#include "SkeletonCustom.h"
#include "../../xrEngine/Fmesh.h"
#include "../../xrCPU_Pipe/xrCPU_Pipe.h"

shared_str s_bones_array_const;
shared_str s_bones_array_prev_const;

#ifdef USE_DX11
extern int ps_r__skin_mv_history_legacy; // xrRender_console.cpp
#endif

#if defined(USE_DX10) || defined(USE_DX11)
#if defined(USE_VK)
#include "../xrRenderVK/vkCore.h"
#include "ab_select.h"
#endif

// T-0092 XR_BONES_BULK=1 (with XR_VK_AB only in variant B windows): a hardware-skinned child sends its bone rows
// (and the motion-vector history rows) as one contiguous write per constant instead of three set_ca per bone, from
// rows packed once per skeleton and reused by its other children and later passes (see CKinematics::BonesRev).
// Render thread only (the single RCache), so the counters are plain integers.
namespace
{
u32 s_bb_draws = 0, s_bb_rows = 0, s_bb_packs = 0, s_bb_reused = 0;

bool bones_bulk_on()
{
	static u32 frame = u32(-1);
	static bool on = false;
	if (frame == Device.dwFrame)
		return on;
	frame = Device.dwFrame;
	static const bool env = [] {
		const char* v = getenv("XR_BONES_BULK");
		return v && *v && *v != '0';
	}();
	if (!env)
		return false;
	// `on` still holds the previous (completed) frame: count the frames that ran the bulk path
	static u32 frames = 0;
	if (on && ++frames >= 600)
	{
		const double n = frames;
		Msg("* bones bulk: draws %.0f/frame, rows %.0f/frame, packs %.0f/frame (reused %.1f%%)", s_bb_draws / n,
		    s_bb_rows / n, s_bb_packs / n, s_bb_draws ? 100.0 * s_bb_reused / s_bb_draws : 0.0);
		frames = 0;
		s_bb_draws = s_bb_rows = s_bb_packs = s_bb_reused = 0;
	}
	on = true;
#if defined(USE_VK)
	if (xrvk::ab_old_path("bones_bulk"))
		on = false;
#endif
	return on;
}

// float4 rows the array constant holds in every buffer it is bound to; 0 = not a float array of float4 (the caller
// keeps the per-bone path). Each constant table owns its R_constant objects and dsgraph draws are sorted by shader,
// so one remembered constant per role (0 current, 1 previous bones) validates once per run of a constant table.
u32 bones_const_rows(R_constant* C, u32 role)
{
	struct Slot
	{
		R_constant* c;
		u32 dest, index, size, rows;
	};
	static Slot slots[2] = {};
	Slot& s = slots[role];
	if (s.c == C && s.dest == u32(C->destination) && s.index == u32(C->vs.index) && s.size == u32(C->vs.size))
		return s.rows;

	u32 rows = RC_float == C->type ? u32(-1) : 0;
	auto check = [&](u32 bit, const R_constant_load& L) {
		if (C->destination & bit)
			rows = RC_1x4 == L.cls ? _min(rows, u32(L.size) / u32(sizeof(Fvector4))) : 0;
	};
	check(RC_dest_pixel, C->ps);
	check(RC_dest_vertex, C->vs);
	check(RC_dest_geometry, C->gs);
#ifdef USE_DX11
	check(RC_dest_hull, C->hs);
	check(RC_dest_domain, C->ds);
	check(RC_dest_compute, C->cs);
#endif
	if (rows == u32(-1))
		rows = 0;
	s = {C, u32(C->destination), u32(C->vs.index), u32(C->vs.size), rows};
	return rows;
}
} // namespace
#endif

//////////////////////////////////////////////////////////////////////
// Body Part
//////////////////////////////////////////////////////////////////////
void CSkeletonX::AfterLoad(CKinematics* parent, u16 child_idx)
{
	SetParent(parent);
	ChildIDX = child_idx;
}

void CSkeletonX::_Copy(CSkeletonX* B)
{
	Parent = NULL;
	ChildIDX = B->ChildIDX;
	Vertices1W = B->Vertices1W;
	Vertices2W = B->Vertices2W;
	Vertices3W = B->Vertices3W;
	Vertices4W = B->Vertices4W;
	BonesUsed = B->BonesUsed;

	// caution - overlapped (union)
	cache_DiscardID = B->cache_DiscardID;
	cache_vCount = B->cache_vCount;
	cache_vOffset = B->cache_vOffset;
	RenderMode = B->RenderMode;
	RMS_boneid = B->RMS_boneid;
	RMS_bonecount = B->RMS_bonecount;

#if defined(USE_DX10) || defined(USE_DX11)
	m_Indices = B->m_Indices;
#endif	//	USE_DX10
}

//////////////////////////////////////////////////////////////////////
void CSkeletonX::_Render(ref_geom& hGeom, u32 vCount, u32 iOffset, u32 pCount)
{
	xrCriticalSectionGuard guard(&Parent->UCalc_Mutex);
	Fmatrix p_WV, p_WVP;

#ifdef USE_DX11 //
	if (RImplementation.o.ssfx_motionvectors)
	{
		// The previous-frame transforms (Matrix_Prev, mRenderTransform_prev) advance once per game frame, keyed on
		// Core.dwFrame like the rigid dynamics (r__dsgraph_render.cpp set_dynamic_world_prev). r__true_pip renders
		// the scope pass at Device.dwFrame N and the main view at N+1 within one game frame, so with the render
		// counter a skeleton drawn in both (in view or in a shadow map) read the scope pass's transforms of the same
		// frame as "previous" in the main view: zero object motion and a temporal trail under DLSS/FSR/TAA.
		CKinematics& K = *Parent;
		const Fmatrix& world = RCache.xforms.m_w;
		const bool legacy = ps_r__skin_mv_history_legacy != 0;
		const u32 frame = legacy ? Device.dwFrame : Core.dwFrame;
		if (legacy ? frame > K.CurrentFrame : frame != K.CurrentFrame)
		{
			// The saved transforms are last frame's only if the skeleton was drawn on the previous game frame.
			// Otherwise (first draw, hidden for a while, switched from the legacy key whose counter runs ahead,
			// CurrentFrame never set by the constructor) there is no usable history: assume no object motion rather
			// than read stale or uninitialized matrices. The legacy key keeps whatever history there is.
			const bool continuous = legacy || K.CurrentFrame + 1 == frame;
			K.CurrentFrame = frame;
			K.Matrix_Prev.set(continuous ? K.Matrix_Temp : world);
			K.Matrix_Temp.set(world);
			for (u16 b = 0; b < K.LL_BoneCount(); b++)
			{
				CBoneInstance& Bone = K.LL_GetBoneInstance(b);
				Bone.mRenderTransform_prev.set(continuous ? Bone.mRenderTransform_temp : Bone.mRenderTransform);
				Bone.mRenderTransform_temp.set(Bone.mRenderTransform);
			}
			K.BonesPackPrevCount = 0; // T-0092: mRenderTransform_prev changed, repack the history rows
		}

		// Build previous WV & WVP
		if (RenderMode == 1)
		{
			// RM_SINGLE
			Fmatrix Bone_Prev;
			Bone_Prev.mul_43(Parent->Matrix_Prev, Parent->LL_GetBoneInstance(u16(RMS_boneid)).mRenderTransform_prev);
			p_WV.mul_43(RCache.xforms.m_v_prev, Bone_Prev);
			p_WVP.mul(RCache.xforms.m_p_prev, p_WV);
		}
		else
		{
			// RM_SKINNING_1B ~ RM_SKINNING_4B
			p_WV.mul_43(RCache.xforms.m_v_prev, Parent->Matrix_Prev);
			p_WVP.mul(RCache.xforms.m_p_prev, p_WV);
		}

		RCache.set_c("m_wvp_prev", p_WVP); // Apply prev matrix
	}
#endif

	RCache.stat.r.s_dynamic.add(vCount);
	switch (RenderMode)
	{
	case RM_SKINNING_SOFT:
		_Render_soft(hGeom, vCount, iOffset, pCount);
		RCache.stat.r.s_dynamic_sw.add(vCount);
		break;
	case RM_SINGLE:
		{
			Fmatrix W;
			W.mul_43(RCache.xforms.m_w, Parent->LL_GetTransform_R(u16(RMS_boneid)));
			RCache.set_xform_world(W);
			//
			RCache.set_Geometry(hGeom);
			RCache.Render(D3DPT_TRIANGLELIST, 0, 0, vCount, iOffset, pCount);
			RCache.stat.r.s_dynamic_inst.add(vCount);
		}
		break;
	case RM_SKINNING_1B:
	case RM_SKINNING_2B:
	case RM_SKINNING_3B:
	case RM_SKINNING_4B:
		{
			// Transfer matrices ( current and previous )
			R_constant* array = RCache.get_c(s_bones_array_const);
			R_constant* array_prev = RImplementation.phase == RImplementation.PHASE_NORMAL ? RCache.get_c(s_bones_array_prev_const) : array;

			bool sent = false;
#if defined(USE_DX10) || defined(USE_DX11)
			if (array && bones_bulk_on())
			{
				PROF_EVENT("SEND_MATRICES_BULK", PROF_CAT(Rendering));
				CKinematics& K = *Parent;
				const u32 count = RMS_bonecount;
				const u32 rows = count * 3;
#ifdef USE_DX11
				const bool want_prev = RImplementation.phase == RImplementation.PHASE_NORMAL &&
					RImplementation.o.ssfx_motionvectors && array_prev;
#else
				const bool want_prev = false;
#endif
				// a constant smaller than the rows (or not a float4 array) keeps the per-bone path and its behaviour
				if (rows <= bones_const_rows(array, 0) && (!want_prev || rows <= bones_const_rows(array_prev, 1)))
				{
					// the packed rows are this skeleton's for this pose revision and this frame only
					if (K.BonesPackRev != K.BonesRev || K.BonesPackFrame != Device.dwFrame)
					{
						K.BonesPackRev = K.BonesRev;
						K.BonesPackFrame = Device.dwFrame;
						K.BonesPackCount = 0;
						K.BonesPackPrevCount = 0;
					}
					// rows of bone b are 3b..3b+2, the same values set_ca(id + 0..2) writes below
					auto pack = [&K](xr_vector<Fvector4>& dst, u32& have, u32 need, bool prev) -> bool
					{
						if (need <= have)
							return false;
						if (dst.size() < need * 3)
							dst.resize(need * 3);
						for (u32 b = have; b < need; ++b)
						{
							const CBoneInstance& B = K.LL_GetBoneInstance(u16(b));
							const Fmatrix& M = prev ? B.mRenderTransform_prev : B.mRenderTransform;
							Fvector4* r = &dst[b * 3];
							r[0].set(M._11, M._21, M._31, M._41);
							r[1].set(M._12, M._22, M._32, M._42);
							r[2].set(M._13, M._23, M._33, M._43);
						}
						have = need;
						return true;
					};
					bool packed = pack(K.BonesPack, K.BonesPackCount, count, false);
					RCache.set_ca_rows(array, 0, K.BonesPack.data(), rows);
					u32 sent_rows = rows;
					if (want_prev)
					{
						packed |= pack(K.BonesPackPrev, K.BonesPackPrevCount, count, true);
						RCache.set_ca_rows(array_prev, 0, K.BonesPackPrev.data(), rows);
						sent_rows += rows;
					}
					++s_bb_draws;
					s_bb_rows += sent_rows;
					++(packed ? s_bb_packs : s_bb_reused);
					sent = true;
				}
			}
#endif

			if (!sent)
			{
				PROF_EVENT("SEND_MATRICES", PROF_CAT(Rendering));
				u32 count = RMS_bonecount;
				for (u32 mid = 0; mid < count; mid++)
				{
					Fmatrix& M = Parent->LL_GetTransform_R(u16(mid));
					u32 id = mid * 3;
					RCache.set_ca(&*array, id + 0, M._11, M._21, M._31, M._41);
					RCache.set_ca(&*array, id + 1, M._12, M._22, M._32, M._42);
					RCache.set_ca(&*array, id + 2, M._13, M._23, M._33, M._43);

#ifdef USE_DX11
					if (RImplementation.phase == RImplementation.PHASE_NORMAL)
					{
						if (RImplementation.o.ssfx_motionvectors)
						{
							// Save previous transform
							Fmatrix& Mprev = Parent->LL_GetBoneInstance(u16(mid)).mRenderTransform_prev;
							RCache.set_ca(&*array_prev, id + 0, Mprev._11, Mprev._21, Mprev._31, Mprev._41);
							RCache.set_ca(&*array_prev, id + 1, Mprev._12, Mprev._22, Mprev._32, Mprev._42);
							RCache.set_ca(&*array_prev, id + 2, Mprev._13, Mprev._23, Mprev._33, Mprev._43);
						}
					}
#endif
				}
			}

			// render
			RCache.set_Geometry(hGeom);
			RCache.Render(D3DPT_TRIANGLELIST, 0, 0, vCount, iOffset, pCount);
			if (RM_SKINNING_1B == RenderMode)
				RCache.stat.r.s_dynamic_1B.add(vCount);
			else if (RM_SKINNING_2B == RenderMode)
				RCache.stat.r.s_dynamic_2B.add(vCount);
			else if (RM_SKINNING_3B == RenderMode)
				RCache.stat.r.s_dynamic_3B.add(vCount);
			else if (RM_SKINNING_4B == RenderMode)
				RCache.stat.r.s_dynamic_4B.add(vCount);
		}
		break;
	}
}

void CSkeletonX::_Render_soft(ref_geom& hGeom, u32 vCount, u32 iOffset, u32 pCount)
{
	u32 vOffset = cache_vOffset;

	_VertexStream& _VS = RCache.Vertex;
	if (cache_DiscardID != _VS.DiscardID() || vCount != cache_vCount)
	{
		vertRender* Dest = (vertRender*)_VS.Lock(vCount, hGeom->vb_stride, vOffset);
		cache_DiscardID = _VS.DiscardID();
		cache_vCount = vCount;
		cache_vOffset = vOffset;

		RDEVICE.Statistic->RenderDUMP_SKIN.Begin();
		if (*Vertices1W)
		{
			PSGP.skin1W(
				Dest, // dest
				*Vertices1W, // source
				vCount, // count
				Parent->bone_instances // bones
			);
		}
		else if (*Vertices2W)
		{
			PSGP.skin2W(
				Dest, // dest
				*Vertices2W, // source
				vCount, // count
				Parent->bone_instances // bones
			);
		}
		else if (*Vertices3W)
		{
			PSGP.skin3W(
				Dest, // dest
				*Vertices3W, // source
				vCount, // count
				Parent->bone_instances // bones
			);
		}
		else if (*Vertices4W)
		{
			PSGP.skin4W(
				Dest, // dest
				*Vertices4W, // source
				vCount, // count
				Parent->bone_instances // bones
			);
		}
		else
			R_ASSERT2(0, "unsupported soft rendering");

		RDEVICE.Statistic->RenderDUMP_SKIN.End();
		_VS.Unlock(vCount, hGeom->vb_stride);
	}

	RCache.set_Geometry(hGeom);
	RCache.Render(D3DPT_TRIANGLELIST, vOffset, 0, vCount, iOffset, pCount);
}

void CSkeletonX::_Load(const char* N, IReader* data, u32& dwVertCount)
{
	s_bones_array_const = "sbones_array";
	s_bones_array_prev_const = "sbones_array_prev";
	xr_vector<u16> bids;

	// Load vertices
	R_ASSERT(data->find_chunk(OGF_VERTICES));

	//u16			hw_bones_cnt		= u16((HW.Caps.geometry.dwRegisters-22)/3);
	//	Igor: some shaders in r1 need more free constant registers
	u16 hw_bones_cnt = u16((HW.Caps.geometry.dwRegisters - 22 - 3) / 3);

#if RENDER == R_R1
	if (ps_r1_SoftwareSkinning == 1)
		hw_bones_cnt = 0;
#endif // RENDER == R_R1

	u16 sw_bones_cnt = 0;
#ifdef _EDITOR
	hw_bones_cnt					= 0;
#endif

	u32 dwVertType, size, it, crc;
	dwVertType = data->r_u32();
	dwVertCount = data->r_u32();

	RenderMode = RM_SKINNING_SOFT;
	Engine.External.SetSkinningMode();

	switch (dwVertType)
	{
	case OGF_VERTEXFORMAT_FVF_1L: // 1-Link
	case 1:
		{
			size = dwVertCount * sizeof(vertBoned1W);
			vertBoned1W* pVO = (vertBoned1W*)data->pointer();

			for (it = 0; it < dwVertCount; ++it)
			{
				const vertBoned1W& VB = pVO[it];
				u16 mid = (u16)VB.matrix;

				if (bids.end() == std::find(bids.begin(), bids.end(), mid))
					bids.push_back(mid);

				sw_bones_cnt = _max(sw_bones_cnt, mid);
			}
#ifdef _EDITOR
			// software
			crc						= crc32	(data->pointer(),size);
			Vertices1W.create		(crc,dwVertCount,(vertBoned1W*)data->pointer());
#else
			if (1 == bids.size())
			{
				// HW- single bone
				RenderMode = RM_SINGLE;
				RMS_boneid = *bids.begin();
				Engine.External.SetSkinningMode(0);
			}
			else if (sw_bones_cnt <= hw_bones_cnt)
			{
				// HW- one weight
				RenderMode = RM_SKINNING_1B;
				RMS_bonecount = sw_bones_cnt + 1;
				Engine.External.SetSkinningMode(1);
			}
			else
			{
				// software
				crc = crc32(data->pointer(), size);
				Vertices1W.create(crc, dwVertCount, (vertBoned1W*)data->pointer());
				Engine.External.SetSkinningMode();
			}
#endif
		}
		break;
	case OGF_VERTEXFORMAT_FVF_2L: // 2-Link
	case 2:
		{
			size = dwVertCount * sizeof(vertBoned2W);
			vertBoned2W* pVO = (vertBoned2W*)data->pointer();

			for (it = 0; it < dwVertCount; ++it)
			{
				const vertBoned2W& VB = pVO[it];
				sw_bones_cnt = _max(sw_bones_cnt, VB.matrix0);
				sw_bones_cnt = _max(sw_bones_cnt, VB.matrix1);

				if (bids.end() == std::find(bids.begin(), bids.end(), VB.matrix0))
					bids.push_back(VB.matrix0);

				if (bids.end() == std::find(bids.begin(), bids.end(), VB.matrix1))
					bids.push_back(VB.matrix1);
			}
			//.			R_ASSERT(sw_bones_cnt<=hw_bones_cnt);
			if (sw_bones_cnt <= hw_bones_cnt)
			{
				// HW- two weights
				RenderMode = RM_SKINNING_2B;
				RMS_bonecount = sw_bones_cnt + 1;
				Engine.External.SetSkinningMode(2);
			}
			else
			{
				// software
				crc = crc32(data->pointer(), size);
				Vertices2W.create(crc, dwVertCount, (vertBoned2W*)data->pointer());
				Engine.External.SetSkinningMode();
			}
		}
		break;
	case OGF_VERTEXFORMAT_FVF_3L: // 3-Link
	case 3:
		{
			size = dwVertCount * sizeof(vertBoned3W);
			vertBoned3W* pVO = (vertBoned3W*)data->pointer();

			for (it = 0; it < dwVertCount; ++it)
			{
				const vertBoned3W& VB = pVO[it];
				for (int i = 0; i < 3; ++i)
				{
					sw_bones_cnt = _max(sw_bones_cnt, VB.m[i]);

					if (bids.end() == std::find(bids.begin(), bids.end(), VB.m[i]))
						bids.push_back(VB.m[i]);
				}
			}
			//.			R_ASSERT(sw_bones_cnt<=hw_bones_cnt);
			if ((sw_bones_cnt <= hw_bones_cnt))
			{
				RenderMode = RM_SKINNING_3B;
				RMS_bonecount = sw_bones_cnt + 1;
				Engine.External.SetSkinningMode(3);
			}
			else
			{
				crc = crc32(data->pointer(), size);
				Vertices3W.create(crc, dwVertCount, (vertBoned3W*)data->pointer());
				Engine.External.SetSkinningMode();
			}
		}
		break;
	case OGF_VERTEXFORMAT_FVF_4L: // 4-Link
	case 4:
		{
			size = dwVertCount * sizeof(vertBoned4W);
			vertBoned4W* pVO = (vertBoned4W*)data->pointer();

			for (it = 0; it < dwVertCount; ++it)
			{
				const vertBoned4W& VB = pVO[it];

				for (int i = 0; i < 4; ++i)
				{
					sw_bones_cnt = _max(sw_bones_cnt, VB.m[i]);

					if (bids.end() == std::find(bids.begin(), bids.end(), VB.m[i]))
						bids.push_back(VB.m[i]);
				}
			}
			//.			R_ASSERT(sw_bones_cnt<=hw_bones_cnt);
			if (sw_bones_cnt <= hw_bones_cnt)
			{
				RenderMode = RM_SKINNING_4B;
				RMS_bonecount = sw_bones_cnt + 1;
				Engine.External.SetSkinningMode(4);
			}
			else
			{
				crc = crc32(data->pointer(), size);
				Vertices4W.create(crc, dwVertCount, (vertBoned4W*)data->pointer());
				Engine.External.SetSkinningMode();
			}
		}
		break;
	default:
		Debug.fatal(DEBUG_INFO, "Invalid vertex type in skinned model '%s'", N);
		break;
	}
#ifdef _EDITOR
	if (bids.size()>0)	
#else
	if (bids.size()>0)		//--DSR-- SilencerOverheat (1 -> 0). Why was 1 tho?
#endif
	{
		crc = crc32(&*bids.begin(), bids.size() * sizeof(u16));
		BonesUsed.create(crc, bids.size(), &*bids.begin());
	}
}

BOOL CSkeletonX::has_visible_bones()
{
	if (RM_SINGLE == RenderMode)
	{
		return Parent->LL_GetBoneVisible((u16)RMS_boneid);
	}

	for (u32 it = 0; it < BonesUsed.size(); it++)
		if (Parent->LL_GetBoneVisible(BonesUsed[it]))
		{
			return TRUE;
		}
	return FALSE;
}


void get_pos_bones(const vertBoned1W& v, Fvector& p, CKinematics* Parent)
{
	const Fmatrix& xform = Parent->LL_GetBoneInstance((u16)v.matrix).mRenderTransform;
	xform.transform_tiny(p, v.P);
}

void get_pos_bones(const vertBoned2W& vert, Fvector& p, CKinematics* Parent)
{
	Fvector P0, P1;

	Fmatrix& xform0 = Parent->LL_GetBoneInstance(vert.matrix0).mRenderTransform;
	Fmatrix& xform1 = Parent->LL_GetBoneInstance(vert.matrix1).mRenderTransform;
	xform0.transform_tiny(P0, vert.P);
	xform1.transform_tiny(P1, vert.P);
	p.lerp(P0, P1, vert.w);
}

void get_pos_bones(const vertBoned3W& vert, Fvector& p, CKinematics* Parent)
{
	Fmatrix& M0 = Parent->LL_GetBoneInstance(vert.m[0]).mRenderTransform;
	Fmatrix& M1 = Parent->LL_GetBoneInstance(vert.m[1]).mRenderTransform;
	Fmatrix& M2 = Parent->LL_GetBoneInstance(vert.m[2]).mRenderTransform;

	Fvector P0, P1, P2;
	M0.transform_tiny(P0, vert.P);
	P0.mul(vert.w[0]);
	M1.transform_tiny(P1, vert.P);
	P1.mul(vert.w[1]);
	M2.transform_tiny(P2, vert.P);
	P2.mul(1.0f - vert.w[0] - vert.w[1]);

	p = P0;
	p.add(P1);
	p.add(P2);
}

void get_pos_bones(const vertBoned4W& vert, Fvector& p, CKinematics* Parent)
{
	Fmatrix& M0 = Parent->LL_GetBoneInstance(vert.m[0]).mRenderTransform;
	Fmatrix& M1 = Parent->LL_GetBoneInstance(vert.m[1]).mRenderTransform;
	Fmatrix& M2 = Parent->LL_GetBoneInstance(vert.m[2]).mRenderTransform;
	Fmatrix& M3 = Parent->LL_GetBoneInstance(vert.m[3]).mRenderTransform;

	Fvector P0, P1, P2, P3;
	M0.transform_tiny(P0, vert.P);
	P0.mul(vert.w[0]);
	M1.transform_tiny(P1, vert.P);
	P1.mul(vert.w[1]);
	M2.transform_tiny(P2, vert.P);
	P2.mul(vert.w[2]);
	M3.transform_tiny(P3, vert.P);
	P3.mul(1.0f - vert.w[0] - vert.w[1] - vert.w[2]);

	p = P0;
	p.add(P1);
	p.add(P2);
	p.add(P3);
}

//-----------------------------------------------------------------------------------------------------
// Wallmarks
//-----------------------------------------------------------------------------------------------------
#include "cl_intersect.h"

BOOL CSkeletonX::_PickBoneSoft1W(IKinematics::pick_result& r, float dist, const Fvector& S, const Fvector& D,
                                 u16* indices, CBoneData::FacesVec& faces)
{
	return pick_bone<vertBoned1W>(Vertices1W, Parent, r, dist, S, D, indices, faces);
}

BOOL CSkeletonX::_PickBoneSoft2W(IKinematics::pick_result& r, float dist, const Fvector& S, const Fvector& D,
                                 u16* indices, CBoneData::FacesVec& faces)
{
	return pick_bone<vertBoned2W>(Vertices2W, Parent, r, dist, S, D, indices, faces);
}

BOOL CSkeletonX::_PickBoneSoft3W(IKinematics::pick_result& r, float dist, const Fvector& S, const Fvector& D,
                                 u16* indices, CBoneData::FacesVec& faces)
{
	return pick_bone<vertBoned3W>(Vertices3W, Parent, r, dist, S, D, indices, faces);
}

BOOL CSkeletonX::_PickBoneSoft4W(IKinematics::pick_result& r, float dist, const Fvector& S, const Fvector& D,
                                 u16* indices, CBoneData::FacesVec& faces)
{
	return pick_bone<vertBoned4W>(Vertices4W, Parent, r, dist, S, D, indices, faces);
}

/*
BOOL	CSkeletonX::_PickBoneSoft1W	(Fvector& normal, float& dist, const Fvector& S, const Fvector& D, u16* indices, CBoneData::FacesVec& faces)
{
	VERIFY				(*Vertices1W);
	bool intersect		= FALSE;
	for (CBoneData::FacesVecIt it=faces.begin(); it!=faces.end(); it++){
		Fvector			p[3];
		u32 idx			= (*it)*3;
		for (u32 k=0; k<3; k++){
			vertBoned1W& vert		= Vertices1W[indices[idx+k]];
			get_pos_bones(vert, p[k], Parent);
		}
		float u,v,range	= flt_max;
		if (CDB::TestRayTri(S,D,p,u,v,range,true)&&(range<dist)){
			normal.mknormal(p[0],p[1],p[2]);
			dist		= range;
			intersect	= TRUE;
		}
	}
	return intersect;
}

BOOL CSkeletonX::_PickBoneSoft2W	(Fvector& normal, float& dist, const Fvector& S, const Fvector& D, u16* indices, CBoneData::FacesVec& faces)
{
	VERIFY				(*Vertices2W);
	bool intersect		= FALSE;
	for (CBoneData::FacesVecIt it=faces.begin(); it!=faces.end(); it++){
		Fvector			p[3];
		u32 idx			= (*it)*3;
		for (u32 k=0; k<3; k++){
			vertBoned2W& vert		= Vertices2W[indices[idx+k]];
			get_pos_bones(vert, p[k], Parent);
		}
		float u,v,range	= flt_max;
		if (CDB::TestRayTri(S,D,p,u,v,range,true)&&(range<dist)){
			normal.mknormal(p[0],p[1],p[2]);
			dist		= range;
			intersect	= TRUE;
		}
	}
	return intersect;
}
*/
// Fill Vertices
void CSkeletonX::_FillVerticesSoft1W(const Fmatrix& view, CSkeletonWallmark& wm, const Fvector& normal, float size,
                                     u16* indices, CBoneData::FacesVec& faces)
{
	VERIFY(*Vertices1W);
	for (CBoneData::FacesVecIt it = faces.begin(); it != faces.end(); it++)
	{
		Fvector p[3];
		u32 idx = (*it) * 3;
		CSkeletonWallmark::WMFace F;
		for (u32 k = 0; k < 3; k++)
		{
			vertBoned1W& vert = Vertices1W[indices[idx + k]];
			F.bone_id[k][0] = (u16)vert.matrix;
			F.bone_id[k][1] = F.bone_id[k][0];
			F.bone_id[k][2] = F.bone_id[k][0];
			F.bone_id[k][3] = F.bone_id[k][0];
			F.weight[k][0] = 0.f;
			F.weight[k][1] = 0.f;
			F.weight[k][2] = 0.f;

			const Fmatrix& xform = Parent->LL_GetBoneInstance(F.bone_id[k][0]).mRenderTransform;
			F.vert[k].set(vert.P);
			xform.transform_tiny(p[k], F.vert[k]);
		}
		Fvector test_normal;
		test_normal.mknormal(p[0], p[1], p[2]);
		float cosa = test_normal.dotproduct(normal);
		if (cosa < EPS) continue;
		if (CDB::TestSphereTri(wm.ContactPoint(), size, p))
		{
			Fvector UV;
			for (u32 k = 0; k < 3; k++)
			{
				Fvector2& uv = F.uv[k];
				view.transform_tiny(UV, p[k]);
				uv.x = (1 + UV.x) * .5f;
				uv.y = (1 - UV.y) * .5f;
			}
			wm.m_Faces.push_back(F);
		}
	}
}

void CSkeletonX::_FillVerticesSoft2W(const Fmatrix& view, CSkeletonWallmark& wm, const Fvector& normal, float size,
                                     u16* indices, CBoneData::FacesVec& faces)
{
	VERIFY(*Vertices2W);
	for (CBoneData::FacesVecIt it = faces.begin(); it != faces.end(); it++)
	{
		Fvector p[3];
		u32 idx = (*it) * 3;
		CSkeletonWallmark::WMFace F;
		for (u32 k = 0; k < 3; k++)
		{
			Fvector P0, P1;

			vertBoned2W& vert = Vertices2W[indices[idx + k]];
			F.bone_id[k][0] = vert.matrix0;
			F.bone_id[k][1] = vert.matrix1;
			F.bone_id[k][2] = F.bone_id[k][1];
			F.bone_id[k][3] = F.bone_id[k][1];
			F.weight[k][0] = vert.w;
			F.weight[k][1] = 0.f;
			F.weight[k][2] = 0.f;

			Fmatrix& xform0 = Parent->LL_GetBoneInstance(F.bone_id[k][0]).mRenderTransform;
			Fmatrix& xform1 = Parent->LL_GetBoneInstance(F.bone_id[k][1]).mRenderTransform;
			F.vert[k].set(vert.P);
			xform0.transform_tiny(P0, F.vert[k]);
			xform1.transform_tiny(P1, F.vert[k]);
			p[k].lerp(P0, P1, F.weight[k][0]);
		}
		Fvector test_normal;
		test_normal.mknormal(p[0], p[1], p[2]);
		float cosa = test_normal.dotproduct(normal);
		if (cosa < EPS) continue;
		if (CDB::TestSphereTri(wm.ContactPoint(), size, p))
		{
			Fvector UV;
			for (u32 k = 0; k < 3; k++)
			{
				Fvector2& uv = F.uv[k];
				view.transform_tiny(UV, p[k]);
				uv.x = (1 + UV.x) * .5f;
				uv.y = (1 - UV.y) * .5f;
			}
			wm.m_Faces.push_back(F);
		}
	}
}

void CSkeletonX::_FillVerticesSoft3W(const Fmatrix& view, CSkeletonWallmark& wm, const Fvector& normal, float size,
                                     u16* indices, CBoneData::FacesVec& faces)
{
	VERIFY(*Vertices3W);
	for (CBoneData::FacesVecIt it = faces.begin(); it != faces.end(); ++it)
	{
		Fvector p[3];
		u32 idx = (*it) * 3;
		CSkeletonWallmark::WMFace F;

		for (u32 k = 0; k < 3; k++)
		{
			const vertBoned3W& vert = Vertices3W[indices[idx + k]];
			F.bone_id[k][0] = vert.m[0];
			F.bone_id[k][1] = vert.m[1];
			F.bone_id[k][2] = vert.m[2];
			F.bone_id[k][3] = F.bone_id[k][2];
			F.weight[k][0] = vert.w[0];
			F.weight[k][1] = vert.w[1];
			F.weight[k][2] = 0.f;
			vert.get_pos(F.vert[k]);
			get_pos_bones(vert, p[k], Parent);
		}
		Fvector test_normal;
		test_normal.mknormal(p[0], p[1], p[2]);
		float cosa = test_normal.dotproduct(normal);
		if (cosa < EPS) continue;

		if (CDB::TestSphereTri(wm.ContactPoint(), size, p))
		{
			Fvector UV;
			for (u32 k = 0; k < 3; k++)
			{
				Fvector2& uv = F.uv[k];
				view.transform_tiny(UV, p[k]);
				uv.x = (1 + UV.x) * .5f;
				uv.y = (1 - UV.y) * .5f;
			}
			wm.m_Faces.push_back(F);
		}
	}
}

void CSkeletonX::_FillVerticesSoft4W(const Fmatrix& view, CSkeletonWallmark& wm, const Fvector& normal, float size,
                                     u16* indices, CBoneData::FacesVec& faces)
{
	VERIFY(*Vertices4W);
	for (CBoneData::FacesVecIt it = faces.begin(); it != faces.end(); ++it)
	{
		Fvector p[3];
		u32 idx = (*it) * 3;
		CSkeletonWallmark::WMFace F;

		for (u32 k = 0; k < 3; k++)
		{
			const vertBoned4W& vert = Vertices4W[indices[idx + k]];
			F.bone_id[k][0] = vert.m[0];
			F.bone_id[k][1] = vert.m[1];
			F.bone_id[k][2] = vert.m[2];
			F.bone_id[k][3] = vert.m[3];
			F.weight[k][0] = vert.w[0];
			F.weight[k][1] = vert.w[1];
			F.weight[k][2] = vert.w[2];
			vert.get_pos(F.vert[k]);
			get_pos_bones(vert, p[k], Parent);
		}
		Fvector test_normal;
		test_normal.mknormal(p[0], p[1], p[2]);
		float cosa = test_normal.dotproduct(normal);
		if (cosa < EPS) continue;

		if (CDB::TestSphereTri(wm.ContactPoint(), size, p))
		{
			Fvector UV;
			for (u32 k = 0; k < 3; k++)
			{
				Fvector2& uv = F.uv[k];
				view.transform_tiny(UV, p[k]);
				uv.x = (1 + UV.x) * .5f;
				uv.y = (1 - UV.y) * .5f;
			}
			wm.m_Faces.push_back(F);
		}
	}
}

#if defined(USE_DX10) || defined(USE_DX11)
void CSkeletonX::_DuplicateIndices(const char* N, IReader* data)
{
	//	We will have trouble with container since don't know were to take readable indices
	VERIFY(!data->find_chunk(OGF_ICONTAINER));
	//	Index buffer replica since we can't read from index buffer in DX10
	//ref_smem<u16>			Indices;
	R_ASSERT(data->find_chunk(OGF_INDICES));
	u32 iCount = data->r_u32();

	u32 size = iCount * 2;
	u32 crc = crc32(data->pointer(), size);
	m_Indices.create(crc, iCount, (u16*)data->pointer());
}
#endif	//	USE_DX10

template <class V>
static void add_uv_bounds(ref_smem<V>& verts, Fbox2& out)
{
	const V* v = *verts;
	for (u32 i = 0, n = verts.size(); i < n; ++i)
		out.modify(Fvector2().set(v[i].u, v[i].v));
}

bool CSkeletonX::GetUVBounds(Fbox2& out)
{
	out.invalidate();
	add_uv_bounds(Vertices1W, out);
	add_uv_bounds(Vertices2W, out);
	add_uv_bounds(Vertices3W, out);
	add_uv_bounds(Vertices4W, out);
	return out.min.x <= out.max.x && out.min.y <= out.max.y;
}
