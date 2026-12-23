#include "stdafx.h"
#include "RenderDimensions.h"
#include "../../xrEngine/xr_object.h"
#include "FBasicVisual.h"
#include "SkeletonCustom.h"
#include "vkCore.h"
#if defined(USE_VK)
#include "vkExternal.h"
namespace xrvk
{
// declared here, not in vkExternal.h (T-0096): vkDXGI.cpp, the GPU had room over the last windows of presents
bool gpu_headroom();
// vkDXGI.cpp (T-0098): the largest device-local heap stays under share of its budget with bytes more
bool vram_room(uint64_t bytes, double share);
// vkContext.cpp: copy_image_regions with only the depth aspect of depth-stencil images
void copy_depth_regions(ID3D11DeviceContext* context, const ImageRegionCopy* copies, uint32_t count);
}
#endif
#include <chrono>
#include <mutex>
#include "../../xrEngine/IGame_Level.h"
#include "../../xrEngine/Fmesh.h"
#include "ab_select.h"

extern int ps_r2_shadow_omnipart_vischeck;

// XR_LIGHT_STATS=1: where the local lights' main-thread time goes (shadow map capture and submission vs accumulation),
// to choose between caching static shadow depth and skipping work for lights without dynamic casters.
// Render thread only (render_lights runs inside RenderScene). Logs per-frame averages every 600 frames.
namespace light_stats
{
static const bool on = [] { const char* v = getenv("XR_LIGHT_STATS"); return v && *v && *v != '0'; }();
enum t { cap_static, cap_dynamic, smap_static, smap_dynamic, smap_grass, smap_forward, accum, t_count };
static double ms[t_count];
static u64 shadowed, retraverse, decor, smap_lights, static_draws, dynamic_draws, dyn_empty, accum_lights;
static u32 frames, last_frame = u32(-1);
static double now() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
struct timer
{
	t id; double t0; u32 calls0; u64* draws;
	timer(t i, u64* d = nullptr) : id(i), t0(on ? now() : 0), calls0(RCache.stat.calls), draws(d) {}
	~timer() { if (on) { ms[id] += now() - t0; if (draws) *draws += RCache.stat.calls - calls0; } }
};
static void frame()
{
	if (Device.dwFrame == last_frame) return;
	last_frame = Device.dwFrame;
	if (++frames < 600) return;
	const double n = frames;
	Msg("* light stats: shadowed %.1f (re-traversing %.1f, decor %.1f, with casters %.1f, no dynamic %.1f), accum %.1f | "
		"ms capture static %.3f dynamic %.3f | smap static %.3f (%.0f draws) dynamic %.3f (%.0f draws) grass %.3f "
		"forward %.3f | accum %.3f", shadowed / n, retraverse / n, decor / n, smap_lights / n, dyn_empty / n,
		accum_lights / n, ms[cap_static] / n, ms[cap_dynamic] / n, ms[smap_static] / n, static_draws / n,
		ms[smap_dynamic] / n, dynamic_draws / n, ms[smap_grass] / n, ms[smap_forward] / n, ms[accum] / n);
	frames = 0;
	for (double& v : ms) v = 0;
	shadowed = retraverse = decor = smap_lights = static_draws = dynamic_draws = dyn_empty = accum_lights = 0;
}
}

// XR_LIGHT_SMAP_CACHE=1 (Vulkan renderer only, off by default): a static local light draws the same static casters into
// its shadow map every frame (T-0085, Bar: 2067 of the frame's draws, 1.38 ms). Once its static set is settled (no
// re-traversal this frame) we keep only the depth of its plain static casters. While the light's view and projection,
// smap size and static set stay the same, later frames copy that depth back into the slot. The remaining statics,
// dynamic casters and grass draw on top every frame.
// Copies back are batched per atlas round (T-0090): right after the round's clear and before any of its lights is
// drawn, every hit of the round is copied with xrvk::copy_depth_regions, one transfer barrier pair outside the
// rendering scopes. One CopySubresourceRegion per hit (T-0086) broke the smap scope and paid a barrier pair each time
// (+0.25 ms GPU on Bar). Every key input is final by the clear: view/project (light::xform_calc, export_), size
// (optimize_smap_size, vis phase), slot (pool loop), and whether the static set is captured again (m_moving_frames).
// Stores stay per light, between the plain and other static draws. R4 phase_smap_spot has no colour attachment
// (rt_smap_surf is null), so even tree blend state has no effect. Vulkan resolves attachment SRVs to null. With
// no stencil dependency and LESSEQUAL, the result is the minimum depth of surviving fragments, including alpha tests.
// Only MT_NORMAL with VS "shadow_direct_base" (static level geometry: uber_shadow, flat, vanilla terrain; T-0098: a
// whitelist, so shadow_direct_terrain, model, tree and any other or mod VS that may displace or animate vertices draws
// every frame), PS "dumb" and no tessellation or geometry shader qualifies. Progressive LOD, wind, texture alpha and
// displacement can change without the light moving. A mod that rewrites shadow_direct_base.vs itself is not detected.
// Decorative lights, HUD lights, lights with an ignore object (attached to an owner), translucent static sets and the
// scope view (coarse shading and different smap sizes) keep the full draw.
// An entry goes on re-traversal (light moved or reset), light destruction, level change, target reset (vid_restart,
// resize: CRender::reset_begin) and LRU eviction over XR_LIGHT_SMAP_CACHE_MB (default 64, counted in the copies' real
// device memory plus textures released in the last kFreeFrames frames, whose deferred free may still be pending).
// T-0098: no texture is created while the VRAM heap would go over 85% of its budget (xrvk::vram_room): a failed
// Vulkan allocation is fatal (XRVK_CHECK), so the budget is checked before, not the result after.
// A light whose key changes every frame (slow rotation, a carried torch) misses kMissStreak times in a row without a
// hit: it stores nothing for kBlockMs, its texture goes, and it draws as before.
// With XR_VK_AB only variant B windows use the copies (A draws as before; invalidation runs in both).
// Render thread, except forget() (light deletion, any thread, e.g. a script's set_shadow(false) deleting omni faces):
// every entry access holds the lock for its whole use, no entry pointer outlives it, and the texture of a forgotten
// light is released later by the render thread (begin), after any copy that named it was recorded. forget() also drops
// the light from round_hits, so a new light at a freed address cannot take a hit it never had (T-0098). The cache never
// dereferences a light it did not get from the renderer's own lists this frame. The renderer's race itself (set_shadow
// (false) deleting omni faces while LP.v_shadowed still holds them) is pre-existing and not changed here; a cheap fix
// would be to queue the faces in set_shadow and delete them at the start of the next render_lights on the render thread.
// Adaptive (T-0096): the copies cost GPU time (Bar: +0.40 ms GPU for -0.89 ms CPU), so XR_LIGHT_SMAP_CACHE=1 uses
// them only in frames where the GPU has room (xrvk::gpu_headroom, vkDXGI.cpp: GPU busy share of the present interval
// and the CPU's waits for a frame slot over 30-present windows, with hysteresis), decided once per frame in begin().
// While off, nothing is fetched or stored and every caster draws as before; entries stay (invalidation still runs),
// so turning on again costs no re-store of unchanged lights. XR_LIGHT_SMAP_CACHE=2 uses them always (measurements).
// Copies move the depth aspect only: phase_smap_spot clears depth only and disables stencil, classify() rejects
// stencil states, and the accumulation samples depth, so the atlas stencil is never meaningful here.
namespace light_smap_cache
{
#if defined(USE_VK)
// 0 off, 1 adaptive (default: only while the GPU has room, measured T-0096/T-0098), 2 always
static const int mode = [] {
	const char* v = getenv("XR_LIGHT_SMAP_CACHE");
	if (!v || !*v)
		return 1;
	return *v == '0' ? 0 : (atoi(v) == 2 ? 2 : 1);
}();
static const bool on = mode != 0;
static bool gate = false; // render thread: this frame uses the copies (begin)

struct Entry
{
	ref_rt depth; // plain static depth at (0, 0)..(size, size), the texture may be larger
	u64 bytes = 0;
	bool valid = false; // depth holds the map of the key below
	bool checked = false; // classified this static set
	bool uncacheable = false; // this static set cannot be kept; both reset by a re-traversal
	u32 miss_streak = 0; // stores since the last hit (a re-traversal does not reset it)
	u32 blocked_until = 0; // Device.dwTimeGlobal: no store before it (the key kept changing)
	u32 size = 0;
	Fmatrix view{}, project{};
	Fvector position{}, direction{};
	float range = 0, cone = 0;
	u32 last_used = 0;
};

static std::mutex lock;
static xr_map<light*, Entry> entries;
static xr_vector<ref_rt> orphans; // textures of forgotten lights: released by begin() on the render thread
static xr_vector<light*> round_hits; // lights of the current atlas round whose static depth was copied (under lock)
// textures released recently: their device memory is freed only after their last submission, so it still counts
struct PendingFree
{
	u32 frame;
	u64 bytes;
};
static xr_vector<PendingFree> pending_frees;
static constexpr u32 kFreeFrames = 8; // frames a released texture keeps counting (frames in flight and more)
static constexpr u32 kMissStreak = 8; // stores in a row without a hit: the light's key keeps changing
static constexpr u32 kBlockMs = 10000; // then no store for this long
static constexpr double kVramShare = 0.85; // no new texture over this share of the VRAM heap's budget
static constexpr u32 kGateOffMs = 10000; // the gate off this long: the textures go (nothing fetches or stores them)
static u64 bytes_total = 0, pending_bytes = 0, hits = 0, misses = 0, blocked = 0;
static u32 frames = 0, gate_frames = 0, last_frame = u32(-1), name_seq = 0;
static const void* atlas = nullptr; // the atlas surface the entries were made for
static const void* level = nullptr;
static u32 gate_off_since = 0; // Device.dwTimeGlobal of the first frame of the current gate-off run
static bool gate_off_run = false, gate_off_released = false; // in a gate-off run; its textures already released
static u64 off_released_bytes = 0; // released by gate-off runs since the last log line

static bool ab_mode()
{
	static const bool ab = getenv("XR_VK_AB") != nullptr;
	return ab;
}

// the copies are used (fetched and stored) in this view: frames with the gate on, main view only, variant B under
// XR_VK_AB
static bool active()
{
	if (!gate)
		return false;
	if (xrvk::ab_old_path("light_cache"))
		return false;
	return !Device.m_SecondViewport.IsSVPFrame() && !Device.m_SecondViewport.inPass;
}

static u64 cap_bytes()
{
	static const u64 cap = [] {
		const char* v = getenv("XR_LIGHT_SMAP_CACHE_MB");
		const int mb = v && *v ? atoi(v) : 64;
		return u64(mb > 0 ? mb : 64) << 20;
	}();
	return cap;
}

// under lock: bytes whose texture was just released keep counting for kFreeFrames frames
static void pending_free(u64 bytes)
{
	if (!bytes)
		return;
	pending_frees.push_back({Device.dwFrame, bytes});
	pending_bytes += bytes;
}

static void release(Entry& e)
{
	if (e.depth)
		pending_free(e.bytes);
	e.depth.destroy();
	bytes_total -= e.bytes;
	e.bytes = 0;
	e.valid = false;
}

static void release_all()
{
	for (auto& it : entries)
		release(it.second);
	entries.clear();
	orphans.clear();
	bytes_total = 0;
}

// once per render_lights: forgotten lights' textures go; a new atlas (targets made again) or level drops everything;
// the log every 600 frames
static void begin(CRenderTarget* T)
{
	std::lock_guard<std::mutex> g(lock);
	orphans.clear();
	if (!pending_frees.empty())
	{
		const auto aged = std::remove_if(pending_frees.begin(), pending_frees.end(), [](const PendingFree& p) {
			if (Device.dwFrame - p.frame < kFreeFrames)
				return false;
			pending_bytes -= _min(p.bytes, pending_bytes);
			return true;
		});
		pending_frees.erase(aged, pending_frees.end());
		if (pending_frees.empty())
			pending_bytes = 0;
	}
	const void* surface = T && T->rt_smap_depth ? T->rt_smap_depth->pSurface : nullptr;
	if (surface != atlas || (const void*)g_pGameLevel != level)
	{
		release_all();
		atlas = surface;
		level = g_pGameLevel;
	}
	if (Device.dwFrame == last_frame)
		return;
	last_frame = Device.dwFrame;
	gate = mode == 2 || xrvk::gpu_headroom(); // once per frame: the second viewport's render_lights follows it
	gate_frames += gate ? 1 : 0;
	if (gate)
		gate_off_run = gate_off_released = false;
	else if (!gate_off_run)
	{
		gate_off_run = true;
		gate_off_since = Device.dwTimeGlobal;
	}
	else if (!gate_off_released && Device.dwTimeGlobal - gate_off_since >= kGateOffMs)
	{
		// once per run: textures go (pending frees, as evictions), the entries' small bookkeeping stays; stores
		// need the gate (active()), so nothing is allocated again before it comes back
		gate_off_released = true;
		for (auto& it : entries)
		{
			if (!it.second.depth)
				continue;
			off_released_bytes += it.second.bytes;
			release(it.second);
		}
	}
	if (++frames < 600)
		return;
	u32 kept = 0;
	for (const auto& it : entries)
		kept += it.second.depth ? 1 : 0;
	string64 off = "";
	if (off_released_bytes)
		xr_sprintf(off, ", released %.1f MB after gate off", double(off_released_bytes) / (1024.0 * 1024.0));
	Msg("* light smap cache: hits %llu, misses %llu, blocked %llu, entries %u, MB %.1f (+%.1f pending free), on in "
		"%.1f%% of frames (%s)%s%s",
		(unsigned long long)hits, (unsigned long long)misses, (unsigned long long)blocked, kept,
		double(bytes_total) / (1024.0 * 1024.0), double(pending_bytes) / (1024.0 * 1024.0),
		100.0 * gate_frames / frames, mode == 2 ? "always" : "adaptive: while the GPU has room",
		ab_mode() ? " (XR_VK_AB: hits and misses of variant B windows only, A draws every caster)" : "", off);
	frames = gate_frames = 0;
	off_released_bytes = 0;
	hits = misses = blocked = 0;
}

// the static set was captured again: the copy and the caster check belong to the old one
static void invalidate(light* L)
{
	std::lock_guard<std::mutex> g(lock);
	auto it = entries.find(L);
	if (it == entries.end())
		return;
	it->second.valid = false;
	it->second.checked = false;
	it->second.uncacheable = false;
}

static bool same_key(const Entry& e, const light* L)
{
	return e.size == L->X.S.size && !memcmp(&e.range, &L->range, sizeof(float)) &&
		!memcmp(&e.cone, &L->cone, sizeof(float)) && !memcmp(&e.position, &L->position, sizeof(Fvector)) &&
		!memcmp(&e.direction, &L->direction, sizeof(Fvector)) && !memcmp(&e.view, &L->X.S.view, sizeof(Fmatrix)) &&
		!memcmp(&e.project, &L->X.S.project, sizeof(Fmatrix));
}

// what render_lights decides inside the round, known before it: the static set is not captured again this frame
// (m_moving_frames < 32 re-traverses), the light is not decorative, and it has no translucent static casters.
// HUD lights and lights with an ignore object (owner: carried or attached) move with their owner: never kept.
static bool eligible(light* L)
{
	if (L->m_moving_frames < 32u || L->flags.bHudMode || L->ignore_object)
		return false;
	for (int f = 0; f < 6; f++)
		if (L->decor_object[f] && !L->decor_object[f]->getDestroy())
			return false;
	const auto& graph = L->GMLight.RGraph;
	return graph.mapStaticPasses[1][0].empty() && graph.mapStaticSorted.Sorted.empty();
}

// a caster whose shadow depth depends on the light and its geometry only (see the comment above the namespace)
static bool plain_depth(const R_dsgraph::RenderPacket& p, const SPass& pass)
{
	const auto& item = p.item;
	const auto* v = item.pVisual;
	return v && !item.pObject && !item.b_hud_mode && v->Type == MT_NORMAL && !p.pGS && !p.pHS && !p.pDS &&
		p.pVS && pass.vs._get() == p.pVS && !xr_strcmp(*p.pVS->cName, "shadow_direct_base") && p.pPS && pass.ps &&
		pass.ps->ps == p.pPS && !xr_strcmp(*pass.ps->cName, "dumb");
}

// Static packets leave item.pSE null. Use the same shadow element and pass index as r_dsgraph_insert_static.
// A custom depth comparison or stencil dependency would make reordering unsafe, so keep the full draw in that case.
static bool classify(light* L)
{
	bool any_plain = false;
	auto& queues = L->GMLight.RGraph.mapStaticPasses[0];
	for (u32 i = 0; i < SHADER_PASSES_MAX; ++i)
		for (auto& p : queues[i])
		{
			const auto* v = p.item.pVisual;
			const auto* sh = v && v->shader ? v->shader->E[SE_R2_SHADOW]._get() : nullptr;
			if (!sh || i >= sh->passes.size() || !sh->passes[i])
				return false;
			const auto& pass = *sh->passes[i];
			if (!p.pState || !pass.state || pass.state->state != p.pState)
				return false;
			const auto& state = pass.state->state_code;
			// Without an explicit stencil setup the DX11 state defaults to ALWAYS / KEEP.
			if (!state.get_RS(D3DRS_ZENABLE, TRUE) || state.get_RS(D3DRS_ZFUNC, 0) != D3DCMP_LESSEQUAL ||
				state.get_RS(D3DRS_STENCILENABLE, FALSE))
				return false;
			p.item.smap_plain = state.get_RS(D3DRS_ZWRITEENABLE, FALSE) && plain_depth(p, pass);
			any_plain |= p.item.smap_plain;
		}
	return any_plain;
}

// device memory per texel of the atlas format, measured on the atlas (D24S8 may be stored as D32S8: 8 bytes)
static u64 texel_bytes(const ref_rt& slot)
{
	const u64 total = xrvk::image_memory_bytes(slot->pSurface);
	const u64 texels = u64(slot->dwWidth) * slot->dwHeight;
	const u64 b = total && texels ? total / texels : 8;
	return b ? b : 1;
}

// drops textures of entries not used this frame, least recently used first, until need fits under the cap; evicts
// nothing when even all of them would not make room. Released textures count until their free has surely run
// (pending_bytes, kFreeFrames): an eviction makes room only for a later frame, so this frame's store is skipped then
// and the light draws in full; the next miss after the pending bytes age out stores.
static bool make_room(u64 need, const Entry* self)
{
	const u64 cap = cap_bytes();
	if (need > cap)
		return false;
	if (bytes_total + pending_bytes + need <= cap)
		return true;
	if (bytes_total + need <= cap)
		return false; // only pending frees are in the way: wait for them, evict nothing
	u64 reclaimable = 0;
	for (const auto& it : entries)
	{
		const Entry& c = it.second;
		if (&c != self && c.depth && c.last_used != Device.dwFrame)
			reclaimable += c.bytes;
	}
	if (bytes_total - _min(reclaimable, bytes_total) + need > cap)
		return false;
	while (bytes_total + need > cap)
	{
		Entry* lru = nullptr;
		for (auto& it : entries)
		{
			Entry& c = it.second;
			if (&c != self && c.depth && c.last_used != Device.dwFrame && (!lru || c.last_used < lru->last_used))
				lru = &c;
		}
		if (!lru)
			return false;
		release(*lru);
	}
	return false; // the evicted bytes are pending frees now: room from a later frame on
}

// after the round's atlas clear (phase_smap_spot_clear), before any light of the round is drawn: the kept depth of
// every hit of the round into its slot, in one batch. source: LP.v_shadowed, the round is its tail of one smap_ID.
// Only visible lights are there (the vis phase dropped the rest), each copy is its slot's size, and an entry exists only
// for a light with plain static casters, so every copied light is drawn this round.
static void fetch_round(const xr_vector<light*>& source, CRenderTarget* T)
{
	std::lock_guard<std::mutex> g(lock);
	round_hits.clear();
	if (source.empty() || !T || !T->rt_smap_depth || !active())
		return;
	static xr_vector<xrvk::ImageRegionCopy> copies;
	copies.clear();
	ID3DTexture2D* const surface = T->rt_smap_depth->pSurface;
	if (!atlas || !surface || (const void*)surface != atlas)
		return;
	const u16 sid = source.back()->vis.smap_ID;
	for (auto it = source.rbegin(); it != source.rend() && (*it)->vis.smap_ID == sid; ++it)
	{
		light* L = *it;
		if (!eligible(L))
			continue;
		const auto found = entries.find(L);
		if (found == entries.end())
			continue;
		Entry& e = found->second;
		e.last_used = Device.dwFrame;
		const u32 size = L->X.S.size;
		if (e.uncacheable || !e.valid || !e.depth || !e.depth->pSurface || e.depth->dwWidth < size ||
			e.depth->dwHeight < size || !same_key(e, L))
			continue;
		xrvk::ImageRegionCopy c;
		c.dst = surface;
		c.dst_x = L->X.S.posX;
		c.dst_y = L->X.S.posY;
		c.src = e.depth->pSurface;
		c.src_x = 0;
		c.src_y = 0;
		c.width = size;
		c.height = size;
		copies.push_back(c);
		round_hits.push_back(L);
		e.miss_streak = 0;
	}
	if (copies.empty())
		return;
	xrvk::copy_depth_regions(HW.pContext, copies.data(), u32(copies.size()));
	hits += copies.size();
}

// On the first eligible miss after capture, mark both subsets in the retained queues. No entry is held across draws.
static bool prepare_store(light* L, CRenderTarget* T)
{
	std::lock_guard<std::mutex> g(lock);
	const ref_rt& slot = T->rt_smap_depth;
	if (!atlas || !slot || !slot->pSurface || (const void*)slot->pSurface != atlas)
		return false;
	Entry& e = entries[L];
	e.last_used = Device.dwFrame;
	if (!e.checked)
	{
		e.checked = true;
		e.uncacheable = !classify(L);
		if (e.uncacheable)
			release(e);
	}
	if (e.uncacheable)
		return false;
	// the key kept changing (kMissStreak stores without a hit in between): no store until kBlockMs pass
	if (e.blocked_until)
	{
		if (int(e.blocked_until - Device.dwTimeGlobal) > 0)
		{
			++blocked;
			return false;
		}
		e.blocked_until = 0;
	}
	if (++e.miss_streak > kMissStreak)
	{
		e.miss_streak = 0;
		e.blocked_until = _max(Device.dwTimeGlobal + kBlockMs, 1u);
		release(e);
		++blocked;
		return false;
	}
	++misses;
	e.valid = false;
	return true;
}

// Only the plain casters have drawn into the slot. Allocation failure still leaves their depth in the atlas.
static void store(light* L, CRenderTarget* T)
{
	std::lock_guard<std::mutex> g(lock);
	const ref_rt& slot = T->rt_smap_depth;
	auto it = entries.find(L);
	if (it == entries.end() || !atlas || !slot || (const void*)slot->pSurface != atlas)
		return;
	Entry& e = it->second;
	const u32 size = L->X.S.size;
	if (!e.depth || e.depth->dwWidth < size || e.depth->dwHeight < size || e.depth->fmt != slot->fmt)
	{
		release(e);
		// rounded up so small size changes (optimize_smap_size follows the camera) reuse the texture
		const u32 alloc = _min((size + 255u) & ~255u, slot->dwWidth);
		const u64 need = u64(alloc) * alloc * texel_bytes(slot);
		// a failed Vulkan allocation would be fatal: check the heap's budget first (usage includes pending frees)
		if (alloc < size || !make_room(need, &e) || !xrvk::vram_room(need, kVramShare))
		{
			e.miss_streak -= e.miss_streak ? 1 : 0; // no room is not a changing key
			return;
		}
		string64 name;
		xr_sprintf(name, "$user$light_smap_cache_%u", name_seq++);
		e.depth.create(name, alloc, alloc, slot->fmt);
		if (!e.depth || !e.depth->pSurface)
		{
			e.depth.destroy();
			return;
		}
		const u64 real = xrvk::image_memory_bytes(e.depth->pSurface);
		e.bytes = real ? real : need;
		bytes_total += e.bytes;
	}
	xrvk::ImageRegionCopy c; // the slot's depth only, as fetch_round copies it back
	c.dst = e.depth->pSurface;
	c.src = slot->pSurface;
	c.src_x = L->X.S.posX;
	c.src_y = L->X.S.posY;
	c.width = size;
	c.height = size;
	xrvk::copy_depth_regions(HW.pContext, &c, 1);
	e.valid = true;
	e.size = size;
	e.view = L->X.S.view;
	e.project = L->X.S.project;
	e.position = L->position;
	e.direction = L->direction;
	e.range = L->range;
	e.cone = L->cone;
}

static bool render_cached(light* L, CRenderTarget* T, bool can_store)
{
	using Subset = CDSGraphManager::StaticSubset;
	// A hit already has its plain depth, even if dynamic capture added forward shadows this frame.
	bool hit;
	{
		std::lock_guard<std::mutex> g(lock); // forget() may drop a deleted light from round_hits
		hit = std::find(round_hits.begin(), round_hits.end(), L) != round_hits.end();
	}
	if (!hit)
	{
		if (!can_store || !active() || !prepare_store(L, T))
			return false;
		L->GMLight.r_dsgraph_render_static<Subset::PlainDepth>(0, false);
		store(L, T);
	}
	L->GMLight.r_dsgraph_render_static<Subset::Other>(0, false);
	return true;
}
#else
// D3D11 copies depth only as whole subresources: no cache outside the Vulkan renderer
static constexpr bool on = false;
inline void begin(CRenderTarget*) {}
inline void invalidate(light*) {}
inline void fetch_round(const xr_vector<light*>&, CRenderTarget*) {}
inline bool render_cached(light*, CRenderTarget*, bool) { return false; }
#endif
}

#if defined(USE_VK)
// light::~light (any thread): the entry of a destroyed light goes (a new light may get its address); its texture is
// released by the render thread, which may have recorded a copy from it this frame
void light_smap_cache_forget(light* L)
{
	if (!light_smap_cache::on)
		return;
	std::lock_guard<std::mutex> g(light_smap_cache::lock);
	auto it = light_smap_cache::entries.find(L);
	if (it == light_smap_cache::entries.end())
		return;
	light_smap_cache::Entry& e = it->second;
	if (e.depth)
	{
		light_smap_cache::orphans.push_back(e.depth);
		light_smap_cache::pending_free(e.bytes); // freed after begin() drops the orphan and its last submission
	}
	light_smap_cache::bytes_total -= e.bytes;
	light_smap_cache::entries.erase(it);
	auto& rh = light_smap_cache::round_hits;
	rh.erase(std::remove(rh.begin(), rh.end(), L), rh.end());
}

// CRender::reset_begin / destroy: the copies go with the render targets
void light_smap_cache_release()
{
	if (!light_smap_cache::on)
		return;
	std::lock_guard<std::mutex> g(light_smap_cache::lock);
	light_smap_cache::release_all();
	light_smap_cache::atlas = nullptr;
}
#endif
bool check_grass_shadow(light* L, CFrustum VB)
{
	// Grass shadows are allowed?
	// x is the number of sun cascades with grass; r2_lights_details is the switch for local lights (as Modded Exes)
	if (ps_ssfx_grass_shadows.x < 1 || !psDeviceFlags2.test(rsGrassShadow) || !ps_r2_ls_flags.test(R2FLAG_LIGHTS_DETAILS))
		return false;

	// Inside the range?
	if (L->vis.distance > ps_ssfx_grass_shadows.z)
		return false;

	// Is in view? L->vis.visible?
	u32 mask = 0xff;
	if (!VB.testSphere(L->position, L->range * 0.6f, mask))
		return false;

	return true;
}

#if defined(USE_DX11)
// xrRenderPC_R4/r4_rendertarget_xrn_passes.cpp: beam of a lamp in dust and mist (realistic shader set)
void xrn_air_lamp(CRenderTarget& T, const light& L);
bool xrn_own_beams(CRenderTarget& T);
#endif

void CRender::render_lights(light_Package& LP)
{
	if (light_stats::on)
		light_stats::frame();
	if (light_smap_cache::on)
		light_smap_cache::begin(Target);
	stats.ls_shadowed_in += (u32)LP.v_shadowed.size();
	stats.ls_unshadowed_point_in += (u32)LP.v_point.size();
	stats.ls_unshadowed_spot_in += (u32)LP.v_spot.size();
	stats.ls_shadowed_peak_in = _max(stats.ls_shadowed_peak_in, (u32)LP.v_shadowed.size());
	//////////////////////////////////////////////////////////////////////////

	{
#if defined(USE_DX10) || defined(USE_DX11)
		PIX_EVENT(SHADOWED_LIGHTS);
#endif
		{
#if defined(USE_DX10) || defined(USE_DX11)
			PIX_EVENT(PHASE_VIS_UPDATE);
#endif
			xr_vector<light*>& source = LP.v_shadowed;
			source.erase(std::remove_if(source.begin(), source.end(), [](light* L)
			{
				if(L->m_parent)
				{
					if (ps_r2_shadow_omnipart_vischeck)
					{
						L->vis_update();
					}
					else if(L->m_parent->omnipart[0] == L)
					{
						L->m_parent->vis_update();
						for (int f = 0; f < 6; f++)
						{
							L->m_parent->omnipart[f]->vis.pending = L->m_parent->vis.pending;
							L->m_parent->omnipart[f]->vis.visible = L->m_parent->vis.visible;
						}
					}
				}
				else
					L->vis_update();
				if (!L->vis.visible)
				{
					RImplementation.stats.ls_shadowed_invisible_skipped++;
					return true;
				}

				L->optimize_smap_size();

				return false;
			}), source.end());
			stats.ls_shadowed_after_vis += (u32)source.size();
			stats.ls_shadowed_peak_after_vis = _max(stats.ls_shadowed_peak_after_vis, (u32)source.size());
		}

		{
#if defined(USE_DX10) || defined(USE_DX11)
			PIX_EVENT(PHASE_CALC_POOLS);
#endif
			xr_vector<light*>& source = LP.v_shadowed;
			static xr_vector<light*> refactored;
			refactored.clear();
			u32 total = (u32)source.size();

			for (u16 smap_ID = 0; refactored.size() != total; smap_ID++)
			{
				LP_smap_pool.initialize(o.smapsize);
				std::sort(source.begin(), source.end(), [](light* _1, light* _2) {return _1->X.S.size > _2->X.S.size; });
				source.erase(std::remove_if(source.begin(), source.end(), [smap_ID](light* L)
				{
					SMAP_Rect R;
					if (RImplementation.LP_smap_pool.push(R, L->X.S.size))
					{
						L->X.S.posX = R.min.x;
						L->X.S.posY = R.min.y;
						L->vis.smap_ID = smap_ID;
						refactored.push_back(L);
						return true;
					}
					return false;
				}), source.end());
			}

			std::reverse(refactored.begin(), refactored.end());
			LP.v_shadowed = refactored;
		}

		//////////////////////////////////////////////////////////////////////////
		// sort lights by importance???
		// while (has_any_lights_that_cast_shadows) {
		//		if (has_point_shadowed)		->	generate point shadowmap
		//		if (has_spot_shadowed)		->	generate spot shadowmap
		//		switch-to-accumulator
		//		if (has_point_unshadowed)	-> 	accum point unshadowed
		//		if (has_spot_unshadowed)	-> 	accum spot unshadowed
		//		if (was_point_shadowed)		->	accum point shadowed
		//		if (was_spot_shadowed)		->	accum spot shadowed
		//	}
		//	if (left_some_lights_that_doesn't cast shadows)
		//		accumulate them
		while (!LP.v_shadowed.empty())
		{
			// if (has_spot_shadowed)
			static xr_vector<light*> L_spot_s;
			{
				xrvk::GpuPassScope gpu_pass("smap"); // r__gpu_pass_stats: the spot/point shadow maps of one atlas
#if defined(USE_DX10) || defined(USE_DX11)
				PIX_EVENT(GENERATE_SHMAPS);
#endif
				// generate spot shadowmap
				Target->phase_smap_spot_clear();
				if (light_smap_cache::on) // the round's cached static depth, copied back in one batch
					light_smap_cache::fetch_round(LP.v_shadowed, Target);
				xr_vector<light*>& source = LP.v_shadowed;
				light* L = source.back();
				u16			sid = L->vis.smap_ID;
				while (!source.empty())
				{
					if (source.empty())		break;
					L = source.back();
					if (L->vis.smap_ID != sid)	break;
					source.pop_back();
					// render
					phase = PHASE_SMAP;
#if defined(USE_DX10) || defined(USE_DX11)
					PIX_EVENT(RENDER_SHADOWS);
#endif
					bool decorative_light = false;
					bool retraversed = false; // the static set was captured again this frame (light_smap_cache)
					{
						if ((L->decor_object[0] && !L->decor_object[0]->getDestroy()) || (L->decor_object[1] && !L->decor_object[1]->getDestroy()) || (L->decor_object[2] && !L->decor_object[2]->getDestroy()) || (L->decor_object[3] && !L->decor_object[3]->getDestroy()) || (L->decor_object[4] && !L->decor_object[4]->getDestroy()) || (L->decor_object[5] && !L->decor_object[5]->getDestroy()))
						{
							for (int f = 0; f < 6; f++)
							{
								if (L->decor_object[f] && !L->decor_object[f]->getDestroy())
								{
									L->decor_object[f]->renderable_Render(&L->GMLight);
									decorative_light = true;
								}
							}
						}
						else
						{
							if (L->m_moving_frames<32u)
							{
								light_stats::timer lt(light_stats::cap_static);
								if (light_stats::on) light_stats::retraverse++;
								L->GMLight.RGraph.clear_static<false>();
								L->GMLight.traverse((CSector*)L->SpatialComponent->spatial.sector, L->X.S.frustum, L->position, L->X.S.combine);
								L->GMLight.r_dsgraph_capture_static();
								L->m_moving_frames++;
								retraversed = true;
								if (light_smap_cache::on)
									light_smap_cache::invalidate(L);
							}
							{
								light_stats::timer lt(light_stats::cap_dynamic);
								L->GMLight.r_dsgraph_capture_dynamic(L->ignore_object);
							}
							if (light_stats::on && !L->GMLight.RGraph.mapDynamicPasses[0][0].size() &&
								!L->GMLight.RGraph.mapDynamicPasses[1][0].size() && !L->GMLight.RGraph.mapDynamicSorted.Sorted.size())
								light_stats::dyn_empty++;
						}
					}
					if (light_stats::on)
					{
						light_stats::shadowed++;
						light_stats::decor += decorative_light;
					}

					bool bDeffered_Shadows = L->GMLight.RGraph.mapStaticPasses[0][0].size() || L->GMLight.RGraph.mapDynamicPasses[0][0].size();
					bool bForward_Shadows = L->GMLight.RGraph.mapStaticPasses[1][0].size() || L->GMLight.RGraph.mapDynamicPasses[1][0].size() || L->GMLight.RGraph.mapStaticSorted.Sorted.size() || L->GMLight.RGraph.mapDynamicSorted.Sorted.size();
					if (bDeffered_Shadows || bForward_Shadows)
					{
						L_spot_s.push_back(L);
						Target->phase_smap_spot(L);
						RCache.set_xform_world(Fidentity);
						RCache.set_xform_view(L->X.S.view);
						RCache.set_xform_project(L->X.S.project);
						if (light_stats::on) light_stats::smap_lights++;
						{
							light_stats::timer lt(light_stats::smap_static, &light_stats::static_draws);
							const bool can_store = !retraversed && !decorative_light && !bForward_Shadows;
							if (!light_smap_cache::on || !light_smap_cache::render_cached(L, Target, can_store))
								L->GMLight.r_dsgraph_render_static(0, false);
						}
						{
							light_stats::timer lt(light_stats::smap_dynamic, &light_stats::dynamic_draws);
							L->GMLight.r_dsgraph_render_dynamic(0, true);
						}
						if (Details && Details->dtSlots && check_grass_shadow(L, ViewBase) && L->flags.bShadow && !decorative_light)
						{
							light_stats::timer lt(light_stats::smap_grass);
							Details->fade_distance = -1; // Use light position to calc "fade"
							Details->light_position.set(L->position);
							Details->hw_Render(L);
						}
					
						L->X.S.transluent = FALSE;
						if (bForward_Shadows)
						{
							light_stats::timer lt(light_stats::smap_forward);
							L->X.S.transluent = TRUE;
							Target->phase_smap_spot_tsh(L);
					
							L->GMLight.r_dsgraph_render_static(1, false);
							L->GMLight.r_dsgraph_render_dynamic(1, true);
					
							L->GMLight.r_dsgraph_render_sorted();			// strict-sorted geoms
						}
					}
					else if (L->flags.type == IRender_Light::OMNIPART || L->sss_is_playerlight
						|| (L->flags.bVolumetric && ps_r2_ls_flags.test(R2FLAG_VOLUMETRIC_LIGHTS)))
					{
						// Grass and HUD arms can still receive light from a cone with no shadow casters.
						L_spot_s.push_back(L);
					}
				}
			}
			//		if (was_spot_shadowed)		->	accum spot shadowed
			if (!L_spot_s.empty())
			{
				xrvk::GpuPassScope gpu_pass("accum");
				PROF_EVENT("ACCUM_SPOT", PROF_CAT(Rendering));
#if defined(USE_DX10) || defined(USE_DX11)
				PIX_EVENT(SPOT_LIGHTS_ACCUM_SH);
#endif
				stats.ls_shadowed_rendered += (u32)L_spot_s.size();
				light_stats::timer lt(light_stats::accum);
				if (light_stats::on) light_stats::accum_lights += L_spot_s.size();
				for (light* L : L_spot_s)
				{
					Target->accum_spot(L);
					render_indirect(L);
#if defined(USE_DX11)
					xrn_air_lamp(*Target, *L);
					const bool own_beams = xrn_own_beams(*Target);
#else
					const bool own_beams = false;
#endif
					if (L->flags.bVolumetric && !own_beams && RImplementation.o.advancedpp && ps_r2_ls_flags.is(R2FLAG_VOLUMETRIC_LIGHTS))
					{
						xrvk::GpuPassScope gpu_pass("volumetric");
#if defined(USE_DX10) || defined(USE_DX11)
						PIX_EVENT(ACCUM_VOLUMETRIC);
#endif
#ifdef USE_DX11
						float w = float(RenderScreenWidth());
						float h = float(RenderScreenHeight());

						if (RImplementation.o.ssfx_volumetric)
							Target->set_viewport_size(HW.pContext, w / RImplementation.o.volsize, h / RImplementation.o.volsize);
#endif

						if (ps_pfx_volumetric_mode == 1)
							Target->accum_volumetric_lv(L);
						else
							Target->accum_volumetric(L);

#ifdef USE_DX11
						// Restore resolution
						if (RImplementation.o.ssfx_volumetric)
							Target->set_viewport_size(HW.pContext, w, h);
#endif
					}
				}

				L_spot_s.clear();
			}
		}
	}

	{
		xrvk::GpuPassScope gpu_pass("accum"); // unshadowed point and spot lights
#if defined(USE_DX10) || defined(USE_DX11)
		PIX_EVENT(UNSHADOWED_LIGHTS);
#else
        PROF_EVENT("UNSHADOWED_LIGHTS");
#endif
		{
#if defined(USE_DX10) || defined(USE_DX11)
			PIX_EVENT(POINT_LIGHTS_ACCUM_UNSH);
#endif
			// Point lighting (unshadowed, if left)
			if (!LP.v_point.empty())
			{
				for (light* L : LP.v_point)
				{
					L->vis_update();
					if (!L->vis.visible)
						continue;

					Target->accum_point(L);
					++stats.ls_unshadowed_point_rendered;
					render_indirect(L);
				}
				LP.v_point.clear();
			}
		}
		{
#if defined(USE_DX10) || defined(USE_DX11)
			PIX_EVENT(SPOT_LIGHTS_ACCUM_UNSH);
#endif
			// Spot lighting (unshadowed, if left)
			if (!LP.v_spot.empty())
			{
				for (light* L : LP.v_spot)
				{
					L->vis_update();
					if (!L->vis.visible)
						continue;

					Target->accum_spot(L);
					++stats.ls_unshadowed_spot_rendered;
					render_indirect(L);
				}
				LP.v_spot.clear();
			}
		}
	}


}

void CRender::render_indirect(light* L)
{
	if (!ps_r2_ls_flags.test(R2FLAG_GI)) return;

	light LIGEN;
	LIGEN.set_type(IRender_Light::REFLECTED);
	LIGEN.set_shadow(false);
	LIGEN.set_cone(PI_DIV_2 * 2.f);

	xr_vector<light_indirect>& Lvec = L->indirect;
	if (Lvec.empty()) return;
	float LE = L->color.intensity();
	for (u32 it = 0; it < Lvec.size(); it++)
	{
		light_indirect& LI = Lvec[it];

		// energy and color
		float LIE = LE * LI.E;
		if (LIE < ps_r2_GI_clip) continue;
		Fvector T;
		T.set(L->color.r, L->color.g, L->color.b).mul(LI.E);
		LIGEN.set_color(T.x, T.y, T.z);

		// geometric
		Fvector L_up, L_right;
		L_up.set(0, 1, 0);
		if (_abs(L_up.dotproduct(LI.D)) > .99f) L_up.set(0, 0, 1);
		L_right.crossproduct(L_up, LI.D).normalize();
		LIGEN.SpatialComponent->spatial.sector = LI.S;
		LIGEN.set_position(LI.P);
		LIGEN.set_rotation(LI.D, L_right);

		// range
		// dist^2 / range^2 = A - has infinity number of solutions
		// approximate energy by linear fallof Emax / (1 + x) = Emin
		float Emax = LIE;
		float Emin = 1.f / 255.f;
		float x = (Emax - Emin) / Emin;
		if (x < 0.1f) continue;
		LIGEN.set_range(x);

		Target->accum_reflected(&LIGEN);
	}
}
