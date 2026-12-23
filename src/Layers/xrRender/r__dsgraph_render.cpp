#include "stdafx.h"
#include "r__dsgraph_bus_mask.h"

#include "../../xrEngine/Render.h"
#include "../../xrEngine/IRenderable.h"
#include "../../xrEngine/IGame_Persistent.h"
#include "../../xrEngine/Environment.h"
#include "../../xrEngine/CustomHUD.h"

#include "FBasicVisual.h"
#include "CHudInitializer.h"

#include "FHierrarhyVisual.h"
#include "SkeletonCustom.h"
#include "../../xrEngine/Fmesh.h"
#include "FLOD.h"
#include "ParticleGroup.h"

#include "../../xrEngine/xr_object.h"
#if RENDER == R_R4
#include "../xrRenderPC_R4/Dlss/DlssNativeUi.h"

#ifdef USE_DX11
// xrRenderPC_R4/r4_rendertarget_xrn_passes.cpp
bool xrn_msaa_on();
ID3DRenderTargetView* xrn_scene_velocity(CRenderTarget& T);
#endif
#endif

using namespace R_dsgraph;

extern float r_ssaDISCARD;
extern float r_ssaDONTSORT;
extern float r_ssaHZBvsTEX;
extern float r_ssaGLOD_start, r_ssaGLOD_end;

ICF bool R4FullDetailRejectSpatial(ISpatial* spatial, bool normalPhase)
{
#if RENDER == R_R4
	if (ps_r4_full_detail_distance_scale >= 1.f || !normalPhase || !spatial || !g_pGamePersistent ||
		!g_pGamePersistent->Environment().CurrentEnv)
		return false;

	const float farPlane = g_pGamePersistent->Environment().CurrentEnv->far_plane;
	const float fullDetailDistance = std::max(100.f, farPlane * ps_r4_full_detail_distance_scale);
	if (Device.vCameraPosition.distance_to_sqr(spatial->spatial.sphere.P) <=
		_sqr(fullDetailDistance + spatial->spatial.sphere.R))
		return false;

	if (spatial->spatial.type & STYPE_LIGHTSOURCE)
	{
		light* L = (light*)spatial->dcast_Light();
		if (L && L->flags.bHudMode)
			return false;
	}

	return true;
#else
	return false;
#endif
}

ICF float calcLOD(float ssa/*fDistSq*/, float R)
{
	return _sqrt(clampr((ssa - r_ssaGLOD_end) / (r_ssaGLOD_start - r_ssaGLOD_end), 0.f, 1.f));
}

#ifdef USE_DX11
// Previous-frame world matrix for dynamic visuals, keyed by the object's xform pointer.
// Only the sky set m_w_prev before, so rigid dynamic meshes (props, items, doors)
// built m_wvp_prev with an identity world and wrote garbage motion vectors.
// Skinned meshes still override m_wvp_prev themselves in CSkeletonX::_Render.
struct PrevWorldXform
{
	Fmatrix prev;
	Fmatrix last;
	u32 frame;
};
static xr_unordered_map<const Fmatrix*, PrevWorldXform> g_prev_world_xforms;

static void set_dynamic_world_prev(const Fmatrix* M)
{
	if (!RImplementation.o.ssfx_motionvectors)
		return;

	// Keyed on the game frame, not dwFrame: with r__true_pip the scope view takes its own dwFrame inside the
	// frame, and the main view would then read the scope pass's transform of the same frame as "previous"
	// (zero motion vectors). Both views of one frame share the previous frame's transform this way.
	const size_t count = g_prev_world_xforms.size();
	PrevWorldXform& X = g_prev_world_xforms[M];
	if (g_prev_world_xforms.size() != count)
	{
		X.prev = *M;
		X.frame = Core.dwFrame;
	}
	else if (X.frame != Core.dwFrame)
	{
		// Not drawn last frame: no usable history, so assume no object motion
		X.prev = (X.frame + 1 == Core.dwFrame) ? X.last : *M;
		X.frame = Core.dwFrame;
	}
	X.last = *M;

	RCache.set_xform_world_prev(X.prev);
}

static void prune_dynamic_world_prev()
{
	static u32 last_prune = 0;
	if (Core.dwFrame - last_prune < 600)
		return;
	last_prune = Core.dwFrame;

	for (auto it = g_prev_world_xforms.begin(); it != g_prev_world_xforms.end();)
	{
		if (Core.dwFrame - it->second.frame > 2)
			it = g_prev_world_xforms.erase(it);
		else
			++it;
	}
}
#endif

namespace
{
class CCustomFOVInitializer
{
	bool enabled;
	bool near_depth;
	Fmatrix saved_project;
	Fmatrix saved_project_prev;
	Fmatrix saved_full;

public:
	explicit CCustomFOVInitializer(float fov, bool adjust_depth = false)
		: enabled(fov != 0.f), near_depth(adjust_depth)
	{
		if (!enabled) return;
		saved_project = RCache.get_xform_project();
		saved_full = Device.mFullTransform;
		Fmatrix project;
		project.build_projection(deg2rad(fov), Device.fASPECT, R_VIEWPORT_NEAR,
			g_pGamePersistent->Environment().CurrentEnv->far_plane);
		if (near_depth) RImplementation.rmNear();
		Device.mFullTransform.mul(project, Device.mView);
		RCache.set_xform_project(project);
#ifdef USE_DX11
		// With only the current projection swapped, a still object reports the
		// difference between the two FOVs as motion.
		saved_project_prev = RCache.xforms.m_p_prev;
		RCache.set_xform_project_prev(project);
#endif
	}

	~CCustomFOVInitializer()
	{
		if (!enabled) return;
		if (near_depth) RImplementation.rmNormal();
		Device.mFullTransform = saved_full;
		RCache.set_xform_project(saved_project);
#ifdef USE_DX11
		RCache.set_xform_project_prev(saved_project_prev);
#endif
	}
};
}

#ifdef USE_DX11
// r__pip_static_clip (diagnostic only): while r__scope_scissor scissors the scope pass, counts the static opaque
// G-buffer draws whose bounds project wholly outside that scissor, i.e. the draws a CPU-side rejection could save.
// It never skips one: a draw's box bounds what it rasterizes only if its vertex shader places vertices at
// m_WVP * position, and a shader name proves nothing about that (mods replace deffer_base_*.vs under the stock
// names). Skipping needs a verified implementation (e.g. a digest of the loaded vertex shader recorded where it is
// created) that this layer does not have. r4_R_render.cpp arms the count around the scope pass's priority-0 static
// submission only, after it has checked that the scissor is active and every bound target is the scissored size.
namespace
{
struct pip_static_clip_state
{
	const CDSGraphManager* graph = nullptr; // armed for this graph's priority-0 static queue only
	Fmatrix xform; // the view-projection the static draws use (their world transform is identity)
	float x0 = 0.f, x1 = 0.f, y0 = 0.f, y1 = 0.f; // clip-space x/y box holding every pixel centre of the scissor
	u32 draws = 0, eligible = 0, outside = 0;
} s_pip_static_clip;

// The vertex shaders uber_deffer names for level geometry (deffer_base[_lmh]_{flat,bump}[_d]); stock, they place a
// vertex at m_WVP * position. Only a name: the loaded implementation is not verified (see above).
bool pip_static_clip_vs_stock_name(const SVS* vs)
{
	if (!vs || !vs->cName.c_str())
		return false;
	static const char* const names[] = {"deffer_base_flat", "deffer_base_flat_d", "deffer_base_bump", "deffer_base_bump_d",
		"deffer_base_lmh_flat", "deffer_base_lmh_flat_d", "deffer_base_lmh_bump", "deffer_base_lmh_bump_d"};
	for (const char* name : names)
		if (!xr_strcmp(vs->cName.c_str(), name))
			return true;
	return false;
}

// Counts a static draw. Eligible: plain static mesh, stock-named vertex shader, no geometry or tessellation stage,
// the scope projection, a valid box. Outside: also all eight box corners past the near plane (the convex box then
// projects inside the hull of its projected corners) with that hull's bounds clear of the widened scissor box.
void pip_static_clip_count(const RenderPacket& packet, bool vs_stock_name)
{
	pip_static_clip_state& s = s_pip_static_clip;
	++s.draws;
	const dxRender_Visual* V = packet.item.pVisual;
	if (!vs_stock_name || packet.item.fov != 0.f || packet.pGS || packet.pHS || packet.pDS ||
		(V->Type != MT_NORMAL && V->Type != MT_PROGRESSIVE))
		return;
	const Fbox& box = V->vis.box;
	if (!(box.min.x <= box.max.x && box.min.y <= box.max.y && box.min.z <= box.max.z))
		return;
	++s.eligible;
	const Fmatrix& M = s.xform;
	float x0 = flt_max, x1 = -flt_max, y0 = flt_max, y1 = -flt_max;
	for (int i = 0; i < 8; ++i)
	{
		Fvector c;
		box.getpoint(i, c);
		const float w = c.x * M._14 + c.y * M._24 + c.z * M._34 + M._44;
		const float z = c.x * M._13 + c.y * M._23 + c.z * M._33 + M._43;
		if (!(w > 1e-4f) || !(z >= 0.f)) // behind the eye or through the near plane (NaN fails here too)
			return;
		const float x = (c.x * M._11 + c.y * M._21 + c.z * M._31 + M._41) / w;
		const float y = (c.x * M._12 + c.y * M._22 + c.z * M._32 + M._42) / w;
		x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
	}
	if (x1 < s.x0 || x0 > s.x1 || y1 < s.y0 || y0 > s.y1)
		++s.outside;
}
} // namespace

// r4_R_render.cpp: ndc = (x0, x1, y0, y1), the scissor in clip-space x/y already widened by its margin
void pip_static_clip_arm(const CDSGraphManager* graph, const Fmatrix& xform, const Fvector4& ndc)
{
	pip_static_clip_state& s = s_pip_static_clip;
	s.graph = graph;
	s.xform = xform;
	s.x0 = ndc.x, s.x1 = ndc.y, s.y0 = ndc.z, s.y1 = ndc.w;
	s.draws = s.eligible = s.outside = 0;
}

void pip_static_clip_disarm(u32& draws, u32& eligible, u32& outside)
{
	pip_static_clip_state& s = s_pip_static_clip;
	s.graph = nullptr;
	draws = s.draws, eligible = s.eligible, outside = s.outside;
}
#endif

template<typename T, bool Reverse, bool BusMask>
void CDSGraphManager::r_dsgraph_render_graph_sorted(R_dsgraph::mapDSGraphItems<T, Reverse>& graph, bool _clear)
{
    if (graph.empty())
        return;

    if constexpr (!BusMask)
        std::sort(graph.begin(), graph.end());

	for (auto& item : graph)
	{
		dxRender_Visual* V = item.pVisual;
		VERIFY(V && V->shader._get());
		RCache.set_Element(item.pSE);
#if defined(USE_DX10) || defined(USE_DX11)
		if constexpr (BusMask)
			bus_mask_apply(item.bus_tag);
#endif
		CCustomFOVInitializer projection(item.fov);
		RCache.set_xform_world(*item.pMatrix);
#ifdef USE_DX11
		set_dynamic_world_prev(item.pMatrix);
#endif
		RImplementation.apply_object(item.pObject);
		RImplementation.apply_lmaterial();
		//if (item.b_hud_mode)
		//{
		//	//new feature
		//}
		V->Render(calcLOD(item.ssa, V->vis.sphere.R));
	}

	if (_clear)
		graph.clear();

	RCache.set_xform_world(Fidentity);
#ifdef USE_DX11
	RCache.set_xform_world_prev(Fidentity);
#endif
}

template<bool BusMask, CDSGraphManager::StaticSubset Subset>
void CDSGraphManager::r_dsgraph_render_graph(RenderQueueArray& queues, u32 _priority, bool _clear, bool static_geometry)
{
	constexpr bool filtered = Subset != StaticSubset::All;
	static_assert(!filtered || !BusMask);
	VERIFY(!filtered || (static_geometry && !_clear));
	RCache.set_xform_world(Fidentity);
#ifdef USE_DX11
	RCache.set_xform_world_prev(Fidentity);
	if (!static_geometry)
		prune_dynamic_world_prev();
#endif

	for (u32 iPass = 0; iPass < SHADER_PASSES_MAX; ++iPass)
	{
		auto& queue = queues[_priority][iPass];
		if (queue.empty())
			continue;

		// 1. Sort by generated sort key to replicate previous fixed map behaviour
		// The full draw on the capture frame sorted the retained light queues. Re-sorting
		// between subsets could reorder packets with equal keys.
		if constexpr (!BusMask && !filtered)
		{
			PROF_EVENT("r_dsgraph_sort", PROF_CAT(Rendering));
			if (queue.size() < 4096)
				std::sort(queue.begin(), queue.end());
			else
				xr_parallel_sort(queue.begin(), queue.end());
		}

		// 2. Render
		PROF_EVENT("r_dsgraph_submit", PROF_CAT(Rendering));
		vs_type pVS = nullptr;

#if defined(USE_DX10) || defined(USE_DX11)
		gs_type pGS = nullptr;
#endif

		ps_type pPS = nullptr;

#ifdef USE_DX11
		hs_type pHS = nullptr;
		ds_type pDS = nullptr;
#endif
		
		R_constant_table* pCS = nullptr;
		ID3DState* pState = nullptr;
		STextureList* pTextures = nullptr;

#ifdef USE_DX11
		// r__pip_static_clip: armed for this graph's priority-0 static queue during the scope pass only (counts)
		const bool clip_test = !BusMask && static_geometry && _priority == 0 && s_pip_static_clip.graph == this;
		bool clip_vs_stock_name = false;
#endif

        for (auto& packet : queue)
        {
            if constexpr (filtered)
                if (packet.item.smap_plain != (Subset == StaticSubset::PlainDepth))
                    continue;

#if defined(USE_DX10) || defined(USE_DX11)
            u32 value = 0;
            if constexpr (BusMask)
            {
                value = bus_mask_value(packet.item.pObject, packet.item.bus_tag);
                if (!value)
                    continue;
            }
#endif

            // A queue may start after a skipped state change (a filtered subset, or any earlier
            // pass that left a GS/HS/DS bound). Bind even null optional stages on every queue's
            // first draw so it cannot inherit them (T-0098: the dynamic queue after a filtered
            // static subset). RCache skips unchanged stages, so this costs compares only.
            const bool first = !pState;
            {
                if (packet.pState != pState)
                {
                    pState = packet.pState;
                    RCache.set_States(pState);
                }

#if defined(USE_DX10) || defined(USE_DX11)
                if (first || packet.pGS != pGS)
                {
                    pGS = packet.pGS;
                    RCache.set_GS(pGS);
                }
#endif

#ifdef USE_DX11
                if (first || packet.pHS != pHS)
                {
                    pHS = packet.pHS;
                    RCache.set_HS(pHS);
                }
                if (first || packet.pDS != pDS)
                {
                    pDS = packet.pDS;
                    RCache.set_DS(pDS);
                }
#endif
            }

            // Compare low key stuff regardless, too high collision probability
            if (packet.pVS != pVS)
            {
                pVS = packet.pVS;
                RCache.set_VS(pVS);
#ifdef USE_DX11
                if (clip_test)
                    clip_vs_stock_name = pip_static_clip_vs_stock_name(pVS);
#endif
            }

            if constexpr (!BusMask)
            {
                if (first || packet.pPS != pPS)
                {
                    pPS = packet.pPS;
                    RCache.set_PS(pPS);
                }
            }

            if (packet.pCS != pCS)
            {
                pCS = packet.pCS;
                // material binders read it: the list of an earlier pass may be freed by now
                RCache.pass_textures = packet.pTextures;
                RCache.set_Constants(pCS);
            }

            if (packet.pTextures != pTextures)
            {
                pTextures = packet.pTextures;
                RCache.set_Textures(pTextures);
                RImplementation.apply_lmaterial();
            }

			auto& item = packet.item;
#ifdef USE_DX11
			if (clip_test)
				pip_static_clip_count(packet, clip_vs_stock_name); // diagnostic: the draw is always submitted
#endif
			// Opaque custom-FOV geometry keeps all of its original material passes.
			CCustomFOVInitializer projection(item.fov, true);
			if (!static_geometry)
			{
				RCache.set_xform_world(*item.pMatrix);
#ifdef USE_DX11
				set_dynamic_world_prev(item.pMatrix);
#endif
				RImplementation.apply_object(item.pObject);
				RImplementation.apply_lmaterial();
			}

			float LOD = calcLOD(item.ssa, item.pVisual->vis.sphere.R);
#ifdef USE_DX11
			RCache.LOD.set_LOD(LOD);
#endif
#if defined(USE_DX10) || defined(USE_DX11)
			if constexpr (BusMask)
				bus_mask_apply(value);
#endif
			item.pVisual->Render(LOD);
		}

#ifdef USE_DX11
		// The next (dynamic) queue assumes these optional stages start unbound.
		if constexpr (filtered)
		{
			if (pGS) RCache.set_GS(nullptr);
			if (pHS) RCache.set_HS(nullptr);
			if (pDS) RCache.set_DS(nullptr);
		}
#endif
		if (_clear)
			queue.clear();
	}

#ifdef USE_DX11
	if (!static_geometry)
		RCache.set_xform_world_prev(Fidentity);
#endif
}

#if defined(USE_DX10) || defined(USE_DX11)
// tagged world draws redraw with the matrix values part 0 used
static xr_vector<Fmatrix> bus_world_xforms;
#endif

void CDSGraphManager::r_dsgraph_bus_keep_xforms()
{
#if defined(USE_DX10) || defined(USE_DX11)
	bus_world_xforms.clear();
	u32 count = 0;
	for (u32 iPass = 0; iPass < SHADER_PASSES_MAX; ++iPass)
		for (auto& packet : RGraph.mapDynamicPasses[0][iPass])
			if (packet.item.bus_tag)
				++count;
	bus_world_xforms.reserve(count);
	for (u32 iPass = 0; iPass < SHADER_PASSES_MAX; ++iPass)
		for (auto& packet : RGraph.mapDynamicPasses[0][iPass])
			if (packet.item.bus_tag)
			{
				bus_world_xforms.push_back(*packet.item.pMatrix);
				packet.item.pMatrix = &bus_world_xforms.back();
			}
#endif
}

#if defined(USE_DX10) || defined(USE_DX11)
void CDSGraphManager::r_dsgraph_render_bus_mask()
{
	PROF_EVENT("r_dsgraph_render_bus_mask", PROF_CAT(Rendering));
	ID3DRenderTargetView* saved[XR_RT_SLOTS];
	const bool ids = RImplementation.Target->rt_bus_object_id;
	const u32 layer = bus_layer_bits;
	bus_mask_bind(saved);
	r_dsgraph_render_graph<true>(RGraph.mapDynamicPasses, 0, !ids && !layer, false);
	// the object ids draw in a second walk of the same items with the same depth test
	if (ids)
	{
		bus_mask_pass_begin(bus_pass_id, RImplementation.Target->rt_bus_object_id->pRT, 0);
		r_dsgraph_render_graph<true>(RGraph.mapDynamicPasses, 0, !layer, false);
	}
	// the layer bits draw again with no depth buffer, so walls hide nothing
	if (layer)
	{
		ID3DDepthStencilView* zb = RCache.get_ZB();
		bus_mask_pass_begin(bus_pass_layer, RImplementation.Target->rt_bus_mask_layer->pRT, layer);
		r_dsgraph_render_graph<true>(RGraph.mapDynamicPasses, 0, true, false);
		RCache.set_ZB(zb);
	}
	bus_mask_unbind(saved);
}

// a leaf with its per-object constants over the states the caller set, in its own field of view when it has one
template <typename Item>
static void bus_leaf_render(const Item& item)
{
	// queue draws take the near depth range, sorted ones keep the scene's
	CCustomFOVInitializer projection(item.fov, !item.pSE->flags.bStrictB2F);
	RCache.set_xform_world(*item.pMatrix);
	RImplementation.apply_object(item.pObject);
	RImplementation.apply_lmaterial();

	float LOD = calcLOD(item.ssa, item.pVisual->vis.sphere.R);
#ifdef USE_DX11
	RCache.LOD.set_LOD(LOD);
#endif
	item.pVisual->Render(LOD);
}

// one tagged forward draw into the bound mask target over states already set, a particle covers what it draws and a mesh copies its pass coverage
template <typename Item>
static void bus_forward_draw(const Item& item, u32 value)
{
	bool moved = false;
	if (item.pVisual->dcast_ParticleCustom())
		bus_mask_apply_particle(value, item.pSE->passes[0]._get());
	else
		moved = bus_mask_apply_mesh(value, item.pSE->passes[0]._get());
	bus_leaf_render(item);
	if (moved)
		bus_mask_slot0_restore();
}

// what a tagged item writes in the walk that runs, a particle its tag in the particle pass alone, a HUD particle or an additive mesh nothing
// a mesh keeps the bits of mesh_bits, the forward opt-in for kept items and every bit for hidden ones
template <typename Item>
static u32 bus_forward_value(const Item& item, u32 mesh_bits)
{
	if (!item.bus_tag)
		return 0;
	if (IParticleCustom* p = item.pVisual->dcast_ParticleCustom())
		return bus_mask_pass == bus_pass_particle && !p->GetHudMode() ? item.bus_tag : 0;
	const u32 tag = item.bus_tag & mesh_bits;
	if (!tag || bus_mask_pass == bus_pass_particle || !bus_mask_mesh_draws(item.pSE->passes[0]._get()))
		return 0;
	return bus_mask_value(item.pObject, tag);
}

// notes whether a tagged item is a mesh of the given bits or a world particle, HUD particles count as neither
template <typename Item>
static void bus_forward_kind(const Item& item, u32 mesh_bits, bool& meshes, bool& particles)
{
	if (!item.bus_tag)
		return;
	if (IParticleCustom* p = item.pVisual->dcast_ParticleCustom())
		particles |= !p->GetHudMode();
	else
		meshes |= !!(item.bus_tag & mesh_bits);
}

// the kept queue 1 packets, the kept sorted items and the hidden list into the target the walk points at
template <typename Packets, typename Sorted, typename Hidden>
static void bus_forward_walk(Packets& packets, Sorted& sorted, Hidden& hidden)
{
	for (auto& packet : packets)
	{
		auto& item = packet.item;
		const u32 value = bus_forward_value(item, CDSGraphManager::bus_forward_bits);
		if (!value)
			continue;
		RCache.set_States(packet.pState);
		RCache.set_GS(packet.pGS);
#ifdef USE_DX11
		RCache.set_HS(packet.pHS);
		RCache.set_DS(packet.pDS);
#endif
		RCache.set_VS(packet.pVS);
		RCache.pass_textures = packet.pTextures;
		RCache.set_Constants(packet.pCS);
		RCache.set_Textures(packet.pTextures);
		bus_forward_draw(item, value);
	}
	auto elements = [](auto& list, u32 mesh_bits)
	{
		for (auto& item : list)
		{
			const u32 value = bus_forward_value(item, mesh_bits);
			if (!value)
				continue;
			RCache.set_Element(item.pSE);
			bus_forward_draw(item, value);
		}
	};
	elements(sorted, CDSGraphManager::bus_forward_bits);
	elements(hidden, 0u);
}

// the hidden leaves of this walk that write depth, with their own elements into the hidden depth and no colour target
template <typename Hidden>
static void bus_hidden_depth_pass(Hidden& list, ID3DRenderTargetView* rt)
{
	RCache.set_RT(nullptr, 0);
	RCache.set_ZB(RImplementation.Target->rt_bus_hidden_depth->pZRT);
	for (auto& item : list)
	{
		if (item.pVisual->dcast_ParticleCustom())
			continue;
		const SPass* pass = item.pSE->passes[0]._get();
		if (!bus_hidden_writes_depth(pass) || !bus_mask_value(item.pObject, item.bus_tag))
			continue;
		RCache.set_Element(item.pSE);
		bus_hidden_depth_apply();
		bus_leaf_render(item);
	}
	RCache.set_RT(rt, 0);
}

// the hidden leaves into the target the walk points at, over the bound hidden depth
// a leaf that writes depth draws where it is nearest, one that does not keeps its own depth test
template <typename Hidden>
static void bus_hidden_redraw(Hidden& list)
{
	for (auto& item : list)
	{
		if (item.pVisual->dcast_ParticleCustom())
			continue;
		const SPass* pass = item.pSE->passes[0]._get();
		const u32 value = bus_mask_mesh_draws(pass) ? bus_mask_value(item.pObject, item.bus_tag) : 0;
		if (!value)
			continue;
		RCache.set_Element(item.pSE);
		bool moved = false;
		if (bus_hidden_writes_depth(pass))
			bus_mask_apply(value);
		else
			moved = bus_mask_apply_mesh(value, pass);
		bus_leaf_render(item);
		if (moved)
			bus_mask_slot0_restore();
	}
}

// tagged queue 1 and sorted items keep their packets and a copy of their matrix, which their own draw then reads too
void CDSGraphManager::r_dsgraph_bus_keep_forward()
{
	bus_forward_packets.clear();
	bus_forward_sorted.clear();
	bus_forward_xforms.clear();
	u32 count = 0;
	for (auto& packet : RGraph.mapDynamicPasses[1][0])
		count += packet.item.bus_tag != 0;
	for (auto* sorted : { &RGraph.mapDynamicSorted.Sorted, &RGraph.mapCustomFOVSorted.Sorted })
		for (auto& item : *sorted)
			count += item.bus_tag != 0;
	if (!count)
		return;
	bus_forward_xforms.reserve(count);
	for (auto& packet : RGraph.mapDynamicPasses[1][0])
		if (packet.item.bus_tag)
		{
			bus_forward_xforms.push_back(*packet.item.pMatrix);
			packet.item.pMatrix = &bus_forward_xforms.back();
			bus_forward_packets.push_back(packet);
		}
	for (auto* sorted : { &RGraph.mapDynamicSorted.Sorted, &RGraph.mapCustomFOVSorted.Sorted })
		for (auto& item : *sorted)
			if (item.bus_tag)
			{
				bus_forward_xforms.push_back(*item.pMatrix);
				item.pMatrix = &bus_forward_xforms.back();
				bus_forward_sorted.push_back(item);
			}
}

// tagged forward, sorted and hidden items into the coverage targets and particles into their own target, after queue 1 and the sorted draw
void CDSGraphManager::r_dsgraph_render_bus_forward()
{
	PROF_EVENT("r_dsgraph_render_bus_forward", PROF_CAT(Rendering));
	CRenderTarget* T = RImplementation.Target;
	bool meshes = false;
	bool particles = false;
	for (auto& packet : bus_forward_packets)
		bus_forward_kind(packet.item, bus_forward_bits, meshes, particles);
	for (auto& item : bus_forward_sorted)
		bus_forward_kind(item, bus_forward_bits, meshes, particles);
	for (auto& item : bus_hidden)
		bus_forward_kind(item, ~0u, meshes, particles);
	particles = particles && T->rt_bus_particle_mask;
	meshes = meshes && T->rt_bus_cover_mask;
	const bool hidden = !bus_hidden.empty() && !bus_hidden_rects.empty() && T->rt_bus_hidden_depth;
	if (meshes || hidden || particles)
	{
		ID3DRenderTargetView* saved[XR_RT_SLOTS];
		bus_mask_bind(saved);
		ID3DDepthStencilView* zb = RCache.get_ZB();
		if (meshes || hidden)
		{
			bus_mask_pass_begin(bus_pass_tag, T->rt_bus_cover_mask->pRT, 0);
			bus_forward_walk(bus_forward_packets, bus_forward_sorted, bus_hidden);
			if (hidden)
			{
				bus_hidden_depth_resolve(bus_hidden_rects);
				bus_hidden_depth_pass(bus_hidden, T->rt_bus_cover_mask->pRT);
				bus_hidden_redraw(bus_hidden);
				RCache.set_ZB(zb);
			}
			if (T->rt_bus_cover_object_id)
			{
				bus_mask_pass_begin(bus_pass_id, T->rt_bus_cover_object_id->pRT, 0);
				bus_forward_walk(bus_forward_packets, bus_forward_sorted, bus_hidden);
				if (hidden)
				{
					RCache.set_ZB(T->rt_bus_hidden_depth->pZRT);
					bus_hidden_redraw(bus_hidden);
					RCache.set_ZB(zb);
				}
			}
			if (bus_layer_bits && T->rt_bus_cover_layer)
			{
				bus_mask_pass_begin(bus_pass_layer, T->rt_bus_cover_layer->pRT, bus_layer_bits);
				bus_forward_walk(bus_forward_packets, bus_forward_sorted, bus_hidden);
				// hidden leaves on the layer cover through walls, so their depth starts empty
				if (hidden)
				{
					HW.pContext->ClearDepthStencilView(T->rt_bus_hidden_depth->pZRT, D3D_CLEAR_DEPTH, 1.f, 0);
					bus_hidden_depth_pass(bus_hidden, T->rt_bus_cover_layer->pRT);
					bus_hidden_redraw(bus_hidden);
				}
				RCache.set_ZB(zb);
			}
		}
		// particles draw their tags into their own target alone, so the mask keeps the objects behind them
		if (particles)
		{
			bus_mask_pass_begin(bus_pass_particle, T->rt_bus_particle_mask->pRT, 0);
			bus_forward_walk(bus_forward_packets, bus_forward_sorted, bus_hidden);
		}
		bus_mask_unbind(saved);
	}
	bus_hidden.clear();
	bus_hidden_rects.clear();
	bus_hidden_xforms.clear();
	bus_forward_packets.clear();
	bus_forward_sorted.clear();
	bus_forward_xforms.clear();
}

// the tagged objects of the hidden bits the frame drew nowhere, into the hidden mask list far to near
void CDSGraphManager::r_dsgraph_add_bus_hidden()
{
	static xr_vector<IRenderable*> holders;
	static xr_vector<std::pair<float, CObject*>> found;
	static bool truncated = false;
	bus_hidden.clear();
	bus_hidden_rects.clear();
	bus_hidden_xforms.clear();
	bus_hidden_xforms.reserve(bus_hidden_max);
	ShaderBus::mask_holders(bus_hidden_bits, holders);
	found.clear();
	for (IRenderable* r : holders)
	{
		CObject* O = fast_dynamic_cast<CObject*>(r);
		ISpatial* S = r->SpatialComponent.get();
		dxRender_Visual* V = (dxRender_Visual*)r->renderable.visual;
		if (!O || !S || O->H_Parent() || !V || !S->spatial.node_ptr || V->vis.hom_frame == Device.dwFrame)
			continue;
		if (!(S->spatial.type & STYPE_RENDERABLE))
			S->spatial_updatesector();
		if (R4FullDetailRejectSpatial(S, true))
			continue;
		CSector* sector = (CSector*)S->spatial.sector;
		if (!sector || !is_sector_visible(sector))
			continue;
		bool seen = false;
		for (CFrustum& frustum : m_sector_frustums.find(sector)->val.first)
			if (frustum.testSphere_dirty(S->spatial.sphere.P, S->spatial.sphere.R))
			{
				seen = true;
				break;
			}
		if (!seen)
			continue;
		if (!(r->renderable.bus_mask & bus_hidden_bits & bus_layer_bits) && !RImplementation.HOM.visible(S->spatial.sphere))
			continue;
		found.emplace_back(Device.vCameraPosition.distance_to_sqr(S->spatial.sphere.P), O);
	}
	if (found.empty())
		return;

	std::sort(found.begin(), found.end(), [](const std::pair<float, CObject*>& a, const std::pair<float, CObject*>& b) { return a.first < b.first; });
	if (found.size() > bus_hidden_max)
	{
		if (!truncated)
			Msg("! [SHADER-BUS] more than %u hidden tagged objects in view, the farthest draw no mask", bus_hidden_max);
		truncated = true;
		found.resize(bus_hidden_max);
	}
	for (auto it = found.rbegin(); it != found.rend(); ++it)
	{
		CObject* O = it->second;
		dxRender_Visual* V = (dxRender_Visual*)O->renderable.visual;
		set_Object(O);
		val_busTag &= bus_hidden_bits;
		bus_hidden_xforms.push_back(O->renderable.xform);
		Fmatrix& xform = bus_hidden_xforms.back();
		const size_t listed = bus_hidden.size();
		bus_mask_only = true;
		add_Dynamic(O->renderable.visual, &xform);
		bus_mask_only = false;
		// the rectangle of the current pose, for an object whose insert listed a mesh leaf
		bool mesh = false;
		for (size_t i = listed; i < bus_hidden.size(); ++i)
			mesh |= !bus_hidden[i].pVisual->dcast_ParticleCustom();
		if (mesh)
		{
			Fbox3 box = bus_hidden_box(V);
			box.xform(xform);
			const Fvector4 rect = bus_hidden_rect(box);
			if (rect.x < rect.z && rect.y < rect.w)
				bus_hidden_rects.push_back(rect);
		}
		// stamped as drawn and made a crow, so the game updates it like a seen object at any range
		V->vis.hom_frame = Device.dwFrame;
		O->MakeMeCrow();
	}
	set_Object();
}
#endif

//////////////////////////////////////////////////////////////////////////
// HUD render
#if defined(USE_DX10) || defined(USE_DX11)
// the redraw draws with the matrix values the list's own draw used
static xr_vector<Fmatrix> bus_hud_xforms;
#endif

void CDSGraphManager::r_dsgraph_render_hud()
{
	PROF_EVENT("r_dsgraph_render_hud", PROF_CAT(Rendering));
	const bool mask = bus_mask_begin();
	CHudInitializer initializer(true);

	// Rendering
	RImplementation.rmNear();
	if (mask) r_dsgraph_render_hud_mask(RGraph.mapHUD);
	else r_dsgraph_render_graph_sorted(RGraph.mapHUD);
	if (mask) r_dsgraph_render_hud_mask(RGraph.mapCustomFOV);
	else r_dsgraph_render_graph_sorted(RGraph.mapCustomFOV);

	if (!RGraph.mapCamAttached.empty())
	{
		initializer.SetCamMode();
		if (mask) r_dsgraph_render_hud_mask(RGraph.mapCamAttached);
		else r_dsgraph_render_graph_sorted(RGraph.mapCamAttached);
	}
	RImplementation.rmNormal();

#if defined(USE_DX11) //  Redotix99: for 3D Shader Based Scopes 		
	if (scope_3D_fake_enabled)
	{
		// Render scope_3D to any buffer; none has as many samples as the scene of the realistic set
		RCache.set_RT(xrn_msaa_on() ? nullptr : RImplementation.Target->rt_ssfx_temp->pRT, 3);

		initializer.SetHudMode();
		if (mask) r_dsgraph_render_hud_mask(RGraph.mapScopeHUD);
		else r_dsgraph_render_graph_sorted(RGraph.mapScopeHUD);
		initializer.SetCamMode();
		r_dsgraph_render_graph_sorted(RGraph.mapScopeCamAttached);
		initializer.SetHudMode();

		if (!RImplementation.o.ssfx_motionvectors)
			RCache.set_RT(NULL, 3);
		else
			RCache.set_RT(xrn_scene_velocity(*RImplementation.Target), 3);
	}
	RGraph.mapScopeHUD.clear();
	RGraph.mapScopeCamAttached.clear();
#endif
}

void CDSGraphManager::r_dsgraph_render_hud_mask(R_dsgraph::mapDSGraphItems<float, false>& list)
{
#if defined(USE_DX10) || defined(USE_DX11)
	bus_hud_xforms.clear();
	bus_hud_xforms.reserve(list.size());
	for (auto& item : list)
	{
		bus_hud_xforms.push_back(*item.pMatrix);
		item.pMatrix = &bus_hud_xforms.back();
	}
	r_dsgraph_render_graph_sorted(list, false);

	PROF_EVENT("r_dsgraph_render_hud_mask", PROF_CAT(Rendering));
	ID3DRenderTargetView* rt[XR_RT_SLOTS];
	bus_mask_bind(rt);
	r_dsgraph_render_graph_sorted<float, false, true>(list, true);
	bus_mask_unbind(rt);
#endif
}

void CDSGraphManager::r_dsgraph_render_hud_ui()
{
	PROF_EVENT("r_dsgraph_render_hud_ui", PROF_CAT(Rendering));
	CHudInitializer initializer(true);

	RImplementation.rmNear();
	g_hud->RenderActiveItemUI();
	RImplementation.rmNormal();
}

void CDSGraphManager::r_dsgraph_render_cam_ui()
{
	PROF_EVENT("r_dsgraph_render_cam_ui", PROF_CAT(Rendering));

	// Change projection
	CHudInitializer initializer(2);
	
	// Rendering
	RImplementation.rmNear();
	g_hud->RenderCamAttachedUI();
	RImplementation.rmNormal();
}

//////////////////////////////////////////////////////////////////////////
// strict-sorted render
void CDSGraphManager::r_dsgraph_render_sorted(bool render_hud)
{
	r_dsgraph_render_ui();
	{
		PROF_EVENT("r_dsgraph_render_sorted", PROF_CAT(Rendering));
		// Rendering
		r_dsgraph_render_graph_sorted(RGraph.mapStaticSorted.Sorted, true);
		r_dsgraph_render_graph_sorted(RGraph.mapDynamicSorted.Sorted, true);
		r_dsgraph_render_graph_sorted(RGraph.mapCustomFOVSorted.Sorted, true);
	}

	if (render_hud)
		r_dsgraph_render_sorted_hud();

}

void CDSGraphManager::r_dsgraph_capture_hud()
{
	if (g_hud)
	{
		g_hud->Render_Last(dcast_IPortalTraverser());
		set_Object();
	}
}

#if defined(USE_DX11)
//////////////////////////////////////////////////////////////////////////
// strict-sorted render
// r__scope_scissor: the screen box (x right, y up, -0.5..0.5) of the 3DSS lenses that sample the frame, noted
// while the main view draws them; the next scope pass only renders around it. Invalid when a lens can't be placed.
Fbox2 g_scope_lens_box;
u32 g_scope_lens_box_frame = 0;

template <class Items>
static bool scope_item_reads_frame(const Items& item)
{
	if (!item.pSE)
		return false;
	for (const auto& pass : item.pSE->passes)
		if (pass->T)
			for (const auto& texture : *pass->T)
				if (texture.second && (texture.second->cName == "$user$generic_temp" || texture.second->cName == "$user$scene_final"))
					return true;
	return false;
}

template <class Graph>
static bool scope_lens_box(Graph& graph, Fbox2& box)
{
	for (auto& item : graph)
	{
		if (!scope_item_reads_frame(item))
			continue;
		CCustomFOVInitializer projection(item.fov);
		Fmatrix vp, wvp;
		vp.mul(RCache.xforms.get_P(), RCache.xforms.get_V());
		wvp.mul(vp, *item.pMatrix);
		// a skinned part's own box is its bind pose; the model's box follows the bones and holds the lens and the
		// scope body (3DSS transparent sights sample the frame there too)
		const CSkeletonX* skinned = dynamic_cast<const CSkeletonX*>(item.pVisual);
		const dxRender_Visual* model = skinned && skinned->GetParent() ? dynamic_cast<const dxRender_Visual*>(skinned->GetParent()) : nullptr;
		const Fbox& b = model ? model->vis.box : item.pVisual->vis.box;
		for (int i = 0; i < 8; ++i)
		{
			Fvector corner;
			b.getpoint(i, corner);
			Fvector4 p;
			wvp.transform(p, corner);
			if (p.w <= 0.05f) // the stock behind the eye: the weapon comes in from the bottom of the screen
			{
				box.modify(Fvector2().set(box.min.x <= box.max.x ? box.min.x : 0.f, -0.5f));
				continue;
			}
			box.modify(Fvector2().set(0.5f * p.x, 0.5f * p.y)); // transform() divides by w
		}
		static u32 s_box_log = 0;
		if (getenv("XR_SCOPE_DEBUG") && ++s_box_log % 120 == 1)
			Msg("* [SVP] lens item fov %.1f box %.3f,%.3f,%.3f - %.3f,%.3f,%.3f at %.3f,%.3f,%.3f -> screen %.3f,%.3f - %.3f,%.3f",
				item.fov, b.min.x, b.min.y, b.min.z, b.max.x, b.max.y, b.max.z, item.pMatrix->c.x, item.pMatrix->c.y,
				item.pMatrix->c.z, box.min.x, box.min.y, box.max.x, box.max.y);
	}
	return true;
}

void CDSGraphManager::r_dsgraph_render_ScopeSorted()  //  Redotix99: for 3D Shader Based Scopes 	
{
	// Change projection
	CHudInitializer initializer(true);
	if (!Device.m_SecondViewport.IsSVPFrame())
	{
		Fbox2 box;
		box.invalidate();
		bool ok = scope_lens_box(RGraph.mapScopeHUDSorted, box);
		for (const auto& item : RGraph.mapScopeCamAttachedSorted) // placed in another projection: not handled
			ok = ok && !scope_item_reads_frame(item);
		if (ok && box.min.x <= box.max.x)
		{
			g_scope_lens_box = box;
			g_scope_lens_box_frame = Device.dwFrame;
		}
	}

	// Rendering
	RImplementation.rmNear();
	r_dsgraph_render_graph_sorted(RGraph.mapScopeHUDSorted, true);
	initializer.SetCamMode();
	r_dsgraph_render_graph_sorted(RGraph.mapScopeCamAttachedSorted, true);
	RImplementation.rmNormal();
}
#endif

#if RENDER == R_R4
void CDSGraphManager::r_dsgraph_extract_native_ui()
{
	// Hold PDA screens and WearableDevices screen glass for the native pass.
	// Attachment widgets draw directly through RenderActiveItemUI, outside these
	// queues. Their glass must follow them instead of being baked into the scene.
	RGraph.hasNativeHudAttachments = false;
	dlss::ExtractNativeUi(RGraph.mapHUDSorted.Sorted, RGraph.mapHUDNativeUi, [this](const auto& item)
	{
		for (const auto& pass : item.pSE->passes)
		{
			if (!pass->T) continue;
			for (const auto& texture : *pass->T)
			{
				if (!texture.second) continue;
				if (texture.second->cName == "$user$ui") return true;
				if (dlss::IsWearableScreenGlass(texture.second->cName.c_str()))
				{
					RGraph.hasNativeHudAttachments = true;
					return true;
				}
			}
		}
		return false;
	});
	// Do not leave a second copy in an emissive or distortion scene pass.
	dlss::RemoveNativeUiDuplicates(RGraph.mapHUDSorted.Emissive, RGraph.mapHUDNativeUi);
	dlss::RemoveNativeUiDuplicates(RGraph.mapHUDSorted.Distort, RGraph.mapHUDNativeUi);
}

void CDSGraphManager::r_dsgraph_render_native_ui(bool renderHudUi)
{
	PROF_EVENT("r_dsgraph_render_native_ui");
	// Draw widgets once, at display resolution with the unjittered HUD projection,
	// before the sorted PDA/glass meshes, preserving the forward-pass ordering.
	if (renderHudUi) r_dsgraph_render_hud_ui();
	CHudInitializer initializer(true);
	RImplementation.rmNear();
	r_dsgraph_render_graph_sorted(RGraph.mapHUDNativeUi, true);
	RImplementation.rmNormal();
}

void CDSGraphManager::r_dsgraph_extract_dlss_effects()
{
	// Laser beams are thin and bright, and follow the weapon without motion
	// vectors of their own; reconstructed, they flickered. Hold them, on the
	// weapon and on NPCs, for the pass after the upscaler.
	const auto isLaser = [](const auto& item)
	{
		for (const auto& pass : item.pSE->passes)
		{
			const char* name = pass->ps ? pass->ps->cName.c_str() : nullptr;
			if (name && !strncmp(name, "models_laserbeam", 16)) return true;
		}
		return false;
	};
	// Holo and red dot reticles on the weapon, too: reconstructed from fewer
	// pixels they came out blurred. Reticles with the scope lens flag are in the
	// scope lists instead and already drawn after the upscaler.
	// SSS 24 marks its laser dot, reticle and PDA overlay shaders with afterupscaling().
	const auto isMarked = [](const auto& item) { return item.pSE->flags.bAfterUpscaling != 0; };
	const auto isEffect = [&](const auto& item)
	{
		if (isLaser(item) || isMarked(item)) return true;
		for (const auto& pass : item.pSE->passes)
		{
			const char* name = pass->ps ? pass->ps->cName.c_str() : nullptr;
			if (name && !strncmp(name, "models_reflex_reticle", 21)) return true;
		}
		return false;
	};
	dlss::ExtractNativeUi(RGraph.mapHUDSorted.Sorted, RGraph.mapDlssHudEffects, isEffect);
	const auto hold = [&](auto& list, const auto& predicate)
	{
		list.erase(std::remove_if(list.begin(), list.end(), [&](const auto& item)
		{
			if (!predicate(item)) return false;
			RGraph.mapDlssEffects.push_back(item);
			return true;
		}), list.end());
	};
	hold(RGraph.mapDynamicSorted.Sorted, [&](const auto& item) { return isLaser(item) || isMarked(item); });
	// Attachments with their own FOV draw like world geometry, with the FOV in the item.
	hold(RGraph.mapCustomFOVSorted.Sorted, isEffect);
}

void CDSGraphManager::r_dsgraph_render_dlss_effects()
{
	PROF_EVENT("r_dsgraph_render_dlss_effects");
	r_dsgraph_render_graph_sorted(RGraph.mapDlssEffects, true);
	if (RGraph.mapDlssHudEffects.empty()) return;
	CHudInitializer initializer(true);
	RImplementation.rmNear();
	r_dsgraph_render_graph_sorted(RGraph.mapDlssHudEffects, true);
	RImplementation.rmNormal();
}

// Reflex sight reticles without the scope lens flag stay in the scene with the
// HUD when effects are not held for after the upscaler. Keep copies for frame
// generation's mask, drawn after the upscaler. Held reticles are already gone
// from these lists and go into the mask with the laser beams.
void CDSGraphManager::r_dsgraph_extract_fg_reticles()
{
	RGraph.mapFgReticles.clear();
	const auto copyReticles = [&](const auto& list)
	{
		for (const auto& item : list)
		{
			for (const auto& pass : item.pSE->passes)
			{
				const char* name = pass->ps ? pass->ps->cName.c_str() : nullptr;
				if (!name || strncmp(name, "models_reflex_reticle", 21)) continue;
				RGraph.mapFgReticles.push_back(item);
				break;
			}
		}
	};
	copyReticles(RGraph.mapHUDSorted.Sorted);
	copyReticles(RGraph.mapCustomFOVSorted.Sorted);
}

void CDSGraphManager::r_dsgraph_render_fg_reticles()
{
	PROF_EVENT("r_dsgraph_render_fg_reticles");
	// Custom FOV attachments were drawn in the scene without the HUD setup.
	R_dsgraph::mapDSGraphItems<float, true> customFov;
	auto& reticles = RGraph.mapFgReticles;
	reticles.erase(std::remove_if(reticles.begin(), reticles.end(), [&](const auto& item)
	{
		if (item.fov == 0.f) return false;
		customFov.push_back(item);
		return true;
	}), reticles.end());
	r_dsgraph_render_graph_sorted(customFov, true);
	if (reticles.empty()) return;

	CHudInitializer initializer(true);
	RImplementation.rmNear();
	r_dsgraph_render_graph_sorted(RGraph.mapFgReticles, true);
	RImplementation.rmNormal();
}

void CDSGraphManager::r_dsgraph_render_fg_mask(bool reticles)
{
	PROF_EVENT("r_dsgraph_render_fg_mask");
	// Only these: the effects lists may hold particles, and the scope lists lenses.
	// The effects lists also hold the reflex reticles taken out of the scene.
	const auto matches = [&](const auto& item)
	{
		for (const auto& pass : item.pSE->passes)
		{
			const char* name = pass->ps ? pass->ps->cName.c_str() : nullptr;
			if (!name) continue;
			if (!strncmp(name, "models_reflex_reticle", 21)) return true;
			if (!reticles && !strncmp(name, "models_laserbeam", 16)) return true;
		}
		return false;
	};
	const auto anyMatch = [&](const auto& from)
	{
		return std::any_of(from.begin(), from.end(), matches);
	};
	const auto draw = [&](const auto& from)
	{
		std::decay_t<decltype(from)> items;
		for (const auto& item : from)
		{
			if (matches(item)) items.push_back(item);
		}
		this->r_dsgraph_render_graph_sorted(items, true);
	};

	if (!reticles) draw(RGraph.mapDlssEffects);
	const auto& hud = reticles ? RGraph.mapScopeHUDSorted : RGraph.mapDlssHudEffects;
	const bool camScopes = reticles && anyMatch(RGraph.mapScopeCamAttachedSorted);
	if (!anyMatch(hud) && !camScopes) return;

	CHudInitializer initializer(true);
	RImplementation.rmNear();
	draw(hud);
	if (camScopes)
	{
		initializer.SetCamMode();
		draw(RGraph.mapScopeCamAttachedSorted);
	}
	RImplementation.rmNormal();
}
#endif

#if RENDER == R_R4
#include "svp_lens.h"
#include "SkeletonX.h"
svp_lens_info g_svp_lens;

static bool samples_scope_view(ShaderElement* se)
{
	for (const auto& pass : se->passes)
	{
		if (!pass->T) continue;
		for (const auto& texture : *pass->T)
			if (texture.second && texture.second->cName == r2_RT_secondVP)
				return true;
	}
	return false;
}

// How much smaller than the scope view the lens meshes draw it: the part of the view they sample (GAMMA's lens
// shaders sample it at the mesh texture coordinates, x squeezed about the centre by the screen aspect) over their
// size on screen. 0: unknown (no vertex copy, coordinates outside 0..1 that wrap, a corner behind the camera).
template <class Graph>
static float scope_lens_minify(Graph& graph, svp_lens_info& lens)
{
	float minify = 0.f, largest = 0.f;
	lens.minify_v = lens.radius = 0.f;
	for (auto& item : graph)
	{
		if (!item.pSE || !samples_scope_view(item.pSE))
			continue;
		auto* skinned = dynamic_cast<CSkeletonX*>(item.pVisual);
		Fbox2 uv;
		if (!skinned || !skinned->GetUVBounds(uv) || uv.min.x < -0.001f || uv.min.y < -0.001f || uv.max.x > 1.001f ||
			uv.max.y > 1.001f)
		{
			lens.minify_v = lens.radius = 0.f;
			return 0.f;
		}
		CCustomFOVInitializer projection(item.fov);
		Fmatrix vp, wvp;
		vp.mul(RCache.xforms.get_P(), RCache.xforms.get_V());
		wvp.mul(vp, *item.pMatrix);
		Fbox2 screen;
		screen.invalidate();
		const Fbox& box = item.pVisual->vis.box;
		for (int i = 0; i < 8; ++i)
		{
			Fvector corner;
			box.getpoint(i, corner);
			Fvector4 p;
			wvp.transform(p, corner);
			if (p.w <= EPS_S)
			{
				lens.minify_v = lens.radius = 0.f;
				return 0.f;
			}
			screen.modify(Fvector2().set(p.x * 0.5f, p.y * 0.5f)); // 0..1 of the screen per unit
		}
		const float sx = screen.max.x - screen.min.x, sy = screen.max.y - screen.min.y;
		if (sx <= EPS_S || sy <= EPS_S)
		{
			lens.minify_v = lens.radius = 0.f;
			return 0.f;
		}
		const float aspect = float(Device.dwWidth) / float(Device.dwHeight);
		const float m = std::min((uv.max.x - uv.min.x) / aspect / sx, (uv.max.y - uv.min.y) / sy);
		minify = minify > 0.f ? std::min(minify, m) : m;
		if (sy > largest)
		{
			largest = sy;
			const float r = 0.25f * (sx * aspect + sy); // screen heights
			lens.minify_v = (uv.max.y - uv.min.y) / sy;
			lens.radius = r;
			lens.centre_x = 0.5f * (screen.min.x + screen.max.x) * aspect / r;
			lens.centre_y = -0.5f * (screen.min.y + screen.max.y) / r;
		}
	}
	return minify;
}

// XR_PIP_SCISSOR_2D (r4_R_render.cpp): the part of the scope view the 2D lenses (the HUD meshes sampling it) showed
// in the main view, x right, y down, 0..1 of its width and height. GAMMA's lens shaders sample the view at the mesh
// texture coordinates, x squeezed about the centre by the screen aspect (scope_lens_minify), so the lens's screen
// box does not bound what it shows: the box holds the texture coordinates mapped that way and, for a lens sampling
// the view at its own place on screen instead, the screen box of the whole model too. Published only when two
// consecutive main views bounded the same lenses (same meshes and shaders); it then holds both views' boxes and
// their step carried on once more. Any lens that can't be bounded (no vertex copy, texture coordinates outside
// 0..1, which wrap, a corner behind the eye, a scope-view sampler in another list) publishes nothing.
Fbox2 g_scope_lens2d_view;
u32 g_scope_lens2d_frame = 0;

static bool pip_scissor_2d_env()
{
	static const bool on = [] {
		const char* v = getenv("XR_PIP_SCISSOR_2D");
		return !(v && v[0] == '0'); // default on (user decision 2026-12-20), =0 turns it off
	}();
	return on;
}

template <class Graph>
static bool scope_lens2d_none(const Graph& graph)
{
	for (const auto& item : graph)
		if (item.pSE && samples_scope_view(item.pSE))
			return false;
	return true;
}

template <class Graph>
static bool scope_lens2d_box(const Graph& graph, Fbox2& view, u64& sig)
{
	view.invalidate();
	sig = 1469598103934665603ull;
	const float aspect = float(Device.dwWidth) / float(Device.dwHeight);
	for (const auto& item : graph)
	{
		if (!item.pSE || !samples_scope_view(item.pSE))
			continue;
		auto* skinned = dynamic_cast<CSkeletonX*>(item.pVisual);
		Fbox2 uv;
		if (!skinned || !skinned->GetUVBounds(uv) || uv.min.x < -0.001f || uv.min.y < -0.001f || uv.max.x > 1.001f ||
			uv.max.y > 1.001f)
			return false;
		view.modify(Fvector2().set(0.5f + (uv.min.x - 0.5f) / aspect, uv.min.y));
		view.modify(Fvector2().set(0.5f + (uv.max.x - 0.5f) / aspect, uv.max.y));
		CCustomFOVInitializer projection(item.fov);
		Fmatrix vp, wvp;
		vp.mul(RCache.xforms.get_P(), RCache.xforms.get_V());
		wvp.mul(vp, *item.pMatrix);
		// a skinned part's own box is its bind pose; the model's box follows the bones (scope_lens_box)
		const dxRender_Visual* model = skinned->GetParent() ? dynamic_cast<const dxRender_Visual*>(skinned->GetParent()) : nullptr;
		const Fbox& b = model ? model->vis.box : item.pVisual->vis.box;
		for (int i = 0; i < 8; ++i)
		{
			Fvector corner;
			b.getpoint(i, corner);
			Fvector4 p;
			wvp.transform(p, corner); // divides by w
			if (p.w <= EPS_S)
				return false;
			view.modify(Fvector2().set(0.5f + 0.5f * p.x, 0.5f - 0.5f * p.y));
		}
		for (const u64 v : {u64(uintptr_t(item.pVisual)), u64(uintptr_t(item.pSE))})
			sig = (sig ^ v) * 1099511628211ull;
	}
	return view.min.x <= view.max.x;
}

#endif

void CDSGraphManager::r_dsgraph_render_sorted_hud()
{
	PROF_EVENT("r_dsgraph_render_sorted_hud", PROF_CAT(Rendering));
#if	RENDER==R_R4
	// With an 8-bit scene the formats differ and the copy does nothing. Keep it so
	// when the scene is held in floating point for the upscaler.
	// D3D11 drops a copy between formats of different sizes; skip it here, as the Vulkan backend
	// reports every dropped copy as a possible bug.
	if (!RImplementation.Target->dlss_hdr_swapped &&
		RImplementation.Target->rt_Accumulator->fmt == RImplementation.Target->rt_Generic_0->fmt)
		HW.pContext->CopyResource(RImplementation.Target->rt_Accumulator->pSurface, RImplementation.Target->rt_Generic_0->pSurface);
#endif
	CHudInitializer initializer(true);
#if RENDER == R_R4
	if (ps_r__true_pip && !Device.m_SecondViewport.inPass)
	{
		g_svp_lens.minify = scope_lens_minify(RGraph.mapHUDSorted.Sorted, g_svp_lens);
		g_svp_lens.frame = Device.dwFrame;
	}
	if (pip_scissor_2d_env() && !Device.m_SecondViewport.inPass)
	{
		static Fbox2 s_prev;
		static u64 s_prev_sig = 0;
		static u32 s_calls = 0, s_prev_call = 0;
		++s_calls;
		g_scope_lens2d_frame = 0; // withdrawn unless this view publishes it again
		Fbox2 view;
		u64 sig = 0;
		const auto& G = RGraph;
		const bool ok = scope_lens2d_none(G.mapHUDSorted.Emissive) && scope_lens2d_none(G.mapHUDSorted.Distort) &&
			scope_lens2d_none(G.mapCamAttachedSorted.Sorted) && scope_lens2d_none(G.mapCamAttachedSorted.Emissive) &&
			scope_lens2d_none(G.mapScopeHUDSorted) && scope_lens2d_none(G.mapScopeCamAttachedSorted) &&
			scope_lens2d_none(G.mapHUDNativeUi) && scope_lens2d_none(G.mapDlssHudEffects) &&
			scope_lens2d_none(G.mapDlssEffects) && scope_lens2d_none(G.mapCustomFOVSorted.Sorted) &&
			scope_lens2d_box(G.mapHUDSorted.Sorted, view, sig);
		if (ok)
		{
			if (s_prev_call + 1 == s_calls && sig == s_prev_sig)
			{
				Fbox2 out;
				out.min.x = std::min({view.min.x, s_prev.min.x, 2.f * view.min.x - s_prev.min.x});
				out.min.y = std::min({view.min.y, s_prev.min.y, 2.f * view.min.y - s_prev.min.y});
				out.max.x = std::max({view.max.x, s_prev.max.x, 2.f * view.max.x - s_prev.max.x});
				out.max.y = std::max({view.max.y, s_prev.max.y, 2.f * view.max.y - s_prev.max.y});
				g_scope_lens2d_view = out;
				g_scope_lens2d_frame = Device.dwFrame;
			}
			s_prev = view;
			s_prev_sig = sig;
			s_prev_call = s_calls;
		}
	}
#endif

	RImplementation.rmNear();
	r_dsgraph_render_graph_sorted(RGraph.mapHUDSorted.Sorted, true);
	initializer.SetCamMode();
	r_dsgraph_render_graph_sorted(RGraph.mapCamAttachedSorted.Sorted, true);
	RImplementation.rmNormal();
}

//////////////////////////////////////////////////////////////////////////
// strict-sorted render
void CDSGraphManager::r_dsgraph_render_emissive(bool clear, bool renderHUD)
{
	PROF_EVENT("r_dsgraph_render_emissive", PROF_CAT(Rendering));
#if	RENDER!=R_R1
	r_dsgraph_render_graph_sorted(RGraph.mapStaticSorted.Emissive, clear);
	r_dsgraph_render_graph_sorted(RGraph.mapDynamicSorted.Emissive, clear);
	r_dsgraph_render_graph_sorted(RGraph.mapCustomFOVSorted.Emissive, clear);
	
	//	HACK: Calculate this only once
	CHudInitializer initializer(true);

	RImplementation.rmNear();
	r_dsgraph_render_graph_sorted(RGraph.mapHUDSorted.Emissive, clear);
	
	if (renderHUD)
		r_dsgraph_render_graph_sorted(RGraph.mapHUDSorted.Sorted, false);

	RImplementation.rmNormal();
#endif
}

void CDSGraphManager::r_dsgraph_render_water_ssr()
{
#ifdef USE_DX11
	PROF_EVENT("r_dsgraph_render_water_ssr", PROF_CAT(Rendering));
	std::sort(RGraph.mapWater.begin(), RGraph.mapWater.end());
	for (auto& N : RGraph.mapWater)
	{
		dxRender_Visual* V = N.pVisual;
		VERIFY(V);

		RCache.set_Shader(RImplementation.Target->s_ssfx_water_ssr);

		RCache.set_xform_world(*N.pMatrix);
		RImplementation.apply_object(N.pObject);
		RImplementation.apply_lmaterial();

		RCache.set_c("cam_pos", RImplementation.Target->Position_previous.x, RImplementation.Target->Position_previous.y, RImplementation.Target->Position_previous.z, 0.0f);

		// Previous matrix data
		RCache.set_c("m_current", RImplementation.Target->Matrix_current);
		RCache.set_c("m_previous", RImplementation.Target->Matrix_previous);

		V->Render(calcLOD(N.ssa, V->vis.sphere.R));
	}
#endif
}

void CDSGraphManager::r_dsgraph_render_water()
{
	PROF_EVENT("r_dsgraph_render_water_ssr", PROF_CAT(Rendering));
    std::sort(RGraph.mapWater.begin(), RGraph.mapWater.end());
    for (auto& N : RGraph.mapWater)
	{
		dxRender_Visual* V = N.pVisual;
		VERIFY(V);

#ifdef USE_DX11
		extern bool xrn_water_on(); // xrRenderPC_R4/r4_rendertarget_xrn_passes.cpp
		extern void xrn_water_shader();
		extern void xrn_water_constants();
		const bool own_water = xrn_water_on();
		if (own_water)
			xrn_water_shader();
		else if (RImplementation.o.ssfx_water)
		{
			RCache.set_Shader(RImplementation.Target->s_ssfx_water);
		}
#endif

		RCache.set_xform_world(*N.pMatrix);
		RImplementation.apply_object(N.pObject);
		RImplementation.apply_lmaterial();

		// Wind settings
		float WindDir = g_pGamePersistent->Environment().CurrentEnv->wind_direction;
		float WindVel = g_pGamePersistent->Environment().CurrentEnv->wind_velocity;
		RCache.set_c("wind_setup", WindDir, WindVel, 0, 0);
#ifdef USE_DX11
		if (own_water)
			xrn_water_constants();
#endif

		V->Render(calcLOD(N.ssa, V->vis.sphere.R));
	}
	RGraph.mapWater.clear();
}

//////////////////////////////////////////////////////////////////////////
// strict-sorted render
void CDSGraphManager::r_dsgraph_render_wmarks()
{
	PROF_EVENT("r_dsgraph_render_wmarks", PROF_CAT(Rendering));
#if	RENDER!=R_R1
	// Rendering
	r_dsgraph_render_graph_sorted(RGraph.mapStaticSorted.Wmark);
	r_dsgraph_render_graph_sorted(RGraph.mapDynamicSorted.Wmark);
	//	HACK: Calculate this only once
	CHudInitializer initalizer(true);

	RImplementation.rmNear();
	r_dsgraph_render_graph_sorted(RGraph.mapHUDSorted.Wmark);
	RImplementation.rmNormal();
#endif
}

//////////////////////////////////////////////////////////////////////////
// strict-sorted render
void CDSGraphManager::r_dsgraph_render_distort()
{
	PROF_EVENT("r_dsgraph_render_distort", PROF_CAT(Rendering));
	// Rendering
	r_dsgraph_render_graph_sorted(RGraph.mapStaticSorted.Distort, true);
	r_dsgraph_render_graph_sorted(RGraph.mapDynamicSorted.Distort, true);
	r_dsgraph_render_graph_sorted(RGraph.mapCustomFOVSorted.Distort, true);
	//	HACK: Calculate this only once
	CHudInitializer initalizer(true);

	RImplementation.rmNear();
	r_dsgraph_render_graph_sorted(RGraph.mapHUDSorted.Distort);
	RImplementation.rmNormal();
}

#include"LightTrack.h"
void CDSGraphManager::r_dsgraph_capture_static()
{
	PROF_EVENT("r_dsgraph_capture_static", PROF_CAT(Visibility))
	const bool dbg_enabled = PortalTraverseDbg_Enabled();
	PortalTraverseDebugStats* dbg = dbg_enabled ? &PortalTraverseDbg_Get() : nullptr;
	const bool opt_bucket = PortalTraverseDbg_IsOptions(i_options);

	if (i_start)
	{
		// Traverse sector/portal structure
		if (psDeviceFlags.test(rsDrawStatic))
		{
			if (dbg)
			{
				const u32 sector_nodes = u32(m_sector_frustums.size());
				dbg->static_sector_nodes += sector_nodes;
				if (opt_bucket)
					dbg->static_sector_nodes_opt += sector_nodes;
				else
					dbg->static_sector_nodes_noopt += sector_nodes;
			}

			// Determine visibility for static geometry hierrarhy
			for (auto& pair : m_sector_frustums)
			{
				xr_vector<CFrustum>& frustums = pair.val.first;
				if (frustums.empty())
					continue;

				if (frustums.size() == 1)
				{
					if (dbg)
					{
						++dbg->static_frustum_nodes;
						++dbg->static_add_root_calls;
						if (opt_bucket)
						{
							++dbg->static_frustum_nodes_opt;
							++dbg->static_add_root_calls_opt;
						}
						else
						{
							++dbg->static_frustum_nodes_noopt;
							++dbg->static_add_root_calls_noopt;
						}
					}
					add_Static((IRenderVisual*)pair.key->root(), frustums.front(), frustums.front().getMask());
					continue;
				}

				xr_vector<u32> masks;
				masks.reserve(frustums.size());
				for (CFrustum& frustum_node : frustums)
					masks.push_back(frustum_node.getMask());

				if (dbg)
				{
					dbg->static_frustum_nodes += u32(frustums.size());
					++dbg->static_add_root_calls;
					if (opt_bucket)
					{
						dbg->static_frustum_nodes_opt += u32(frustums.size());
						++dbg->static_add_root_calls_opt;
					}
					else
					{
						dbg->static_frustum_nodes_noopt += u32(frustums.size());
						++dbg->static_add_root_calls_noopt;
					}
				}

				add_Static_MultiFrustum((IRenderVisual*)pair.key->root(), frustums, masks);
			}
		}
	}
}

void CDSGraphManager::r_dsgraph_capture_lights()
{
	PROF_EVENT("r_dsgraph_capture_lights", PROF_CAT(Visibility))
	g_SpatialSpaceLights->q_frustum
	(
		lstLights,
		ISpatial_DB::O_ORDERED,
		STYPE_LIGHTSOURCE,
		i_frustum
	);

#if	RENDER==R_R1
	std::sort(lstLights.begin(), lstLights.end(), [](const ISpatialShared& _1, const ISpatialShared& _2) noexcept
	{
		if (!_1.get() || !_2.get()) return false;

		return	_1->spatial.sphere.P.distance_to_sqr(Device.vCameraPosition_saved) < _2->spatial.sphere.P.distance_to_sqr(Device.vCameraPosition_saved);
	});
#endif

	for (ISpatialShared spatial : lstLights)
	{
		if (0 == spatial) continue;
		if (R4FullDetailRejectSpatial(spatial.get(), i_mask[CDSGraphManager::fl_normal])) continue;
		spatial->spatial_updatesector();
		CSector* sector = (CSector*)spatial->spatial.sector;
		if (0 == sector) continue;

		if ((spatial->spatial.type & STYPE_LIGHTSOURCE))
		{
			// lightsource
			if (light* L = (light*)(spatial->dcast_Light()))
			{
				// Keep HUD lights and nearby anomaly lights out of the coarse sphere test.
				Fsphere& sphere = spatial->spatial.sphere;
				const bool skip_light_hom = L->flags.bHudMode
					|| sphere.P.distance_to_sqr(Device.vCameraPosition) < _sqr(sphere.R + 4.f);
				if (!skip_light_hom && !RImplementation.HOM.visible(sphere)) continue;

#if	RENDER==R_R1
				RImplementation.L_DB->add_light(L);
#else
				if (L->get_LOD() > ps_r2_shadow_lod_min && L->has_light_visible_from_sectors(*this))
				{
					RImplementation.Lights.add_light(L);
				}
#endif
			}
		}
	}
}

// true for a renderable holding a bit on the mask layer or an item with one, particles draw no layer
static bool bus_layer_holder(ISpatial* spatial)
{
	if (spatial->spatial.type & STYPE_PARTICLE)
		return false;
	IRenderable* renderable = spatial->dcast_Renderable();
	return renderable && ((renderable->renderable.bus_mask & CDSGraphManager::bus_layer_bits) || ShaderBus::layer_root(renderable));
}

void CDSGraphManager::r_dsgraph_capture_dynamic(CObject* O)
{
	PROF_EVENT("r_dsgraph_capture_dynamic", PROF_CAT(Visibility))
	const bool dbg_enabled = PortalTraverseDbg_Enabled();
	PortalTraverseDebugStats* dbg = dbg_enabled ? &PortalTraverseDbg_Get() : nullptr;
	const bool opt_bucket = PortalTraverseDbg_IsOptions(i_options);

	if (i_start)
	{
		if (psDeviceFlags.test(rsDrawDynamic))
		{
			// Traverse object database
			g_SpatialSpace->q_frustum
			(
				lstRenderables,
				ISpatial_DB::O_ORDERED,
				i_doptions,
				i_frustum
			);
			if (dbg)
			{
				const u32 spatial_count = u32(lstRenderables.size());
				dbg->dynamic_spatials += spatial_count;
				if (opt_bucket)
					dbg->dynamic_spatials_opt += spatial_count;
				else
					dbg->dynamic_spatials_noopt += spatial_count;
			}
			set_Object();
#if	RENDER==R_R1
			if (i_mask[CDSGraphManager::fl_normal])//normal phase
			{
				std::sort(lstRenderables.begin(), lstRenderables.end(), [](const ISpatialShared& _1, const ISpatialShared& _2) noexcept
				{
					if (!_1.get() || !_2.get()) return false;

					return	_1->spatial.sphere.P.distance_to_sqr(Device.vCameraPosition_saved) < _2->spatial.sphere.P.distance_to_sqr(Device.vCameraPosition_saved);
				});

				if (ps_actor_shadow_flags.test(1))
					g_hud->Render_First(dcast_IPortalTraverser());

				r_dsgraph_capture_hud();
			}
#endif
			u32 uID_LTRACK = u32(-1);
			if (i_mask[CDSGraphManager::fl_normal])//normal phase
			{
				// update light-vis for current entity / actor
				if (CObject* O = g_pGameLevel->CurrentViewEntity())
				{
					if (!O->getDestroy())
					{
						if (CROS_impl* R = (CROS_impl*)O->ROS())
							R->update(O);
					}
				}

				RImplementation.uLastLTRACK++;
				if (!lstRenderables.empty())
				{
					uID_LTRACK = RImplementation.uLastLTRACK % lstRenderables.size();
#if	RENDER!=R_R1
					// update light-vis for selected entity
					// track lighting environment
					if (IRenderable* renderable = (IRenderable*)lstRenderables[uID_LTRACK]->dcast_Renderable())
					{
						if (CROS_impl* T = (CROS_impl*)renderable->renderable_ROS())
							T->update(renderable);
					}
#endif
				}

			}

			// Determine visibility for dynamic part of scene
			for (u32 o_it = 0; o_it < lstRenderables.size(); o_it++)
			{
				ISpatialShared spatial = lstRenderables[o_it];
				if (0 == spatial) continue;
				if (R4FullDetailRejectSpatial(spatial.get(), i_mask[CDSGraphManager::fl_normal])) continue;
				CSector* sector = (CSector*)spatial->spatial.sector;
				if (0 == sector) continue;

				// Ground-level anomalies can fail the coarse sphere test even when visible.
				const bool skip_particle_hom = (spatial->spatial.type & STYPE_PARTICLE)
					&& spatial->spatial.sphere.P.distance_to_sqr(Device.vCameraPosition) < 60.f * 60.f;
				// an object holding a layer bit, or holding an item with one, stays in the frame when occlusion hides it
				if (i_mask[CDSGraphManager::fl_normal] && !skip_particle_hom && !RImplementation.HOM.visible(spatial->spatial.sphere)
					&& !(CDSGraphManager::bus_layer_bits && bus_layer_holder(spatial.get())))
					continue;

#if	RENDER==R_R1
				if ((spatial->spatial.type & STYPE_GLOW))
				{
					if (CGlow* glow = spatial->dcast_CGlow())
					{
						// It may be an glow
						RImplementation.L_Glows->add(glow);
					}
					continue;
				}
#endif

//				if ((spatial->spatial.type & STYPE_LIGHTSOURCE))
//				{
//					// lightsource
//					if (light* L = (light*)(spatial->dcast_Light()))
//					{
//#if	RENDER==R_R1
//						RImplementation.L_DB->add_light(L);
//#else
//						if (L->get_LOD() > EPS_L && L->has_light_visible_from_sectors(PT))
//						{
//							RImplementation.Lights.add_light(L);
//						}
//#endif
//					}
//					continue;
//				}

				if(!(spatial->spatial.type & STYPE_RENDERABLE) && !(spatial->spatial.type & STYPE_PARTICLE) && !(spatial->spatial.type & STYPE_RENDERABLESHADOW))
					continue;
				if (!is_sector_visible(sector))
					continue;

				for (CFrustum& frustum : m_sector_frustums.find(sector)->val.first)
				{
					if (dbg)
					{
						++dbg->dynamic_frustum_tests;
						if (opt_bucket)
							++dbg->dynamic_frustum_tests_opt;
						else
							++dbg->dynamic_frustum_tests_noopt;
					}

					if (frustum.testSphere_dirty(spatial->spatial.sphere.P, spatial->spatial.sphere.R))
					{
						if (dbg)
						{
							++dbg->dynamic_frustum_hits;
							if (opt_bucket)
								++dbg->dynamic_frustum_hits_opt;
							else
								++dbg->dynamic_frustum_hits_noopt;
						}

						// renderable
						IRenderable* renderable = spatial->dcast_Renderable();
						if (0 == renderable) break;

						if (O && O->dcast_Renderable() == renderable) break;

						// Rendering
#if	RENDER==R_R1
						if (i_mask[CDSGraphManager::fl_normal] && o_it == uID_LTRACK && renderable->renderable_ROS())
						{
							// track lighting environment
							if(CROS_impl* T = (CROS_impl*)renderable->renderable_ROS())
								T->update(renderable);
						}
#endif
						const bool bind = !(spatial->spatial.type & STYPE_PARTICLE) || renderable->renderable.bus_values || (renderable->renderable.bus_mask & bus_live_bits)
							|| (ShaderBus::tint_lane && ShaderBus::tint_lane->bound_forced);
						if (i_mask[CDSGraphManager::fl_normal] && bind)
							set_Object(renderable);

						renderable->renderable_Render(dcast_IPortalTraverser());
						if (dbg)
						{
							++dbg->dynamic_rendered;
							if (opt_bucket)
								++dbg->dynamic_rendered_opt;
							else
								++dbg->dynamic_rendered_noopt;
						}

						if (i_mask[CDSGraphManager::fl_normal] && bind)
							set_Object();
						break;
					}
				}
			}
#if defined(USE_DX10) || defined(USE_DX11)
			// tagged objects the frame drew nowhere join the forward mask draw, in the main capture
			if (i_mask[CDSGraphManager::fl_normal] && bus_hidden_bits)
				r_dsgraph_add_bus_hidden();
#endif
		}
	}
}

void CDSGraphManager::r_dsgraph_capture(bool lights, bool dynamic, CObject* O)
{
	PROF_EVENT("r_dsgraph_capture", PROF_CAT(Visibility))
	r_dsgraph_capture_static();

	if(lights)
		r_dsgraph_capture_lights();

	if (dynamic)
		r_dsgraph_capture_dynamic(O);
}

void CDSGraphManager::r_dsgraph_render_ui_3d()
{
    const Fmatrix saved_world = RCache.get_xform_world();
    const Fmatrix saved_view = RCache.get_xform_view();
    const Fmatrix saved_project = RCache.get_xform_project();
    const Fmatrix saved_full = Device.mFullTransform;
    Device.mFullTransform = Device.mFullTransform3DIcons;
    RCache.set_xform_view(Device.mView);
    RCache.set_xform_project(Device.mProject3DIcons);
    auto render_icons = [&](auto& graph, bool material_shader = false)
    {
        std::sort(graph.begin(), graph.end());
        for (auto& item : graph)
        {
            dxRender_Visual* visual = item.pVisual;
            VERIFY(visual && visual->shader._get());
            if (material_shader)
            {
                // DX11 sorted icons use main's selected mesh material and distance-based LOD.
                RCache.set_Element(item.pSE);
                RCache.set_xform_world(*item.pMatrix);
                RImplementation.apply_object(item.pObject);
                RImplementation.apply_lmaterial();
                visual->Render(calcLOD(item.sortKey, visual->vis.sphere.R));
                continue;
            }
            R_ASSERT(visual->skinning >= -1 && visual->skinning <= 4);
            RCache.set_Shader(RImplementation.Target->s_ui_icons[visual->skinning + 1]);
            RCache.set_Textures(visual->shader->E[0]->passes[0]->T);
            RCache.set_xform_world(*item.pMatrix);
#if RENDER == R_R4
            RImplementation.apply_object(nullptr);
            RImplementation.apply_lmaterial();
#endif
            visual->Render(0.f);
        }
        graph.clear();
    };
    render_icons(RGraph.mapUI3D);
#if RENDER != R_R1
    render_icons(RGraph.mapUI3DEmissive);
#endif
#if RENDER == R_R4
    render_icons(RGraph.mapUI3DSorted, true);
#else
    render_icons(RGraph.mapUI3DSorted);
#endif
    owned_transforms.clear();
    Device.mFullTransform = saved_full;
    RCache.set_xform_world(saved_world);
    RCache.set_xform_view(saved_view);
    RCache.set_xform_project(saved_project);
}

void CDSGraphManager::r_dsgraph_render_ui()
{
	// Capture may run on workers; UI drawing touches RCache and runs here on the render thread.
	for (IRenderable* object : renderable_ui)
		object->renderable_RenderUI();
	renderable_ui.clear();
}

template void CDSGraphManager::r_dsgraph_render_graph<false>(RenderQueueArray&, u32, bool, bool);
#if defined(USE_VK)
template void CDSGraphManager::r_dsgraph_render_graph<false, CDSGraphManager::StaticSubset::PlainDepth>(RenderQueueArray&, u32, bool, bool);
template void CDSGraphManager::r_dsgraph_render_graph<false, CDSGraphManager::StaticSubset::Other>(RenderQueueArray&, u32, bool, bool);
#endif
#if defined(USE_DX10) || defined(USE_DX11)
template void CDSGraphManager::r_dsgraph_render_graph<true>(RenderQueueArray&, u32, bool, bool);
#endif
