// The immediate context of the Vulkan backend: D3D11 state, draws and dispatches on shader objects with
// dynamic rendering and fully dynamic state, clears, copies.
//
// Synchronisation is deliberately coarse for now (performance track): a full memory barrier before every
// rendering scope begins (render targets changed; with XR_VK_SCOPE_SYNC only when a hazard crosses it), around
// transfers and around dispatches. Inside one rendering scope draws only write the attachments; an SRV of a
// current attachment is read as the null resource, which is what D3D11 does (binding a resource as output
// unbinds it as input).
#include "vkExternal.h"
#include "vkObjects.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

#include "vkFormat.h"
#include "../../Common/linux/dds_codec.h"

namespace xrvk
{
    namespace
    {
        enum Dirty : uint32_t
        {
            kViewport = 1,
            kRaster = 2,
            kDepth = 4,
            kBlend = 8,
            kTopology = 16,
            kVertexInput = 32,
            kSamples = 64,
            kShaders = 128, // a graphics stage's shader changed: look the program up again
            kShadingRate = 256,
            kAll = ~0u
        };

        template <class T>
        void set_ref(T *&slot, T *v)
        {
            if (slot == v)
                return;
            if (v)
                v->AddRef();
            if (slot)
                slot->Release();
            slot = v;
        }

        // ---- r__vk_part_draws (xrRender_console.cpp, opt-in, session-only) ----
        // Draws after which begin_rendering submits the recorded part: Context::kPartDraws (512) everywhere, except in
        // an XR_VK_AB variant B window with the switch at Context::kPartDrawsLarge (1024) and no competing experiment
        // on. Only the threshold of the existing cut changes: the cut stays between rendering scopes (no scope or query
        // slot open), and GetData, Flush, flush_and_wait, uploads (in front of the frame's command buffer in the same
        // submit), the timeline, frame slots, present and low latency keep their own paths.
        // Isolation: Core::ab_b also switches r__scope_scissor, r4_sun_parallel_cull, r__vrs and r__vk_color_clear_sync
        // (variant A forces them off), and the first two default to 1. While the probe registered by the console
        // (xrRender_console.cpp) names any of them as on, B keeps 512, so A and B never differ in more than this
        // threshold; such windows are logged as blocked.
        // Without XR_VK_AB nothing is counted or logged. With it, frame_stats (vkDXGI.cpp) ends every statistics
        // window with one "* vk part draws" line holding the exact automatic cuts of begin_rendering; the "automatic
        // cuts" of the "* vk stats" suffix (Core::flush at >= 512 draws) also counts a GetData/Flush flush landing past
        // 512 draws, which a 1024 window has more of.
        std::atomic<uint32_t> g_part_draws{Context::kPartDraws};
        std::atomic<bool> g_part_draws_switched{false}; // the switch changed during the current window
        // console probe: writes the competing XR_VK_AB experiments that are on (empty: none) and returns whether any is
        std::atomic<bool (*)(char *, size_t)> g_part_draws_competing{nullptr};

        // Written by begin_rendering and frame_stats; both hold the immediate context lock.
        struct PartCutWindow
        {
            uint32_t ended = 0;           // windows logged
            uint64_t cuts = 0, draws = 0; // automatic cuts; draws of the parts they submitted
            uint32_t min_draws = UINT32_MAX, max_draws = 0;
            uint32_t thresholds = 0; // bit 0: a cut at 512, bit 1: a cut at 1024
            uint64_t blocked = 0;    // threshold queries of variant B with 1024 set that kept 512 (competing experiment)
            char blockers[96] = "";  // the competing experiments of the last blocked query
            uint32_t limit = Context::kPartDraws; // the threshold part_cut_threshold returned last
        } g_part_cuts;

        bool part_draws_ab()
        {
            static const bool ab = getenv("XR_VK_AB") != nullptr;
            return ab;
        }

        // the automatic cut threshold of begin_rendering for the part being recorded
        uint32_t part_cut_threshold(const Core *c)
        {
            if (!part_draws_ab())
                return Context::kPartDraws;
            PartCutWindow &w = g_part_cuts;
            w.limit = Context::kPartDraws;
            if (c->ab_b && g_part_draws.load(std::memory_order_relaxed) == Context::kPartDrawsLarge)
            {
                // no probe registered (the console never set the switch): nothing can be checked, keep 512
                auto *competing = g_part_draws_competing.load(std::memory_order_relaxed);
                char names[sizeof(w.blockers)] = "console probe missing";
                if (competing && !competing(names, sizeof(names)))
                    w.limit = Context::kPartDrawsLarge;
                else
                {
                    ++w.blocked;
                    memcpy(w.blockers, names, sizeof(names));
                }
            }
            return w.limit;
        }

        // an automatic cut of begin_rendering submitting a part of `draws` draws (after part_cut_threshold)
        void part_cut_count(uint32_t draws)
        {
            if (!part_draws_ab())
                return;
            PartCutWindow &w = g_part_cuts;
            ++w.cuts;
            w.draws += draws;
            w.min_draws = std::min(w.min_draws, draws);
            w.max_draws = std::max(w.max_draws, draws);
            w.thresholds |= w.limit == Context::kPartDrawsLarge ? 2u : 1u;
        }

        // ---- r__vk_descriptor_skip (xrRender_console.cpp, opt-in, session-only) ----
        // A graphics push of the program already pushed in this command buffer (pushed_program) skips resolving its
        // sampler and sampled-image bindings whose stage slot is clean in Context::descriptor_dirty; the push already
        // holds them. Constant buffers (renamed by Map without a setter), storage and texel buffers, storage images,
        // compute, descriptor sets mode and the state trace keep the full resolution. Applied only in an XR_VK_AB
        // variant B window with the switch on, outside descriptor sets mode and with no competing experiment on
        // (the console probe; then the scope is counted as blocked). Decided per rendering scope in begin_rendering:
        // every draw follows one, and a submit, Present or record_external ends the scope.
        // Without XR_VK_AB nothing is counted or logged. With it, the first rendering scope after the variant flips
        // logs one "* vk descriptor skip" line for the window that ended (exact counts: every draw of a window
        // precedes the flip); a window without any rendering scope merges into its neighbours.
        std::atomic<bool> g_descriptor_skip{false};
        std::atomic<bool> g_descriptor_skip_switched{false}; // the switch changed during the current window
        // console probe: whether a competing XR_VK_AB experiment is on; names them when names is not null
        std::atomic<bool (*)(char *, size_t)> g_descriptor_skip_competing{nullptr};

        // Written by begin_rendering and push_descriptors; both hold the immediate context lock.
        struct DescriptorSkipWindow
        {
            uint32_t ended = 0;
            bool variant_b = false;      // the variant the counts below ran under
            uint64_t scopes = 0;         // rendering scopes
            uint64_t applied = 0;        // of those, with the skip on
            uint64_t blocked = 0;        // variant B scopes with the switch on that kept resolving (competing / sets)
            char blockers[96] = "";      // the reason of the last blocked scope
            uint64_t pushes = 0;         // graphics push_descriptors calls with bindings
            uint64_t same_program = 0;   // of those, of the program already pushed
            uint64_t eligible = 0;       // sampler and sampled-image bindings of same-program pushes
            uint64_t clean = 0;          // of those, with a clean slot (skippable)
            uint64_t skipped = 0;        // of those, not resolved
            uint64_t stale = 0;          // clean but resolved to something else than pushed (must stay 0)
            uint64_t resolved = 0;       // graphics bindings resolved (all types)
            uint64_t push_calls = 0, set_updates = 0, writes = 0; // graphics vkCmdPushDescriptorSetKHR, vkUpdateDescriptorSets, descriptors written
        } g_descriptor_skip_window;

        bool descriptor_skip_ab()
        {
            static const bool ab = getenv("XR_VK_AB") != nullptr;
            return ab;
        }

        void descriptor_skip_log(DescriptorSkipWindow &w)
        {
            const bool mixed = g_descriptor_skip_switched.exchange(false, std::memory_order_relaxed);
            const bool first = w.ended++ == 0;
            const Core *c = core();
            char blocked[160] = "0";
            if (w.blocked)
                snprintf(blocked, sizeof(blocked), "%llu (%s)", (unsigned long long)w.blocked, w.blockers);
            log("* vk descriptor skip: window %u, variant %s, r__vk_descriptor_skip %s%s%s | rendering scopes %llu, "
                "skip applied %llu, blocked %s | graphics pushes %llu, same program %llu | sampler/SRV bindings %llu, "
                "clean %llu, skipped %llu, stale (clean but changed, checked when not skipped) %llu | graphics bindings "
                "resolved %llu | push calls %llu, set updates %llu, descriptors written %llu",
                w.ended, w.variant_b ? "B" : "A",
                mixed ? "mixed (changed in the window)" : g_descriptor_skip.load(std::memory_order_relaxed) ? "1" : "0",
                c && c->descriptor_sets ? " (descriptor sets mode)" : "", first ? " (first window: includes startup)" : "",
                (unsigned long long)w.scopes, (unsigned long long)w.applied, blocked, (unsigned long long)w.pushes,
                (unsigned long long)w.same_program, (unsigned long long)w.eligible, (unsigned long long)w.clean,
                (unsigned long long)w.skipped, (unsigned long long)w.stale, (unsigned long long)w.resolved,
                (unsigned long long)w.push_calls, (unsigned long long)w.set_updates, (unsigned long long)w.writes);
            const uint32_t ended = w.ended;
            w = DescriptorSkipWindow{};
            w.ended = ended;
        }

        // begin_rendering: whether the rendering scope being begun skips clean bindings (false without XR_VK_AB)
        bool descriptor_skip_scope(const Core *c)
        {
            if (!descriptor_skip_ab())
                return false;
            DescriptorSkipWindow &w = g_descriptor_skip_window;
            if (c->ab_b != w.variant_b)
            {
                if (w.scopes)
                    descriptor_skip_log(w);
                w.variant_b = c->ab_b;
            }
            ++w.scopes;
            if (!c->ab_b || !g_descriptor_skip.load(std::memory_order_relaxed))
                return false;
            const char *reason = nullptr;
            char names[sizeof(w.blockers)];
            auto *competing = g_descriptor_skip_competing.load(std::memory_order_relaxed);
            if (c->descriptor_sets)
                reason = "descriptor sets mode";
            else if (!competing)
                reason = "console probe missing";
            else if (competing(nullptr, 0)) // only formatted when blocked
            {
                competing(names, sizeof(names));
                reason = names;
            }
            if (!reason)
            {
                ++w.applied;
                return true;
            }
            ++w.blocked;
            snprintf(w.blockers, sizeof(w.blockers), "%s", reason);
            return false;
        }

        // XR_VK_DRAW_FASTPATH: like the state trace, owned by the single immediate context under its lock.
        // Present ends rendering before the A/B flip, so the switch is constant throughout a scope.
        struct DrawFastPath
        {
            struct Constant
            {
                size_t index;
                VkWriteDescriptorSet write;
                const Buffer *buffer = nullptr;
                uint64_t version = 0;
            };
            struct Plan
            {
                bool supported = true;
                std::vector<Constant> constants;
            };

            bool enabled = false, ab = false, active = false;
            Plan *current = nullptr; // only this plan's buffer references and versions are live
            uint64_t epoch = 0;
            std::unordered_map<const Program *, Plan> plans;
            uint32_t slots[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
            uint32_t slot_count = 0, duplicates = 0;
            uint64_t fast = 0, full = 0, saved = 0;

            void prime(Context &x, const Program *p);
            bool push(Context &x, VkCommandBuffer cb, const Program *p, bool trace);
        } g_draw_fast;

        // A setter replacing even one resource invalidates the entire shortcut before releasing the old reference.
        template <class T>
        bool set_descriptor_ref(T *&slot, T *v)
        {
            if (slot == v)
                return false;
            if (g_draw_fast.active)
                g_draw_fast.current = nullptr;
            set_ref(slot, v);
            return true;
        }

        // ---- XR_VK_SCOPE_SYNC (env, opt-in): the rendering scope's full barrier only when a hazard crosses it ----
        // Every global barrier this file records into the frame's command stream bumps Context::sync_epoch (fenced):
        // full_barrier (scopes, dispatches, record_external) and the closing transfer_barrier of a transfer pair (its
        // opening one waits for ALL_COMMANDS and makes every write available, the closing one chains to ALL_COMMANDS:
        // together a full barrier). Barriers recorded elsewhere (uploads, UpdateSubresource/Map, capture, present) and
        // submits do not bump: a missed bump only keeps more barriers. A scope marks its attachments written_epoch, and
        // every graphics SRV bound while a scope records is marked read_epoch (begin_rendering, set_srvs). begin_rendering
        // skips the barrier only if, since the last barrier, no attachment of the new scope was attached (WAW) or bound
        // for sampling (WAR), no bound SRV was attached (RAW), and none of these images was handed out by external_image
        // (written by other command buffers). A skipped scope that gets an SRV attached since the last barrier bound
        // ends at once (set_srvs); the next draw begins it again behind the barrier, with LOAD ops as every scope.
        // Inside a scope only attachments are written in this backend (graphics UAVs resolve to the null view, no
        // stream-out, indirect draws or query copies); buffers are written by transfers, dispatches and the host, each
        // already fenced on both sides; clears outside a scope are transfers or carry their own image barriers.
        // Unset: no skip, no marks, and no counts (the epoch is still counted: a plain integer).
        bool scope_sync_env()
        {
            static const bool on = []
            {
                const char *e = getenv("XR_VK_SCOPE_SYNC");
                const bool v = e && *e && *e != '0';
                if (v)
                    log("* vk: XR_VK_SCOPE_SYNC: rendering scopes skip their full barrier when no hazard crosses it%s",
                        getenv("XR_VK_AB") ? " (XR_VK_AB: variant B windows only)" : "");
                return v;
            }();
            return on;
        }

        bool scope_sync_ab()
        {
            static const bool ab = getenv("XR_VK_AB") != nullptr;
            return ab;
        }

        bool handed_out(const Image *img)
        {
            return std::atomic_ref<bool>(const_cast<Image *>(img)->exported).load(std::memory_order_relaxed);
        }

        // whether the scope about to begin on x.rtv / x.dsv may start without the full barrier
        bool scope_sync_clean(const Context &x)
        {
            const uint64_t e = x.sync_epoch;
            auto attachment_clean = [e](const Image *img)
            {
                return !img || (img->written_epoch != e && img->read_epoch != e && !handed_out(img));
            };
            for (const RenderTargetView *r : x.rtv)
                if (r && !attachment_clean(r->v.img))
                    return false;
            if (x.dsv && !attachment_clean(x.dsv->v.img))
                return false;
            // an SRV of an attachment of the new scope resolves to the null view (feedback loop): already refused above
            // when that attachment was written since the barrier
            for (size_t s = 0; s < size_t(Stage::Compute); ++s)
                for (const ShaderResourceView *v : x.stage[s].srv)
                    if (v && v->v.img && (v->v.img->written_epoch == e || handed_out(v->v.img)))
                        return false;
            return true;
        }

        // after the barrier decision: the new scope's attachments and every bound graphics SRV in the current epoch
        void scope_sync_mark(Context &x)
        {
            const uint64_t e = x.sync_epoch;
            for (const RenderTargetView *r : x.rtv)
                if (r && r->v.img)
                    r->v.img->written_epoch = e;
            if (x.dsv && x.dsv->v.img)
                x.dsv->v.img->written_epoch = e;
            for (size_t s = 0; s < size_t(Stage::Compute); ++s)
                for (const ShaderResourceView *v : x.stage[s].srv)
                    if (v && v->v.img)
                        v->v.img->read_epoch = e;
        }

        // the closing barrier of a transfer pair recorded by the context into the frame's command stream
        void transfer_done(Context *x, VkCommandBuffer cb)
        {
            transfer_barrier(cb, false);
            x->fenced();
        }

        // the backend's object behind an interface pointer (single inheritance: same address)
        template <class Impl, class I>
        Impl *impl_of(I *p)
        {
            return static_cast<Impl *>(p);
        }

        bool is_strip(D3D11_PRIMITIVE_TOPOLOGY t)
        {
            return t == D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP || t == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP ||
                   t == D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ || t == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ;
        }

        VkPrimitiveTopology vk_topology(D3D11_PRIMITIVE_TOPOLOGY t)
        {
            switch (t)
            {
            case D3D11_PRIMITIVE_TOPOLOGY_POINTLIST:
                return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
            case D3D11_PRIMITIVE_TOPOLOGY_LINELIST:
                return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
            case D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP:
                return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
            case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
                return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
            case D3D11_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
                return VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY;
            case D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
                return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY;
            case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
                return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY;
            case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
                return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY;
            default:
                if (t >= D3D11_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST && t <= D3D11_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST)
                    return VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
                return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            }
        }

        VkImageViewType null_view_type(D3D_SRV_DIMENSION d)
        {
            switch (d)
            {
            case D3D_SRV_DIMENSION_TEXTURE1D:
                return VK_IMAGE_VIEW_TYPE_1D;
            case D3D_SRV_DIMENSION_TEXTURE1DARRAY:
                return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
            case D3D_SRV_DIMENSION_TEXTURE2DARRAY:
            case D3D_SRV_DIMENSION_TEXTURE2DMSARRAY:
                return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
            case D3D_SRV_DIMENSION_TEXTURE3D:
                return VK_IMAGE_VIEW_TYPE_3D;
            case D3D_SRV_DIMENSION_TEXTURECUBE:
                return VK_IMAGE_VIEW_TYPE_CUBE;
            case D3D_SRV_DIMENSION_TEXTURECUBEARRAY:
                return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
            default:
                return VK_IMAGE_VIEW_TYPE_2D;
            }
        }

        void full_barrier(VkCommandBuffer cb)
        {
            VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
            mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            d.memoryBarrierCount = 1;
            d.pMemoryBarriers = &mb;
            vkCmdPipelineBarrier2(cb, &d);
        }
#if XR_OPT_STATS
        // next to every full_barrier of the context: the total, and the same call by its call site
        void count_full_barrier(Context::Stats &s, Context::Stats::Barrier why)
        {
            ++s.opt.full_barriers;
            ++s.opt.full_barrier_by[why];
        }
#endif

        // logs a message the first time a given key is seen (per process)
        void log_once(const void *key, const char *fmt, const char *arg)
        {
            static std::vector<const void *> seen;
            if (std::find(seen.begin(), seen.end(), key) != seen.end())
                return;
            seen.push_back(key);
            log(fmt, arg);
        }

        const D3D11_RASTERIZER_DESC kDefaultRaster = {D3D11_FILL_SOLID, D3D11_CULL_BACK, FALSE, 0, 0.f, 0.f, TRUE, FALSE, FALSE, FALSE};
        const D3D11_DEPTH_STENCIL_DESC kDefaultDepth = {TRUE,
                                                        D3D11_DEPTH_WRITE_MASK_ALL,
                                                        D3D11_COMPARISON_LESS,
                                                        FALSE,
                                                        0xff,
                                                        0xff,
                                                        {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS},
                                                        {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS}};

        VkCullModeFlags cull_mode(const D3D11_RASTERIZER_DESC &rs)
        {
            return rs.CullMode == D3D11_CULL_NONE ? VK_CULL_MODE_NONE : rs.CullMode == D3D11_CULL_FRONT ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT;
        }

        // wireframe needs fillModeNonSolid; without it the draw is filled
        VkPolygonMode polygon_mode(const Core *c, const D3D11_RASTERIZER_DESC &rs)
        {
            return rs.FillMode == D3D11_FILL_WIREFRAME && c->features.fillModeNonSolid ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
        }

        // Vulkan viewport and scissor i of the context's D3D11 state (set_dynamic_state; the state trace)
        void viewport_scissor(const Context &x, const Core *c, const D3D11_RASTERIZER_DESC &rs, UINT i, VkViewport &vp, VkRect2D &sc)
        {
            // D3D11 viewports with y down: a negative height flips Vulkan's clip space to match
            const D3D11_VIEWPORT v = x.num_viewports ? x.viewports[i] : D3D11_VIEWPORT{0, 0, float(x.render_area.width), float(x.render_area.height), 0, 1};
            vp = {v.TopLeftX, v.TopLeftY + v.Height, v.Width, -v.Height, v.MinDepth, v.MaxDepth};
            if (rs.ScissorEnable && i < x.num_scissors)
            {
                const D3D11_RECT &r = x.scissors[i];
                const LONG l = std::max<LONG>(r.left, 0), t = std::max<LONG>(r.top, 0);
                sc = {{int32_t(l), int32_t(t)}, {uint32_t(std::max<LONG>(r.right - l, 0)), uint32_t(std::max<LONG>(r.bottom - t, 0))}};
            }
            else
                sc = {{0, 0}, x.render_area};
            if ((c->clip_gen & 1) && x.render_area.width == c->clip_size.width && x.render_area.height == c->clip_size.height)
            {
                const VkRect2D &k = c->clip_rect;
                const int32_t l = std::max(sc.offset.x, k.offset.x), t = std::max(sc.offset.y, k.offset.y);
                const int32_t r = std::min(sc.offset.x + int32_t(sc.extent.width), k.offset.x + int32_t(k.extent.width));
                const int32_t b = std::min(sc.offset.y + int32_t(sc.extent.height), k.offset.y + int32_t(k.extent.height));
                sc = {{l, t}, {uint32_t(std::max(r - l, 0)), uint32_t(std::max(b - t, 0))}};
            }
        }

        // ---- r__vk_state_trace: opt-in log of the effective state of spot-shadow draws ----------------------
        // Off unless the console arms it (never saved), and then bounded by the number of lines asked for. A
        // draw is traced when it renders depth only (a shadow map) or reads a comparison sampler or one named
        // *smap* (the shadow lookup); identical lines are logged once per arming, so the log of one fixed view
        // before and after a reset can be compared line by line. Besides the D3D11 state it reports whether the
        // Vulkan state last set in the command buffer (dynamic state, bound shaders) still matches it. A
        // "* vk const" line after it gives the shadow-related constant-buffer values (trace_constants); for a
        // shadow-map draw also the caster transforms, and its state line carries the Vulkan depth bias (vkbias).
        std::atomic<int> trace_left{0};
        std::atomic<uint32_t> trace_arming{0};

        bool trace_on()
        {
            return trace_left.load(std::memory_order_relaxed) > 0;
        }

        struct StateTrace
        {
            uint32_t arming = 0, seq = 0;
            std::unordered_set<uint64_t> seen;            // FNV-1a of the lines logged in this arming
            std::unordered_map<uint64_t, uint64_t> code;  // ShaderModule::id -> FNV-1a of its SPIR-V (stable across resets)
            // what set_dynamic_state and bind_program last recorded into the context's state_cb
            bool have_vp = false, have_rs = false, have_ds = false;
            VkViewport vp{};
            VkRect2D sc{};
            VkCullModeFlags cull = 0;
            VkFrontFace front = VK_FRONT_FACE_CLOCKWISE;
            VkBool32 bias_on = VK_FALSE, clamp_on = VK_FALSE;
            VkPolygonMode polygon = VK_POLYGON_MODE_FILL;
            float bias[3] = {};
            VkBool32 depth_test = VK_FALSE, depth_write = VK_FALSE;
            VkCompareOp depth_op = VK_COMPARE_OP_NEVER;
            // module id per graphics stage of the last vkCmdBindShadersEXT (0: stage not bound / unbound)
            bool have_prog = false;
            uint64_t prog_ids[size_t(Stage::Count)] = {};
            // image descriptors the command buffer holds for the graphics bind point, by dstBinding: updated
            // only by the vkCmdPushDescriptorSetKHR writes or by vkCmdBindDescriptorSets with the contents the
            // set was written with, never from push_descriptors' own cache (pushed_images)
            bool emit_known = false;
            VkPipelineLayout emit_layout = VK_NULL_HANDLE;
            std::unordered_map<uint32_t, VkDescriptorImageInfo> emit;
            std::unordered_map<VkDescriptorSet, std::vector<std::pair<uint32_t, VkDescriptorImageInfo>>> set_contents;
            // what push_descriptors resolved from the D3D11 bindings for want_program in its last call, by binding index
            const Program *want_program = nullptr;
            std::vector<VkDescriptorImageInfo> want;
            // constant-buffer members logged for a traced draw, keyed by the FNV-1a of its state line: the seq
            // that line was logged under and the bytes last logged per member ("p:m_shadow"), so later draws
            // with that state log only the members whose value changed. A shadow draw's caster transforms change
            // with every object, so they are kept as the set of hashes of whole transform tuples (all transforms
            // of a draw with their values) logged under that state line instead: a tuple goes out once per
            // arming, with every member, and a fixed view logs nothing new after a frame
            struct Constants
            {
                uint32_t seq = 0;
                std::unordered_map<std::string, std::string> last;
                std::unordered_set<uint64_t> xform_seen;
            };
            std::unordered_map<uint64_t, Constants> constants;
            void new_command_buffer()
            {
                have_vp = have_rs = have_ds = have_prog = false;
                emit_known = false;
                emit_layout = VK_NULL_HANDLE;
                emit.clear();
                want_program = nullptr;
            }
        };
        StateTrace g_trace; // used under the immediate context's lock (the only context that draws)

        uint64_t fnv(const void *data, size_t size, uint64_t h = 1469598103934665603ull)
        {
            const uint8_t *p = static_cast<const uint8_t *>(data);
            for (size_t i = 0; i < size; ++i)
                h = (h ^ p[i]) * 1099511628211ull;
            return h;
        }

        struct Line
        {
            char text[1984]; // xrvk::log formats into 2048 bytes, with the "* vk state #n " prefix
            size_t n = 0;
            bool cut = false; // the line did not fit: logged with " [cut]" so a diff does not miss the lost tail
            void add(const char *fmt, ...)
            {
                if (n + 1 >= sizeof(text))
                {
                    cut = true;
                    return;
                }
                va_list a;
                va_start(a, fmt);
                const int w = vsnprintf(text + n, sizeof(text) - n, fmt, a);
                va_end(a);
                if (w > 0)
                {
                    cut = cut || n + size_t(w) >= sizeof(text);
                    n = std::min(n + size_t(w), sizeof(text) - 1);
                }
            }
        };

        bool is_comparison(const D3D11_SAMPLER_DESC &d)
        {
            return (UINT(d.Filter) & 0x180) == 0x80; // D3D11_FILTER_COMPARISON_*; 0x100/0x180 are MINIMUM/MAXIMUM
        }
    } // namespace

    // console side of r__vk_state_trace (xrRender_console.cpp)
    void state_trace_arm(int lines)
    {
        trace_arming.fetch_add(1, std::memory_order_relaxed);
        trace_left.store(lines > 0 ? lines : 0, std::memory_order_relaxed);
        log("* vk state trace: %d lines armed", lines > 0 ? lines : 0);
    }
    int state_trace_left()
    {
        return trace_left.load(std::memory_order_relaxed);
    }
    // takes one line of the budget; false when the trace is off or used up (any thread)
    bool state_trace_take()
    {
        int left = trace_left.load(std::memory_order_relaxed);
        while (left > 0 && !trace_left.compare_exchange_weak(left, left - 1, std::memory_order_relaxed))
        {
        }
        if (left == 1)
            log("* vk state trace: %s", "done");
        return left > 0;
    }

    // ---- placeholders for unbound slots ------------------------------------------------------------------

    void Context::init_null_resources()
    {
        Core *c = core();
        static const bool fastpath = [] {
            const char *v = getenv("XR_VK_DRAW_FASTPATH");
            return v && !strcmp(v, "1");
        }();
        g_draw_fast.enabled = fastpath;
        g_draw_fast.ab = fastpath && descriptor_skip_ab();
        c->before_submit = [this](VkCommandBuffer cb) {
            end_rendering(cb);
            state_cb = VK_NULL_HANDLE; // the next command buffer starts without any state
        };
        auto *dev = static_cast<Device *>(xrvk_device);
        D3D11_SUBRESOURCE_DATA zero[6];
        static const uint32_t zeros[16] = {};
        for (auto &z : zero)
            z = {zeros, 4, 4};
        // 1D, 2D (2D and 2D array views), cube (cube and cube array views), 3D
        D3D11_TEXTURE1D_DESC d1{1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT,
                                D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0};
        D3D11_TEXTURE2D_DESC d2{1, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0};
        D3D11_TEXTURE2D_DESC dc = d2;
        dc.ArraySize = 6;
        dc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        dc.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
        D3D11_TEXTURE3D_DESC d3{1, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT,
                                D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, 0};
        D3D11_TEXTURE2D_DESC dm = d2;
        dm.SampleDesc.Count = 4;
        dm.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        Texture1D *t1 = create_texture1d(dev, d1, zero);
        Texture2D *t2 = create_texture2d(dev, d2, zero);
        Texture2D *tc = create_texture2d(dev, dc, zero);
        Texture3D *t3 = create_texture3d(dev, d3, zero);
        Texture2D *tm = create_texture2d(dev, dm, nullptr);
        if (!t1 || !t2 || !tc || !t3 || !tm)
            fail("vk: creating the null resources failed");
        null.res[0] = t1;
        null.res[1] = t2;
        null.res[2] = tc;
        null.res[3] = t3;
        null.res[4] = tm;
        auto view = [c](Image &img, VkImageViewType type, uint32_t layers)
        {
            VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vi.image = img.image;
            vi.viewType = type;
            vi.format = img.format;
            vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
            VkImageView v;
            XRVK_CHECK(vkCreateImageView(c->device, &vi, nullptr, &v));
            return v;
        };
        null.views[VK_IMAGE_VIEW_TYPE_1D] = view(t1->img, VK_IMAGE_VIEW_TYPE_1D, 1);
        null.views[VK_IMAGE_VIEW_TYPE_1D_ARRAY] = view(t1->img, VK_IMAGE_VIEW_TYPE_1D_ARRAY, 1);
        null.views[VK_IMAGE_VIEW_TYPE_2D] = view(t2->img, VK_IMAGE_VIEW_TYPE_2D, 1);
        null.views[VK_IMAGE_VIEW_TYPE_2D_ARRAY] = view(t2->img, VK_IMAGE_VIEW_TYPE_2D_ARRAY, 1);
        null.views[VK_IMAGE_VIEW_TYPE_CUBE] = view(tc->img, VK_IMAGE_VIEW_TYPE_CUBE, 6);
        null.views[VK_IMAGE_VIEW_TYPE_CUBE_ARRAY] =
            c->features.imageCubeArray ? view(tc->img, VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, 6) : VK_NULL_HANDLE;
        null.views[VK_IMAGE_VIEW_TYPE_3D] = view(t3->img, VK_IMAGE_VIEW_TYPE_3D, 1);
        null.ms_view = view(tm->img, VK_IMAGE_VIEW_TYPE_2D, 1);
        // the multisampled one cannot be uploaded: as a render target create_texture2d already cleared it to zero
        // (a second clear here was a write-after-write hazard, sync validation)
        std::vector<uint8_t> zero_bytes(65536, 0);
        D3D11_BUFFER_DESC bd{65536, D3D11_USAGE_DEFAULT,
                             D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER | D3D11_BIND_CONSTANT_BUFFER | D3D11_BIND_SHADER_RESOURCE |
                                 D3D11_BIND_UNORDERED_ACCESS,
                             0, 0, 0};
        D3D11_SUBRESOURCE_DATA bz{zero_bytes.data(), 0, 0};
        null.buffer = create_buffer(dev, bd, &bz);
        {
            // unbound Buffer<T> / RWBuffer<T>: 4096 zero float4 elements
            VkBufferViewCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
            ci.buffer = null.buffer->vk();
            ci.format = VK_FORMAT_R32G32B32A32_SFLOAT;
            ci.offset = null.buffer->base();
            ci.range = 65536;
            XRVK_CHECK(vkCreateBufferView(c->device, &ci, nullptr, &null.texel));
        }
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_LINEAR;
        si.maxLod = VK_LOD_CLAMP_NONE;
        XRVK_CHECK(vkCreateSampler(c->device, &si, nullptr, &null.sampler));
    }

    Context::~Context()
    {
        g_draw_fast = {};
        if (annotation)
            annotation->Release();
        ClearState();
        Core *c = core();
        c->before_submit = nullptr;
        for (VkImageView v : null.views)
            if (v)
                vkDestroyImageView(c->device, v, nullptr);
        if (null.ms_view)
            vkDestroyImageView(c->device, null.ms_view, nullptr);
        if (set_pool)
            vkDestroyDescriptorPool(c->device, set_pool, nullptr);
        for (const auto &u : used_set_pools)
            vkDestroyDescriptorPool(c->device, u.second, nullptr);
        for (VkDescriptorPool fp : free_set_pools)
            vkDestroyDescriptorPool(c->device, fp, nullptr);
        if (null.sampler)
            vkDestroySampler(c->device, null.sampler, nullptr);
        if (null.texel)
            vkDestroyBufferView(c->device, null.texel, nullptr);
        for (ID3D11Resource *r : null.res)
            if (r)
                r->Release();
        if (null.buffer)
            null.buffer->Release();
    }

    // ---- recording ----------------------------------------------------------------------------------------

    void Context::end_rendering(VkCommandBuffer cb)
    {
        if (!rendering)
            return;
        for (Query *q : active_queries)
            if (q->slot_open)
            {
                vkCmdEndQuery(cb, q->pool, q->used - 1);
                q->slot_open = false;
            }
        vkCmdEndRendering(cb);
        rendering = false;
        capture_scope_end(cb, uint32_t(stats.draws - scope_draws_start));
    }

    VkCommandBuffer Context::outside_rendering()
    {
        VkCommandBuffer cb = core()->cmd();
        end_rendering(cb);
        return cb;
    }

    bool Context::is_attachment(const Image *img) const
    {
        if (!rendering || !img)
            return false;
        for (const RenderTargetView *r : current_rtv)
            if (r && r->v.img == img)
                return true;
        return current_dsv && current_dsv->v.img == img;
    }

    void Context::begin_rendering()
    {
        ++stats.renderings;
        if (capture_pending())
            capture_process();
        scope_draws_start = stats.draws;
        capture_scope_begin();
        // D3D11 drivers submit long frames in parts, so the GPU works while the CPU still records and a
        // read of a query (the R4 light occlusion tests read theirs in the same frame) waits only for the
        // tail. Between rendering scopes is the cheap point to cut: no scope or query slot is open.
        if (Core *c = core(); c->recording && c->part_draws >= part_cut_threshold(c))
        {
            part_cut_count(c->part_draws);
            end_rendering(c->cmd());
            c->flush();
        }
        VkCommandBuffer cb = outside_rendering();
        const bool sync = scope_sync_env();
        scope_skipped = sync && (!scope_sync_ab() || core()->ab_b) && scope_sync_clean(*this);
        if (!scope_skipped)
        {
            full_barrier(cb);
            fenced();
            XR_OPT_STAT(count_full_barrier(stats, Stats::kBarrierRendering));
        }
        if (sync)
        {
            scope_sync_mark(*this);
            ++stats.sync_scopes;
            stats.sync_skipped += scope_skipped;
        }
        VkRenderingAttachmentInfo color[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
        VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO}, stencil{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        VkExtent2D area{UINT32_MAX, UINT32_MAX};
        uint32_t layers = UINT32_MAX, count = 0;
        render_samples = 0;
        auto fit = [&](const ViewData &v)
        {
            area.width = std::min(area.width, v.extent.width);
            area.height = std::min(area.height, v.extent.height);
            layers = std::min(layers, v.range.layerCount);
            render_samples = v.img->samples;
        };
        for (uint32_t i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        {
            current_rtv[i] = rtv[i];
            color[i] = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            if (rtv[i])
            {
                transition(cb, rtv[i]->v.img, VK_IMAGE_LAYOUT_GENERAL);
                color[i].imageView = rtv[i]->v.view;
                color[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                color[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                color[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                fit(rtv[i]->v);
                count = i + 1;
            }
        }
        current_dsv = dsv;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        if (dsv)
        {
            transition(cb, dsv->v.img, VK_IMAGE_LAYOUT_GENERAL);
            const VkImageAspectFlags a = dsv->v.range.aspectMask;
            for (VkRenderingAttachmentInfo *att : {&depth, &stencil})
            {
                att->imageView = dsv->v.view;
                att->imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                att->loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                att->storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            }
            if (a & VK_IMAGE_ASPECT_DEPTH_BIT)
                ri.pDepthAttachment = &depth;
            if (a & VK_IMAGE_ASPECT_STENCIL_BIT)
                ri.pStencilAttachment = &stencil;
            fit(dsv->v);
        }
        if (area.width == UINT32_MAX) // no attachments: the viewport decides
        {
            const D3D11_VIEWPORT &vp = viewports[0];
            area = {uint32_t(std::max(1.f, vp.TopLeftX + vp.Width)), uint32_t(std::max(1.f, vp.TopLeftY + vp.Height))};
            layers = 1;
            render_samples = 1;
        }
        render_area = area;
        ri.renderArea = {{0, 0}, area};
        ri.layerCount = layers ? layers : 1;
        ri.colorAttachmentCount = count;
        ri.pColorAttachments = color;
        color_count = count;
        vkCmdBeginRendering(cb, &ri);
        rendering = true;
        for (Query *q : active_queries) // occlusion queries continue in a new slot
            begin_query_slot(cb, q);
        targets_changed = false;
        dirty |= kViewport | kSamples | kBlend;
        // r__vk_descriptor_skip: the attachments changed, and with them which views resolve to the null view
        for (DescriptorDirty &d : descriptor_dirty)
            d.srv[0] = d.srv[1] = ~0ull;
        descriptor_skip = descriptor_skip_scope(core());
        if (g_draw_fast.enabled)
        {
            g_draw_fast.active = !g_draw_fast.ab || core()->ab_b;
            g_draw_fast.current = nullptr; // attachment aliases may differ even when scope sync skipped the barrier
        }
    }

    // A dropped program is freed only after the GPU finished the frames recorded when it was dropped,
    // and every draw or dispatch in a later command buffer passes here first.
    void Context::new_command_buffer_programs()
    {
        const uint64_t g = static_cast<Device *>(xrvk_device)->program_generation.load(std::memory_order_acquire);
        if (g != program_generation)
        {
            program_cache.clear();
            if (g_draw_fast.enabled)
            {
                g_draw_fast.current = nullptr;
                g_draw_fast.plans.clear(); // dropped Program addresses can be reused, including across A/B windows
            }
            program_generation = g;
        }
        // the cached sets were written for the previous command buffer's resources
        set_cache.clear();
        pushed_set = VK_NULL_HANDLE;
    }

    // The program of the bound graphics stages, bound to the command buffer; null if unusable.
    const Program *Context::bind_program(VkCommandBuffer cb, bool compute)
    {
        Core *c = core();
        // the same program as the last draw: skip the cache lookup
        if (!compute && bound_program && !(dirty & kShaders))
            return bound_program;
        if (!stage[size_t(compute ? Stage::Compute : Stage::Vertex)].module)
            return nullptr;
        // the context's own cache by module ids: no shared_ptr copies (atomics) and no device lock
        std::array<uint64_t, size_t(Stage::Count)> key{};
        bool present[size_t(Stage::Count)] = {};
        if (compute)
            present[size_t(Stage::Compute)] = true;
        else
            for (Stage s : {Stage::Vertex, Stage::Hull, Stage::Domain, Stage::Geometry, Stage::Pixel})
                present[size_t(s)] = bool(stage[size_t(s)].module);
        for (size_t s = 0; s < size_t(Stage::Count); ++s)
            key[s] = present[s] ? stage[s].module->id : 0;
        auto cached = program_cache.find(key);
        if (cached == program_cache.end())
        {
            std::shared_ptr<const ShaderModule> set[size_t(Stage::Count)];
            for (size_t s = 0; s < size_t(Stage::Count); ++s)
                if (present[s])
                    set[s] = stage[s].module;
            cached = program_cache.emplace(key, static_cast<Device *>(xrvk_device)->program(set)).first;
        }
        const Program *p = cached->second;
        if (!p)
            return nullptr;
        if (compute)
        {
            if (p != bound_compute)
            {
                const VkShaderStageFlagBits st = VK_SHADER_STAGE_COMPUTE_BIT;
                c->ext.bind_shaders(cb, 1, &st, &p->shaders[size_t(Stage::Compute)]);
                bound_compute = p;
            }
            return p;
        }
        if (p != bound_program)
        {
            VkShaderStageFlagBits stages[5];
            VkShaderEXT shaders[5];
            uint32_t n = 0;
            const bool trace = trace_on();
            if (trace)
            {
                std::fill(std::begin(g_trace.prog_ids), std::end(g_trace.prog_ids), uint64_t(0));
                g_trace.have_prog = true;
            }
            auto add = [&](VkShaderStageFlagBits st, Stage s)
            {
                stages[n] = st;
                shaders[n++] = p->shaders[size_t(s)];
                if (trace)
                    g_trace.prog_ids[size_t(s)] = p->modules[size_t(s)] ? p->modules[size_t(s)]->id : 0;
            };
            add(VK_SHADER_STAGE_VERTEX_BIT, Stage::Vertex);
            if (c->features.tessellationShader)
            {
                add(VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, Stage::Hull);
                add(VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, Stage::Domain);
            }
            if (c->features.geometryShader)
                add(VK_SHADER_STAGE_GEOMETRY_BIT, Stage::Geometry);
            add(VK_SHADER_STAGE_FRAGMENT_BIT, Stage::Pixel);
            c->ext.bind_shaders(cb, n, stages, shaders);
            bound_program = p;
            ++stats.program_binds;
        }
        return p;
    }

    // Writes the program's bindings into its push-descriptor set; false if a binding cannot be
    // expressed yet (logged once). Graphics pushes only the bindings that differ from the last push of
    // the same program in this command buffer (push descriptors are updated incrementally).
    bool Context::push_descriptors(VkCommandBuffer cb, const Program *p, VkPipelineBindPoint bind_point)
    {
        Core *c = core();
        const size_t n = p->bindings.size();
        if (!n)
            return true;
        const bool graphics = bind_point == VK_PIPELINE_BIND_POINT_GRAPHICS;
        const bool all = !graphics || p != pushed_program;
        // descriptor sets: every binding is written to a new set, and only when one of them changed
        const bool sets = c->descriptor_sets;
        bool changed = all;
        if (writes.size() < n)
        {
            writes.resize(n);
            images.resize(n);
            buffers.resize(n);
            texels.resize(n);
        }
        if (graphics)
        {
            if (pushed_images.size() < n)
            {
                pushed_images.resize(n);
                pushed_buffers.resize(n);
                pushed_texels.resize(n);
            }
            // a failed binding below leaves the record half-updated: nothing pushed is assumed then
            pushed_program = nullptr;
        }
        const bool trace = graphics && trace_on();
        if (trace)
        {
            g_trace.want_program = nullptr;
            g_trace.want.assign(n, VkDescriptorImageInfo{});
        }
        uint32_t count = 0;
        if (sets)
            dynamic_offsets.assign(p->dynamic_count, 0);
        // r__vk_descriptor_skip: counted only with XR_VK_AB (graphics), skipped only in the scopes begin_rendering
        // allowed, for a program pushed already, outside descriptor sets mode and the state trace
        DescriptorSkipWindow *dw_all = graphics && descriptor_skip_ab() ? &g_descriptor_skip_window : nullptr;
        DescriptorSkipWindow *dw = all ? nullptr : dw_all;
        const bool skip = graphics && !all && descriptor_skip && !sets && !trace;
        if (dw_all)
        {
            ++dw_all->pushes;
            dw_all->same_program += !all;
        }
        for (size_t i = 0; i < n; ++i)
        {
            const VkDescriptorSetLayoutBinding &b = p->bindings[i];
            const ShaderResource &r = *p->resources[i];
            const Program::Slot &sl = p->slots[i];
            const StageState &st = stage[size_t(sl.stage)];
            const uint32_t slot = sl.reg;
            if (b.descriptorCount != 1)
            {
                log_once(p, "! vk: resource arrays in shaders are not supported yet (%s)", r.name.c_str());
                return false;
            }
            bool clean = false; // a sampler or sampled image whose slot did not change since the last push
            if ((skip || dw) && (b.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER || b.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE))
            {
                const DescriptorDirty &d = descriptor_dirty[size_t(sl.stage)];
                if (b.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER)
                    clean = slot < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT && !((d.sampler >> slot) & 1u);
                else
                    clean = slot < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT && !((d.srv[slot >> 6] >> (slot & 63)) & 1u);
                if (dw)
                {
                    ++dw->eligible;
                    dw->clean += clean;
                }
                if (clean && skip)
                {
                    if (dw)
                        ++dw->skipped;
                    continue; // pushed_images[i] holds it, and the push stays as it is
                }
            }
            VkDescriptorImageInfo img{};
            VkDescriptorBufferInfo buf{};
            VkBufferView texel = VK_NULL_HANDLE; // typed buffers
            bool is_image = false;
            switch (b.descriptorType)
            {
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
            case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC: {
                const Buffer *cbuf = slot < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT ? st.cb[slot] : nullptr;
                if (!cbuf)
                    cbuf = null.buffer;
                VkDeviceSize range = cbuf->desc.ByteWidth;
                if (range > c->props.limits.maxUniformBufferRange)
                    range = c->props.limits.maxUniformBufferRange;
                buf = {cbuf->vk(), cbuf->base(), range};
                // dynamic: the set names the heap page, the draw's offset into it goes to the bind
                if (b.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)
                {
                    dynamic_offsets[size_t(p->dynamic_index[i])] = uint32_t(buf.offset);
                    buf.offset = 0;
                }
                break;
            }
            case VK_DESCRIPTOR_TYPE_SAMPLER: {
                const SamplerState *sm = slot < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT ? st.sampler[slot] : nullptr;
                img = {sm ? sm->sampler : null.sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
                is_image = true;
                break;
            }
            case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: {
                const ShaderResourceView *v = st.srv[slot];
                VkImageView view = VK_NULL_HANDLE;
                const bool ms = r.dimension == D3D_SRV_DIMENSION_TEXTURE2DMS || r.dimension == D3D_SRV_DIMENSION_TEXTURE2DMSARRAY;
                if (v && v->v.view && !is_attachment(v->v.img))
                {
                    // a view whose type or sample count differs from the declaration is undefined in Vulkan;
                    // D3D11 reads zeros, so does the null view of the declared type
                    if (v->v.type == null_view_type(r.dimension) && (v->v.img->samples > 1) == ms)
                        view = v->v.view;
                    else if (r.dimension == D3D_SRV_DIMENSION_TEXTURE2D && v->v.first_layer)
                        view = v->v.first_layer; // a cube map or array read as Texture2D: its first layer, as D3D11 drivers
                    else
                    {
                        char what[256];
                        snprintf(what, sizeof(what), "%s in slot %u (declared dimension %d, bound view type %d with %u samples, image %ux%u, %u layers, format %d)",
                                 r.name.c_str(), unsigned(slot), int(r.dimension), int(v->v.type), unsigned(v->v.img->samples),
                                 v->v.img->width, v->v.img->height, v->v.img->layers, int(v->v.img->format));
                        log_once(v, "! vk: texture view does not match its declaration, read as unbound: %s", what);
                    }
                }
                if (!view)
                    view = r.dimension == D3D_SRV_DIMENSION_TEXTURE2DMS ? null.ms_view : null.views[null_view_type(r.dimension)];
                img = {VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
                is_image = true;
                break;
            }
            case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: {
                const UnorderedAccessView *u = sl.cls == RegClass::UAV && sl.stage == Stage::Compute ? cs_uav[slot] : nullptr;
                img = {VK_NULL_HANDLE, u && u->v.view ? u->v.view : null.views[null_view_type(r.dimension)], VK_IMAGE_LAYOUT_GENERAL};
                is_image = true;
                break;
            }
            case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: {
                const ViewData *v = nullptr;
                if (sl.cls == RegClass::UAV)
                    v = sl.stage == Stage::Compute && cs_uav[slot] ? &cs_uav[slot]->v : nullptr;
                else if (st.srv[slot])
                    v = &st.srv[slot]->v;
                if (v && v->buffer)
                    buf = {v->buffer->vk(), v->buffer->base() + v->offset, v->size};
                else
                    buf = {null.buffer->vk(), 0, VK_WHOLE_SIZE};
                break;
            }
            case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
            case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: {
                const ViewData *v = nullptr;
                if (sl.cls == RegClass::UAV)
                    v = sl.stage == Stage::Compute && cs_uav[slot] ? &cs_uav[slot]->v : nullptr;
                else if (st.srv[slot])
                    v = &st.srv[slot]->v;
                texel = v && v->texel ? v->texel : null.texel;
                break;
            }
            default:
                log_once(p, "! vk: a descriptor type in shaders is not supported (%s)", r.name.c_str());
                return false;
            }
            if (trace && is_image)
                g_trace.want[i] = img;
            XR_OPT_STAT(++stats.opt.resolved);
            if (dw_all)
                ++dw_all->resolved;
            if (graphics)
            {
                if (!all)
                {
                    const VkDescriptorImageInfo &pi = pushed_images[i];
                    const VkDescriptorBufferInfo &pb = pushed_buffers[i];
                    const bool same = texel        ? pushed_texels[i] == texel
                                      : is_image ? pi.sampler == img.sampler && pi.imageView == img.imageView && pi.imageLayout == img.imageLayout
                                                 : pb.buffer == buf.buffer && pb.offset == buf.offset && pb.range == buf.range;
                    XR_OPT_STAT(stats.opt.unchanged += same);
                    if (dw && clean && !same)
                        ++dw->stale; // the dirty tracking missed a change: r__vk_descriptor_skip would push stale state
                    if (!same)
                        changed = true;
                    else if (!sets)
                        continue;
                }
                pushed_images[i] = img;
                pushed_buffers[i] = buf;
                pushed_texels[i] = texel;
            }
            VkWriteDescriptorSet &w = writes[count];
            w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstBinding = b.binding;
            w.descriptorCount = 1;
            w.descriptorType = b.descriptorType;
            if (texel)
            {
                texels[count] = texel;
                w.pTexelBufferView = &texels[count];
            }
            else if (is_image)
            {
                images[count] = img;
                w.pImageInfo = &images[count];
            }
            else
            {
                buffers[count] = buf;
                w.pBufferInfo = &buffers[count];
            }
            ++count;
        }
        if (sets)
        {
            if (changed && count)
            {
                // the set's contents as the cache key (the writes hold every binding in sets mode)
                set_key.clear();
                uint64_t h = 1469598103934665603ull; // FNV-1a over the key words
                auto mix = [&](uint64_t v)
                {
                    set_key.push_back(v);
                    h = (h ^ v) * 1099511628211ull;
                };
                mix(uint64_t(reinterpret_cast<uintptr_t>(p->set_layout)));
                for (uint32_t i = 0; i < count; ++i)
                {
                    const VkWriteDescriptorSet &w = writes[i];
                    mix(uint64_t(w.dstBinding) | uint64_t(w.descriptorType) << 32);
                    if (w.pTexelBufferView)
                        mix(uint64_t(reinterpret_cast<uintptr_t>(*w.pTexelBufferView)));
                    else if (w.pImageInfo)
                    {
                        mix(uint64_t(reinterpret_cast<uintptr_t>(w.pImageInfo->sampler)));
                        mix(uint64_t(reinterpret_cast<uintptr_t>(w.pImageInfo->imageView)));
                        mix(uint64_t(w.pImageInfo->imageLayout));
                    }
                    else
                    {
                        mix(uint64_t(reinterpret_cast<uintptr_t>(w.pBufferInfo->buffer)));
                        mix(uint64_t(w.pBufferInfo->offset));
                        mix(uint64_t(w.pBufferInfo->range));
                    }
                }
                CachedSet &e = set_cache[h];
                if (!e.set || e.key != set_key)
                {
                    const VkDescriptorSet set = allocate_set(p->set_layout);
                    if (!set)
                        return false;
                    for (uint32_t i = 0; i < count; ++i)
                        writes[i].dstSet = set;
                    vkUpdateDescriptorSets(c->device, count, writes.data(), 0, nullptr);
                    XR_OPT_STAT(++stats.opt.set_updates);
                    XR_OPT_STAT(stats.opt.descriptor_writes += count);
                    if (dw_all)
                    {
                        ++dw_all->set_updates;
                        dw_all->writes += count;
                    }
                    if (trace)
                    {
                        if (g_trace.set_contents.size() > 65536)
                            g_trace.set_contents.clear();
                        auto &contents = g_trace.set_contents[set];
                        contents.clear();
                        for (uint32_t i = 0; i < count; ++i)
                            if (writes[i].pImageInfo)
                                contents.emplace_back(writes[i].dstBinding, *writes[i].pImageInfo);
                    }
                    e.key = set_key;
                    e.set = set;
                }
                if (e.set != pushed_set || !graphics)
                    pushed_offsets.clear(); // a different set is bound below whatever the offsets
                pushed_set = e.set;
            }
            if (pushed_set && (changed || dynamic_offsets != pushed_offsets))
            {
                vkCmdBindDescriptorSets(cb, bind_point, p->layout, 0, 1, &pushed_set, p->dynamic_count, dynamic_offsets.data());
                XR_OPT_STAT(++stats.opt.set_binds);
                pushed_offsets = dynamic_offsets;
                if (trace)
                {
                    // the set's recorded contents; unknown when it was written while the trace was off
                    const auto it = g_trace.set_contents.find(pushed_set);
                    g_trace.emit.clear();
                    g_trace.emit_layout = p->layout;
                    g_trace.emit_known = it != g_trace.set_contents.end();
                    if (g_trace.emit_known)
                        for (const auto &b : it->second)
                            g_trace.emit[b.first] = b.second;
                }
            }
        }
        else if (count)
        {
            c->ext.push_descriptor_set(cb, bind_point, p->layout, 0, count, writes.data());
            XR_OPT_STAT(++stats.opt.push_calls);
            XR_OPT_STAT(stats.opt.descriptor_writes += count);
            if (dw_all)
            {
                ++dw_all->push_calls;
                dw_all->writes += count;
            }
            if (trace)
            {
                // another layout: the earlier pushes no longer apply; known only once a push writes every binding
                if (g_trace.emit_layout != p->layout || count == n)
                {
                    g_trace.emit.clear();
                    g_trace.emit_layout = p->layout;
                    g_trace.emit_known = count == n;
                }
                for (uint32_t i = 0; i < count; ++i)
                    if (writes[i].pImageInfo)
                        g_trace.emit[writes[i].dstBinding] = *writes[i].pImageInfo;
            }
        }
        if (graphics)
        {
            pushed_program = p;
            // r__vk_descriptor_skip: every slot is as pushed now (a slot p does not read is irrelevant: another
            // program pushes all its bindings)
            for (DescriptorDirty &d : descriptor_dirty)
                d = DescriptorDirty{0, 0, 0};
        }
        if (trace)
            g_trace.want_program = p;
        return true;
    }

    // Called only after a successful full graphics push in push-descriptor mode.
    void DrawFastPath::prime(Context &x, const Program *p)
    {
        auto [it, inserted] = plans.try_emplace(p);
        Plan &plan = it->second;
        if (inserted)
        {
            // A successful full push already checked descriptorCount. Only immutable image/sampler
            // bindings can be ignored here (storage buffers in particular can be renamed by Map).
            for (size_t i = 0; i < p->bindings.size(); ++i)
            {
                const auto &b = p->bindings[i];
                if (b.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER || b.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE)
                    continue;
                if (b.descriptorType != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)
                {
                    plan.supported = false;
                    break;
                }
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstBinding = b.binding;
                w.descriptorCount = 1;
                w.descriptorType = b.descriptorType;
                plan.constants.push_back({i, w});
            }
        }
        if (!plan.supported)
            return;
        // Refresh after every full push. Only a graphics push can resize pushed_buffers, and
        // compute reuses the writes scratch but never touches these graphics descriptors.
        for (Constant &k : plan.constants)
        {
            const Program::Slot &s = p->slots[k.index];
            k.buffer = s.reg < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT ? x.stage[size_t(s.stage)].cb[s.reg] : nullptr;
            if (!k.buffer)
                k.buffer = x.null.buffer;
            k.version = k.buffer->version;
            k.write.pBufferInfo = &x.pushed_buffers[k.index];
        }
        current = &plan;
        epoch = x.sync_epoch;
    }

    bool DrawFastPath::push(Context &x, VkCommandBuffer cb, const Program *p, bool trace)
    {
        if (p->bindings.empty())
        {
            current = nullptr;
            return true;
        }
        if (!current || p != x.pushed_program || epoch != x.sync_epoch || trace)
        {
            ++full;
            current = nullptr;
            if (!x.push_descriptors(cb, p, VK_PIPELINE_BIND_POINT_GRAPHICS))
                return false;
            if (!trace && !core()->descriptor_sets)
                prime(x, p);
            return true;
        }

        ++fast;
        uint32_t count = 0;
        for (Constant &k : current->constants)
        {
            const Buffer &b = *k.buffer;
            if (k.version == b.version)
                continue;
            k.version = b.version;
            // WRITE_DISCARD replaces the slice, never the buffer's size or the clamped range.
            VkDescriptorBufferInfo &info = x.pushed_buffers[k.index];
            info.buffer = b.vk();
            info.offset = b.base();
            x.writes[count++] = k.write;
        }
        if (count)
        {
            core()->ext.push_descriptor_set(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, 0, count, x.writes.data());
            XR_OPT_STAT(++x.stats.opt.push_calls);
            XR_OPT_STAT(x.stats.opt.descriptor_writes += count);
        }
        XR_OPT_STAT(x.stats.opt.resolved += count);
        if (ab)
        {
            DescriptorSkipWindow &w = g_descriptor_skip_window;
            ++w.pushes;
            ++w.same_program;
            const size_t skipped = p->bindings.size() - current->constants.size();
            w.eligible += skipped;
            w.clean += skipped;
            w.skipped += skipped;
            w.resolved += count;
            w.push_calls += count != 0;
            w.writes += count;
        }
        return true;
    }

    VkDescriptorSet Context::allocate_set(VkDescriptorSetLayout layout)
    {
        Core *c = core();
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            if (!set_pool)
            {
                const uint64_t done = c->completed_value();
                for (size_t i = 0; i < used_set_pools.size();)
                {
                    if (used_set_pools[i].first <= done)
                    {
                        vkResetDescriptorPool(c->device, used_set_pools[i].second, 0);
                        free_set_pools.push_back(used_set_pools[i].second);
                        used_set_pools[i] = used_set_pools.back();
                        used_set_pools.pop_back();
                    }
                    else
                        ++i;
                }
                if (!free_set_pools.empty())
                {
                    set_pool = free_set_pools.back();
                    free_set_pools.pop_back();
                }
                else
                {
                    // ~1000 draws of a typical program (a dozen textures, samplers and constant buffers)
                    constexpr uint32_t kSets = 1024;
                    const VkDescriptorPoolSize sizes[] = {
                        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kSets * 16},     {VK_DESCRIPTOR_TYPE_SAMPLER, kSets * 8},
                        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kSets * 8},     {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kSets * 2},
                        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kSets * 2},      {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, kSets * 2},
                        {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, kSets * 2}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kSets * 2},
                        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, kSets * 8},
                    };
                    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
                    pi.maxSets = kSets;
                    pi.poolSizeCount = uint32_t(std::size(sizes));
                    pi.pPoolSizes = sizes;
                    if (vkCreateDescriptorPool(c->device, &pi, nullptr, &set_pool) != VK_SUCCESS)
                    {
                        log_once("set_pool", "! vk: %s", "vkCreateDescriptorPool failed, draws without descriptors are skipped");
                        set_pool = VK_NULL_HANDLE;
                        return VK_NULL_HANDLE;
                    }
                }
            }
            VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            ai.descriptorPool = set_pool;
            ai.descriptorSetCount = 1;
            ai.pSetLayouts = &layout;
            VkDescriptorSet set = VK_NULL_HANDLE;
            const VkResult r = vkAllocateDescriptorSets(c->device, &ai, &set);
            if (r == VK_SUCCESS)
                return set;
            if (r != VK_ERROR_OUT_OF_POOL_MEMORY && r != VK_ERROR_FRAGMENTED_POOL)
            {
                log_once("set_alloc", "! vk: %s", "vkAllocateDescriptorSets failed, draws without descriptors are skipped");
                return VK_NULL_HANDLE;
            }
            // full: the frames recorded so far may still read its sets
            used_set_pools.push_back({c->recording_value(), set_pool});
            set_pool = VK_NULL_HANDLE;
        }
        return VK_NULL_HANDLE;
    }

    template <bool Fast>
    static void bind_vertex_input_impl(Context &x, VkCommandBuffer cb)
    {
        Core *c = core();
        const InputLayout *layout = x.layout;
        if (x.dirty & kVertexInput)
        {
            // fixed arrays: this runs on every input layout or stride change
            VkVertexInputBindingDescription2EXT bindings[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
            // one attribute per vertex shader input register (32 in D3D11; CreateInputLayout checks)
            VkVertexInputAttributeDescription2EXT attrs[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
            uint32_t nb = 0, na = 0;
            uint32_t known = 0; // bit per input slot (D3D11 has 32)
            if (layout)
                for (const InputLayout::Attribute &a : layout->attributes)
                {
                    attrs[na++] = {VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT, nullptr, a.location, a.slot, a.format, a.offset};
                    if (!(known & (1u << a.slot)))
                    {
                        known |= 1u << a.slot;
                        if constexpr (Fast)
                            g_draw_fast.slots[nb] = a.slot;
                        bindings[nb++] = {VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT, nullptr, a.slot, x.vb_stride[a.slot],
                                          a.per_instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX, 1};
                    }
                }
            c->ext.set_vertex_input(cb, nb, bindings, na, attrs);
            if constexpr (Fast)
            {
                g_draw_fast.slot_count = nb;
                g_draw_fast.duplicates = na - nb;
            }
        }
        // vertex buffers: re-bound when the D3D binding or a dynamic buffer's current slice changed
        auto bind = [&](uint32_t slot)
        {
            const Buffer *b = x.vb[slot] ? x.vb[slot] : x.null.buffer;
            const VkBuffer vkb = b->vk();
            const VkDeviceSize off = b->base() + (x.vb[slot] ? x.vb_offset[slot] : 0);
            if (x.bound_vb[slot] != vkb || x.bound_vb_offset[slot] != off)
            {
                vkCmdBindVertexBuffers(cb, slot, 1, &vkb, &off);
                x.bound_vb[slot] = vkb;
                x.bound_vb_offset[slot] = off;
            }
        };
        if constexpr (Fast)
        {
            g_draw_fast.saved += g_draw_fast.duplicates;
            for (uint32_t i = 0; i < g_draw_fast.slot_count; ++i)
                bind(g_draw_fast.slots[i]);
        }
        else if (layout)
            for (const InputLayout::Attribute &a : layout->attributes)
                bind(a.slot);
    }

    void Context::bind_vertex_input(VkCommandBuffer cb)
    {
        bind_vertex_input_impl<false>(*this, cb);
    }

    void Context::set_dynamic_state(VkCommandBuffer cb)
    {
        Core *c = core();
        const D3D11_RASTERIZER_DESC &rs = rasterizer ? rasterizer->desc : kDefaultRaster;
        const D3D11_DEPTH_STENCIL_DESC &ds = depth_stencil ? depth_stencil->desc : kDefaultDepth;
        const bool trace = trace_on();
        if (dirty & (kViewport | kRaster))
        {
            const UINT n = num_viewports ? num_viewports : 1;
            VkViewport vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
            VkRect2D sc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
            for (UINT i = 0; i < n; ++i)
                viewport_scissor(*this, c, rs, i, vp[i], sc[i]);
            applied_clip_gen = c->clip_gen;
            vkCmdSetViewportWithCount(cb, n, vp);
            vkCmdSetScissorWithCount(cb, n, sc);
            if (trace)
            {
                g_trace.vp = vp[0];
                g_trace.sc = sc[0];
                g_trace.have_vp = true;
            }
        }
        if (dirty & kRaster)
        {
            const VkCullModeFlags cull = cull_mode(rs);
            const VkFrontFace front = rs.FrontCounterClockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
            const float bias_clamp = c->features.depthBiasClamp ? rs.DepthBiasClamp : 0.f;
            const VkBool32 clamp = rs.DepthClipEnable ? VK_FALSE : VK_TRUE;
            vkCmdSetRasterizerDiscardEnable(cb, VK_FALSE);
            vkCmdSetCullMode(cb, cull);
            vkCmdSetFrontFace(cb, front);
            const VkPolygonMode polygon = polygon_mode(c, rs);
            c->ext.set_polygon_mode(cb, polygon);
            const bool bias = rs.DepthBias != 0 || rs.SlopeScaledDepthBias != 0.f;
            vkCmdSetDepthBiasEnable(cb, bias ? VK_TRUE : VK_FALSE);
            vkCmdSetDepthBias(cb, float(rs.DepthBias), bias_clamp, rs.SlopeScaledDepthBias);
            if (c->features.depthClamp)
                c->ext.set_depth_clamp(cb, clamp);
            vkCmdSetLineWidth(cb, 1.f);
            if (trace)
            {
                g_trace.cull = cull;
                g_trace.front = front;
                g_trace.bias_on = bias ? VK_TRUE : VK_FALSE;
                g_trace.bias[0] = float(rs.DepthBias);
                g_trace.bias[1] = bias_clamp;
                g_trace.bias[2] = rs.SlopeScaledDepthBias;
                g_trace.clamp_on = c->features.depthClamp ? clamp : VK_FALSE;
                g_trace.polygon = polygon;
                g_trace.have_rs = true;
            }
        }
        if (dirty & kDepth)
        {
            vkCmdSetDepthTestEnable(cb, ds.DepthEnable ? VK_TRUE : VK_FALSE);
            vkCmdSetDepthWriteEnable(cb, ds.DepthEnable && ds.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL ? VK_TRUE : VK_FALSE);
            vkCmdSetDepthCompareOp(cb, compare_op(ds.DepthFunc));
            if (trace)
            {
                g_trace.depth_test = ds.DepthEnable ? VK_TRUE : VK_FALSE;
                g_trace.depth_write = ds.DepthEnable && ds.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL ? VK_TRUE : VK_FALSE;
                g_trace.depth_op = compare_op(ds.DepthFunc);
                g_trace.have_ds = true;
            }
            vkCmdSetDepthBoundsTestEnable(cb, VK_FALSE);
            vkCmdSetStencilTestEnable(cb, ds.StencilEnable ? VK_TRUE : VK_FALSE);
            vkCmdSetStencilOp(cb, VK_STENCIL_FACE_FRONT_BIT, stencil_op(ds.FrontFace.StencilFailOp), stencil_op(ds.FrontFace.StencilPassOp),
                              stencil_op(ds.FrontFace.StencilDepthFailOp), compare_op(ds.FrontFace.StencilFunc));
            vkCmdSetStencilOp(cb, VK_STENCIL_FACE_BACK_BIT, stencil_op(ds.BackFace.StencilFailOp), stencil_op(ds.BackFace.StencilPassOp),
                              stencil_op(ds.BackFace.StencilDepthFailOp), compare_op(ds.BackFace.StencilFunc));
            vkCmdSetStencilCompareMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, ds.StencilReadMask);
            vkCmdSetStencilWriteMask(cb, VK_STENCIL_FACE_FRONT_AND_BACK, ds.StencilWriteMask);
            vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, stencil_ref);
        }
        if (dirty & kBlend)
        {
            VkBool32 enable[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
            VkColorBlendEquationEXT eq[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
            VkColorComponentFlags mask[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
            for (uint32_t i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
            {
                if (blend)
                {
                    enable[i] = blend->enable[i];
                    eq[i] = blend->equation[i];
                    mask[i] = blend->write_mask[i];
                }
                else
                {
                    eq[i] = {VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD};
                    mask[i] = 0xf;
                }
            }
            if (color_count)
            {
                c->ext.set_color_blend_enable(cb, 0, color_count, enable);
                c->ext.set_color_blend_equation(cb, 0, color_count, eq);
                c->ext.set_color_write_mask(cb, 0, color_count, mask);
            }
            c->ext.set_alpha_to_coverage(cb, blend && blend->desc.AlphaToCoverageEnable ? VK_TRUE : VK_FALSE);
            if (c->features.alphaToOne)
                c->ext.set_alpha_to_one(cb, VK_FALSE);
            vkCmdSetBlendConstants(cb, blend_factor);
        }
        if (dirty & kSamples)
        {
            c->ext.set_rasterization_samples(cb, VkSampleCountFlagBits(render_samples ? render_samples : 1));
            const VkSampleMask m = sample_mask;
            c->ext.set_sample_mask(cb, VkSampleCountFlagBits(render_samples ? render_samples : 1), &m);
        }
        if ((dirty & kShadingRate) && c->vrs)
        {
            // with shader objects every enabled dynamic state must be set: 1x1 unless a vrs_scope asks for more
            const uint32_t r = c->shading_rate >= 4 ? 4 : c->shading_rate == 2 ? 2 : 1; // above the device's rates: clamped by Vulkan
            const VkExtent2D size{r, r};
            const VkFragmentShadingRateCombinerOpKHR keep[2] = {VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR,
                                                                VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR};
            c->ext.set_fragment_shading_rate(cb, &size, keep);
            applied_shading_rate = r;
        }
        if (dirty & kTopology)
        {
            vkCmdSetPrimitiveTopology(cb, vk_topology(topology));
            vkCmdSetPrimitiveRestartEnable(cb, is_strip(topology) ? VK_TRUE : VK_FALSE);
            if (c->features.tessellationShader)
            {
                c->ext.set_tess_domain_origin(cb, VK_TESSELLATION_DOMAIN_ORIGIN_UPPER_LEFT);
                // shader objects take the patch size as dynamic state (D3D11 has it in the topology)
                if (topology >= D3D11_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST && topology <= D3D11_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST)
                    c->ext.set_patch_control_points(cb, uint32_t(topology - D3D11_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST) + 1);
            }
        }
    }

    namespace
    {
        // r__vk_state_trace, before a draw's state is set: a new arming forgets the lines logged and the Vulkan
        // state recorded under the previous one (not updated while the trace was off)
        void trace_sync()
        {
            const uint32_t arming = trace_arming.load(std::memory_order_relaxed);
            if (arming == g_trace.arming)
                return;
            g_trace.arming = arming;
            g_trace.seq = 0;
            g_trace.seen.clear();
            g_trace.code.clear();
            g_trace.set_contents.clear();
            g_trace.constants.clear();
            g_trace.new_command_buffer();
        }

        // r__vk_state_trace: the constant-buffer members a spot-shadow draw depends on, matched by name (case
        // insensitive): what r4_rendertarget_accum_spot.cpp sets for the lookup (m_shadow, which carries the
        // smap size, view offsets and ps_r2_ls_depth_bias; m_texgen, m_texgen_J; Ldynamic_pos/dir/color;
        // m_lmap; sss_id; vMinBounds/vMaxBounds), anything named *bias* / *smap* / *shadow*, and the position
        // reconstruction inputs a reset can change (pos_decompression_params, screen_res). In a depth-only
        // (shadow-map) draw also the caster transforms the depth shaders read, matched by their whole name: the
        // R_Backend_xform bindings of Blender_Recorder_StandartBinding.cpp (m_WVP, m_VP, m_W, m_WV, m_V, m_P)
        // and the tree ones (m_xform, m_xform_v); these come first there. Returns the priority of the first
        // key that matches (0 = most needed, logged first), or -1. *xform is set for a caster transform.
        constexpr int kXformRanks = 8;
        int traced_constant(const std::string &name, bool shadow, bool &xform)
        {
            static const char *const kXform[kXformRanks] = {"m_wvp", "m_vp", "m_w", "m_xform", "m_xform_v", "m_wv", "m_v", "m_p"};
            static const char *const kKeys[] = {"shadow", "texgen", "ldynamic", "bias",   "smap",
                                                "pos_decompression", "screen_res", "lmap", "sss_id", "bounds"};
            std::string low(name);
            for (char &ch : low)
                if (ch >= 'A' && ch <= 'Z')
                    ch = char(ch - 'A' + 'a');
            xform = false;
            if (shadow)
                for (int i = 0; i < kXformRanks; ++i)
                    if (low == kXform[i])
                    {
                        xform = true;
                        return i;
                    }
            for (size_t i = 0; i < std::size(kKeys); ++i)
                if (low.find(kKeys[i]) != std::string::npos)
                    return kXformRanks + int(i);
            return -1;
        }

        // r__vk_state_trace: "* vk const" lines after a traced draw's state line (key: that line's FNV-1a,
        // seq: its number if it was just logged, else 0). The first draw with a state logs every matched member,
        // later ones only the members whose bytes changed (nothing when none did). Values are the 32-bit words
        // the draw reads, in buffer order (matrices as the cbuffer stores them), at most 16 per member; floats
        // as %.9g, which round-trips every finite float. Only dynamic buffers can be read here (the host-heap
        // slice the draw binds); other buffers show why not. Members go out whole, the lookup's most needed
        // first (pixel stage first, then by traced_constant priority); what does not fit continues in further
        // "(part k)" lines, and only members that were logged in full count as logged for the change check.
        // In a shadow draw the caster transforms (traced_constant) go out as one tuple: the ordered set of all
        // of them with their values (stage, then cbuffer order). A tuple not logged before under this state line
        // (Constants::xform_seen) logs every transform of the draw, so a new combination of matrices seen
        // separately before still shows; a known tuple logs none of them.
        void trace_constants(const Context &x, const Program *p, uint64_t key, uint32_t seq, const char *kind, bool shadow)
        {
            if (g_trace.constants.size() > 4096)
                g_trace.constants.clear();
            const auto ins = g_trace.constants.try_emplace(key);
            StateTrace::Constants &k = ins.first->second;
            const bool first = ins.second;
            if (first)
                k.seq = seq;
            if (k.xform_seen.size() > 8192)
                k.xform_seen.clear();
            struct Member
            {
                int rank;
                std::string name, bytes, text;
                bool xform;
            };
            std::vector<Member> members;
            uint64_t tuple = fnv(nullptr, 0); // FNV-1a of the draw's transform tuple
            size_t xforms = 0;
            for (Stage s : {Stage::Pixel, Stage::Vertex, Stage::Hull, Stage::Domain, Stage::Geometry})
            {
                const ShaderModule *m = p->modules[size_t(s)].get();
                if (!m)
                    continue;
                const char sc = "vhdgpc"[size_t(s)];
                const StageState &st = x.stage[size_t(s)];
                for (const ShaderCBuffer &cb : m->info.cbuffers)
                {
                    const Buffer *b = cb.slot < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT ? st.cb[cb.slot] : nullptr;
                    const uint8_t *data = b && b->dynamic() ? b->slice.ptr : nullptr;
                    for (const ShaderVariable &v : cb.vars)
                    {
                        bool xform;
                        const int rank = traced_constant(v.name, shadow, xform);
                        if (rank < 0)
                            continue;
                        const char *why = !b                                     ? "unbound"
                                          : !data                                ? "not-host-visible"
                                          : uint64_t(v.offset) + v.size > b->desc.ByteWidth ? "past-end"
                                                                                 : nullptr;
                        // the reason is stored with a leading NUL so it never equals real bytes
                        std::string bytes = why ? std::string(1, '\0') + why : std::string(reinterpret_cast<const char *>(data + v.offset), v.size);
                        std::string name = std::string(1, sc) + ':' + v.name;
                        if (xform)
                        {
                            // every transform joins the draw's tuple; whether they go out is decided below
                            const uint32_t len = uint32_t(bytes.size());
                            tuple = fnv(name.c_str(), name.size() + 1, tuple);
                            tuple = fnv(&len, sizeof(len), tuple);
                            tuple = fnv(bytes.data(), bytes.size(), tuple);
                            ++xforms;
                        }
                        else if (!first)
                        {
                            const auto it = k.last.find(name);
                            if (it != k.last.end() && it->second == bytes)
                                continue;
                        }
                        Line t; // at most ~300 characters: 16 words plus the name
                        t.add(" %s@b%u+%u", name.c_str(), cb.slot, v.offset);
                        if (why)
                            t.add(" %s", why);
                        else
                        {
                            const uint32_t words = v.size / 4, shown = std::min(words, 16u);
                            for (uint32_t i = 0; i < shown; ++i)
                            {
                                const uint8_t *w = data + v.offset + 4 * i;
                                const char *sep = i ? "," : " ";
                                switch (v.type)
                                {
                                case D3D_SVT_FLOAT: {
                                    float f;
                                    memcpy(&f, w, 4);
                                    t.add("%s%.9g", sep, double(f));
                                    break;
                                }
                                case D3D_SVT_INT: {
                                    int32_t n;
                                    memcpy(&n, w, 4);
                                    t.add("%s%d", sep, int(n));
                                    break;
                                }
                                case D3D_SVT_UINT:
                                case D3D_SVT_BOOL: {
                                    uint32_t n;
                                    memcpy(&n, w, 4);
                                    t.add("%s%u", sep, unsigned(n));
                                    break;
                                }
                                default: {
                                    uint32_t n;
                                    memcpy(&n, w, 4);
                                    t.add("%s%08x", sep, unsigned(n));
                                    break;
                                }
                                }
                            }
                            if (shown < words)
                                t.add(",..(%u)", words);
                        }
                        members.push_back({rank, std::move(name), std::move(bytes), std::string(t.text, t.n), xform});
                    }
                }
            }
            // a known transform tuple logs none of its members; a new one logs all of them
            const bool new_tuple = xforms && !k.xform_seen.count(tuple);
            if (xforms && !new_tuple)
                members.erase(std::remove_if(members.begin(), members.end(), [](const Member &m) { return m.xform; }), members.end());
            size_t xforms_logged = 0; // transforms logged whole (not cut): the tuple counts as logged when all were
            if (members.empty() && !first)
                return;
            std::stable_sort(members.begin(), members.end(), [](const Member &a, const Member &b) { return a.rank < b.rank; });
            // whole members per line, with room kept for the "more" note; a line that cannot take the next
            // member ends there and the rest goes on in the next part
            constexpr size_t kMoreNote = 48;
            size_t next = 0;
            unsigned part = 0;
            do
            {
                Line l;
                if (k.seq)
                    l.add("-> #%u %s", k.seq, kind);
                else
                    l.add("-> #? %s", kind);
                if (part)
                    l.add(" (part %u)", part + 1);
                l.add(" |");
                const size_t begin = next;
                while (next < members.size() && (next == begin || l.n + members[next].text.size() + kMoreNote < sizeof(l.text)))
                    l.add("%s", members[next++].text.c_str());
                if (members.empty())
                    l.add(" no matching constants");
                if (next < members.size())
                    l.add(" | %zu more in part %u", members.size() - next, part + 2);
                if (!state_trace_take())
                    return; // the budget is spent: members not logged stay unrecorded
                // a lone member too long for a line is logged cut and not recorded, so it shows again
                for (size_t i = begin; i < next; ++i)
                    if (l.cut)
                        continue;
                    else if (members[i].xform)
                        ++xforms_logged;
                    else
                        k.last[members[i].name] = std::move(members[i].bytes);
                log("* vk const %s%s", l.text, l.cut ? " [cut]" : "");
                ++part;
            } while (next < members.size());
            if (new_tuple && xforms_logged == xforms)
                k.xform_seen.insert(tuple);
        }

        // r__vk_state_trace: one line for a spot-shadow draw whose state was just set (prepare_draw_impl)
        void trace_draw(const Context &x, const Program *p)
        {
            const bool shadow = x.color_count == 0 && x.current_dsv;
            // a shadow-map texture binding: declared or bound under a *smap* name, whether or not a view is bound
            auto smap_srv = [&](size_t i)
            {
                if (p->bindings[i].descriptorType != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE)
                    return false;
                if (p->resources[i]->name.find("smap") != std::string::npos)
                    return true;
                const ShaderResourceView *v = x.stage[size_t(p->slots[i].stage)].srv[p->slots[i].reg];
                return v && v->v.img && v->v.img->name.find("smap") != std::string::npos;
            };
            // a shadow sampler: a comparison one now, or declared under a *smap* name
            auto shadow_sampler = [&](size_t i)
            {
                if (p->bindings[i].descriptorType != VK_DESCRIPTOR_TYPE_SAMPLER)
                    return false;
                const uint32_t slot = p->slots[i].reg;
                const SamplerState *sm = slot < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT ? x.stage[size_t(p->slots[i].stage)].sampler[slot] : nullptr;
                return (sm && is_comparison(sm->desc)) || p->resources[i]->name.find("smap") != std::string::npos;
            };
            // a draw that reads a shadow map is traced even if its sampler lost the comparison after a reset
            bool reads_smap = false, sampling = false;
            for (size_t i = 0; i < p->bindings.size(); ++i)
            {
                reads_smap = reads_smap || smap_srv(i);
                sampling = sampling || shadow_sampler(i);
            }
            sampling = sampling || reads_smap;
            if (!shadow && !sampling)
                return;
            Core *c = core();
            Line l;
            l.add("%s%s |", shadow ? "shadow" : "", sampling ? (shadow ? "+sample" : "sample") : "");
            // program identity: SPIR-V hashes of the shaders bound to the D3D11 stages now (the same after a
            // reset, unlike module ids); then whether the program prepare_draw used and the shaders last bound
            // to the command buffer (bind_program's fast path skips the lookup) are those stages
            bool prog_ok = true, bound_ok = g_trace.have_prog;
            for (Stage s : {Stage::Vertex, Stage::Hull, Stage::Domain, Stage::Geometry, Stage::Pixel})
            {
                const ShaderModule *m = x.stage[size_t(s)].module.get();
                const uint64_t id = m ? m->id : 0;
                const ShaderModule *pm = p->modules[size_t(s)].get();
                prog_ok = prog_ok && (pm ? pm->id : 0) == id;
                // stages the device lacks are never bound: a shader set there does not run
                const bool supported = s == Stage::Hull || s == Stage::Domain ? bool(c->features.tessellationShader)
                                       : s == Stage::Geometry                 ? bool(c->features.geometryShader)
                                                                              : true;
                bound_ok = bound_ok && g_trace.prog_ids[size_t(s)] == (supported ? id : 0) && (supported || !id);
                if (!m)
                {
                    l.add(" %c -", "vhdgpc"[size_t(s)]);
                    continue;
                }
                auto it = g_trace.code.find(m->id);
                if (it == g_trace.code.end())
                    it = g_trace.code.emplace(m->id, fnv(m->code.data(), m->code.size() * sizeof(uint32_t))).first;
                l.add(" %cs %016llx", "vhdgpc"[size_t(s)], (unsigned long long)it->second);
            }
            l.add(" prog %s bound %s |", prog_ok ? "ok" : "STALE", !g_trace.have_prog ? "?" : bound_ok ? "ok" : "STALE");
            // targets
            l.add(" area %ux%u x%u rt %u", x.render_area.width, x.render_area.height, x.render_samples, x.color_count);
            if (x.current_dsv && x.current_dsv->v.img)
            {
                const Image *d = x.current_dsv->v.img;
                l.add(" ds %ux%u f%d '%s'", d->width, d->height, int(d->format), d->name.c_str());
            }
            // viewport and scissor 0: the D3D11 values, then whether the Vulkan values last set still match them
            const D3D11_RASTERIZER_DESC &rs = x.rasterizer ? x.rasterizer->desc : kDefaultRaster;
            const D3D11_DEPTH_STENCIL_DESC &ds = x.depth_stencil ? x.depth_stencil->desc : kDefaultDepth;
            VkViewport vp;
            VkRect2D sc;
            viewport_scissor(x, c, rs, 0, vp, sc);
            if (x.num_viewports)
            {
                const D3D11_VIEWPORT &v = x.viewports[0];
                l.add(" | vp %g,%g %gx%g z%g-%g n%u", v.TopLeftX, v.TopLeftY, v.Width, v.Height, v.MinDepth, v.MaxDepth, x.num_viewports);
            }
            else
                l.add(" | vp none");
            l.add(" sc %d,%d %ux%u clip %u", sc.offset.x, sc.offset.y, sc.extent.width, sc.extent.height, c->clip_gen);
            const bool vp_ok = g_trace.have_vp && !memcmp(&g_trace.vp, &vp, sizeof(vp)) && !memcmp(&g_trace.sc, &sc, sizeof(sc));
            l.add(" vk %s", !g_trace.have_vp ? "?" : vp_ok ? "ok" : "STALE");
            // rasterizer
            const bool bias = rs.DepthBias != 0 || rs.SlopeScaledDepthBias != 0.f;
            const float bias_clamp = c->features.depthBiasClamp ? rs.DepthBiasClamp : 0.f;
            const VkBool32 clamp = c->features.depthClamp && !rs.DepthClipEnable ? VK_TRUE : VK_FALSE;
            l.add(" | rs %s fill %d cull %d ccw %d bias %d/%g/%g clip %d scis %d", x.rasterizer ? "set" : "default", int(rs.FillMode),
                  int(rs.CullMode), int(rs.FrontCounterClockwise), int(rs.DepthBias), rs.DepthBiasClamp, rs.SlopeScaledDepthBias,
                  int(rs.DepthClipEnable), int(rs.ScissorEnable));
            const bool rs_ok = g_trace.have_rs && g_trace.cull == cull_mode(rs) &&
                               g_trace.front == (rs.FrontCounterClockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE) &&
                               g_trace.bias_on == (bias ? VK_TRUE : VK_FALSE) && g_trace.bias[0] == float(rs.DepthBias) &&
                               g_trace.bias[1] == bias_clamp && g_trace.bias[2] == rs.SlopeScaledDepthBias && g_trace.clamp_on == clamp &&
                               g_trace.polygon == polygon_mode(c, rs);
            l.add(" vk %s", !g_trace.have_rs ? "?" : rs_ok ? "ok" : "STALE");
            // a shadow-map draw: the depth-bias state the command buffer last got (vkCmdSetDepthBiasEnable,
            // vkCmdSetDepthBias constant/clamp/slope, depth clamp), as set, not as derived from the D3D11 desc
            if (shadow)
            {
                if (g_trace.have_rs)
                    l.add(" vkbias en %u c %.9g cl %.9g s %.9g dclamp %u", unsigned(g_trace.bias_on), double(g_trace.bias[0]),
                          double(g_trace.bias[1]), double(g_trace.bias[2]), unsigned(g_trace.clamp_on));
                else
                    l.add(" vkbias ?");
            }
            // depth
            const VkBool32 dt = ds.DepthEnable ? VK_TRUE : VK_FALSE;
            const VkBool32 dw = ds.DepthEnable && ds.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL ? VK_TRUE : VK_FALSE;
            l.add(" | ds %s test %d write %d func %d stencil %d", x.depth_stencil ? "set" : "default", int(ds.DepthEnable), int(ds.DepthWriteMask),
                  int(ds.DepthFunc), int(ds.StencilEnable));
            const bool ds_ok = g_trace.have_ds && g_trace.depth_test == dt && g_trace.depth_write == dw && g_trace.depth_op == compare_op(ds.DepthFunc);
            l.add(" vk %s", !g_trace.have_ds ? "?" : ds_ok ? "ok" : "STALE");
            // the image descriptor the command buffer holds for binding i, from the actual push / set binds:
            // e is set when it is known; otherwise "?" (not observed since the trace was armed or the command
            // buffer began), "STALE(layout)" (descriptors of another program's layout) or "STALE(unset)"
            auto emitted = [&](size_t i, const VkDescriptorImageInfo *&e) -> const char *
            {
                e = nullptr;
                if (!g_trace.emit_known)
                    return "?";
                if (g_trace.emit_layout != p->layout)
                    return "STALE(layout)";
                const auto it = g_trace.emit.find(p->bindings[i].binding);
                if (it == g_trace.emit.end())
                    return "STALE(unset)";
                e = &it->second;
                return "ok";
            };
            // samplers of the program, and the shadow-map textures it reads
            for (size_t i = 0; i < p->bindings.size(); ++i)
            {
                const ShaderResource &r = *p->resources[i];
                const Program::Slot &sl = p->slots[i];
                const uint32_t slot = sl.reg;
                const StageState &st = x.stage[size_t(sl.stage)];
                if (p->bindings[i].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER)
                {
                    const SamplerState *sm = slot < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT ? st.sampler[slot] : nullptr;
                    // the shadow lookup's samplers in full; in a draw that reads a shadow map, every other sampler
                    // briefly, so one that lost its comparison after a reset still shows (a line holds ~2 KB)
                    const bool full = shadow_sampler(i);
                    if (!full && !reads_smap)
                        continue;
                    // the sampler the command buffer holds for this binding against the D3D11 one
                    const VkDescriptorImageInfo *e = nullptr;
                    const char *pushed = emitted(i, e);
                    if (e)
                        pushed = e->sampler == (sm ? sm->sampler : x.null.sampler) ? "ok" : "STALE";
                    if (!sm)
                    {
                        l.add(" | smp %s@%u null push %s", r.name.c_str(), slot, pushed);
                        continue;
                    }
                    const D3D11_SAMPLER_DESC &d = sm->desc;
                    if (!full)
                    {
                        l.add(" | smp %s@%u F%x A%d/%d/%d cmp %d push %s", r.name.c_str(), slot, unsigned(d.Filter), int(d.AddressU),
                              int(d.AddressV), int(d.AddressW), int(d.ComparisonFunc), pushed);
                        continue;
                    }
                    l.add(" | smp %s@%u F%x A%d/%d/%d cmp %d bias %g an %u lod %g-%g bc %g,%g,%g,%g push %s", r.name.c_str(), slot,
                          unsigned(d.Filter), int(d.AddressU), int(d.AddressV), int(d.AddressW), int(d.ComparisonFunc), d.MipLODBias,
                          unsigned(d.MaxAnisotropy), d.MinLOD, d.MaxLOD, d.BorderColor[0], d.BorderColor[1], d.BorderColor[2], d.BorderColor[3],
                          pushed);
                }
                else if (p->bindings[i].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE)
                {
                    if (!smap_srv(i))
                        continue;
                    const ShaderResourceView *v = st.srv[slot];
                    const Image *img = v && v->v.view ? v->v.img : nullptr;
                    // the view push_descriptors resolved this draw (want) and the one the command buffer holds
                    // (emit), each as the SRV's view, its first layer, a null view or another view; an unbound
                    // slot is compared too, so a view the command buffer kept after the SRV was cleared shows
                    auto kind = [&](VkImageView iv)
                    {
                        if (!iv)
                            return "none";
                        if (img && iv == v->v.view)
                            return "view";
                        if (img && v->v.first_layer && iv == v->v.first_layer)
                            return "first_layer";
                        if (iv == x.null.ms_view || std::find(std::begin(x.null.views), std::end(x.null.views), iv) != std::end(x.null.views))
                            return "null";
                        return "other";
                    };
                    const bool have_want = g_trace.want_program == p && i < g_trace.want.size();
                    const VkDescriptorImageInfo *e = nullptr;
                    const char *pushed = emitted(i, e);
                    if (e)
                        pushed = !have_want ? "?" : e->imageView == g_trace.want[i].imageView ? "ok" : "STALE";
                    if (img)
                        l.add(" | srv %s@%u %ux%u f%d vf%d s%u '%s'%s", r.name.c_str(), slot, img->width, img->height, int(img->format),
                              int(v->v.format), img->samples, img->name.c_str(), x.is_attachment(img) ? " att" : "");
                    else
                        l.add(" | srv %s@%u unbound", r.name.c_str(), slot);
                    l.add(" want %s emit %s push %s", have_want ? kind(g_trace.want[i].imageView) : "?", e ? kind(e->imageView) : "?", pushed);
                }
            }
            const uint64_t h = fnv(l.text, l.n);
            uint32_t seq = 0;
            if (g_trace.seen.insert(h).second)
            {
                if (!state_trace_take())
                    return;
                seq = ++g_trace.seq;
                log("* vk state #%u %s%s", seq, l.text, l.cut ? " [cut]" : "");
            }
            trace_constants(x, p, h, seq, shadow ? (sampling ? "shadow+sample" : "shadow") : "sample", shadow);
        }
    } // namespace

    bool Context::prepare_draw()
    {
        // Every 32nd draw is timed and counted 32 times: reading the clock twice per draw cost ~20 ms
        // per frame on a machine whose kernel fell back to the HPET clocksource (clock_gettime becomes
        // a system call), and noticeable time even with the TSC.
        constexpr uint32_t kSampleEvery = 32;
        if (stats.draws % kSampleEvery)
        {
            ++stats.draws;
            ++core()->part_draws;
            return prepare_draw_impl();
        }
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = prepare_draw_impl();
        stats.prepare_ms += kSampleEvery * std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ++stats.draws;
        ++core()->part_draws;
        return ok;
    }

    bool Context::prepare_draw_impl()
    {
        if (!rendering || targets_changed)
            begin_rendering();
        VkCommandBuffer cb = core()->cmd();
        if (cb != state_cb)
        {
            state_cb = cb;
            dirty = kAll;
            bound_program = bound_compute = nullptr;
            pushed_program = nullptr;
            new_command_buffer_programs();
            std::fill(std::begin(bound_vb), std::end(bound_vb), VK_NULL_HANDLE);
            bound_ib = VK_NULL_HANDLE;
            g_trace.new_command_buffer();
        }
        if (applied_shading_rate != (core()->shading_rate >= 4 ? 4u : core()->shading_rate == 2 ? 2u : 1u))
            dirty |= kShadingRate;
        if (applied_clip_gen != core()->clip_gen)
            dirty |= kViewport;
        const bool trace = trace_on();
        if (trace)
            trace_sync();
        const Program *p = bind_program(cb, false);
        if (!p)
        {
            log_once(stage[0].module.get(), "! vk: draw skipped: no usable vertex shader program%s", "");
            return false;
        }
        if (g_draw_fast.active)
        {
            if (!g_draw_fast.push(*this, cb, p, trace))
                return false;
            bind_vertex_input_impl<true>(*this, cb);
        }
        else
        {
            if (!push_descriptors(cb, p, VK_PIPELINE_BIND_POINT_GRAPHICS))
                return false;
            bind_vertex_input(cb);
        }
        set_dynamic_state(cb);
        dirty = 0;
        if (trace)
            trace_draw(*this, p);
        return true;
    }
} // namespace xrvk

using namespace xrvk;

// ---- input assembler ----------------------------------------------------------------------------------

void ID3D11DeviceContext::IASetInputLayout(ID3D11InputLayout *pInputLayout)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    InputLayout *l = impl_of<InputLayout>(pInputLayout);
    if (c->layout != l)
        c->dirty |= kVertexInput;
    set_ref(c->layout, l);
}

void ID3D11DeviceContext::IASetVertexBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *ppVertexBuffers, const UINT *pStrides,
                                             const UINT *pOffsets)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    for (UINT i = 0; i < NumBuffers && StartSlot + i < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT; ++i)
    {
        const UINT s = StartSlot + i;
        set_ref(c->vb[s], ppVertexBuffers ? impl_of<Buffer>(ppVertexBuffers[i]) : nullptr);
        const UINT stride = pStrides ? pStrides[i] : 0;
        if (c->vb_stride[s] != stride)
            c->dirty |= kVertexInput;
        c->vb_stride[s] = stride;
        c->vb_offset[s] = pOffsets ? pOffsets[i] : 0;
    }
}

void ID3D11DeviceContext::IASetIndexBuffer(ID3D11Buffer *pIndexBuffer, DXGI_FORMAT Format, UINT Offset)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    set_ref(c->ib, impl_of<Buffer>(pIndexBuffer));
    c->ib_format = Format;
    c->ib_offset = Offset;
}

void ID3D11DeviceContext::IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY Topology)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    if (c->topology != Topology)
        c->dirty |= kTopology;
    c->topology = Topology;
}

void ID3D11DeviceContext::IAGetInputLayout(ID3D11InputLayout **ppInputLayout)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    if (c->layout)
        c->layout->AddRef();
    *ppInputLayout = c->layout;
}

void ID3D11DeviceContext::IAGetVertexBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer **ppVertexBuffers, UINT *pStrides, UINT *pOffsets)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    for (UINT i = 0; i < NumBuffers; ++i)
    {
        const UINT s = StartSlot + i;
        const bool ok = s < D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT;
        if (ppVertexBuffers)
        {
            ppVertexBuffers[i] = ok ? c->vb[s] : nullptr;
            if (ppVertexBuffers[i])
                ppVertexBuffers[i]->AddRef();
        }
        if (pStrides)
            pStrides[i] = ok ? c->vb_stride[s] : 0;
        if (pOffsets)
            pOffsets[i] = ok ? c->vb_offset[s] : 0;
    }
}

void ID3D11DeviceContext::IAGetIndexBuffer(ID3D11Buffer **pIndexBuffer, DXGI_FORMAT *Format, UINT *Offset)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    if (pIndexBuffer)
    {
        *pIndexBuffer = c->ib;
        if (c->ib)
            c->ib->AddRef();
    }
    if (Format)
        *Format = c->ib_format;
    if (Offset)
        *Offset = c->ib_offset;
}

void ID3D11DeviceContext::IAGetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY *pTopology)
{
    auto lk = static_cast<Context *>(this)->guard();
    *pTopology = impl(this)->topology;
}

// ---- shader stages ------------------------------------------------------------------------------------

namespace
{
    template <class I>
    void set_shader(Context *c, Stage s, I *shader)
    {
        auto lk = c->guard();
        StageState &st = c->stage[size_t(s)];
        ID3D11DeviceChild *child = shader;
        if (st.shader == child)
            return;
        if (child)
            child->AddRef();
        if (st.shader)
            st.shader->Release();
        st.shader = child;
        st.module = shader ? static_cast<Shader<I> *>(shader)->module : nullptr;
        c->dirty |= kShaders;
    }

    template <class I>
    void get_shader(Context *c, Stage s, I **out)
    {
        auto lk = c->guard();
        StageState &st = c->stage[size_t(s)];
        *out = static_cast<I *>(st.shader);
        if (*out)
            (*out)->AddRef();
    }

    void set_cbs(Context *c, Stage s, UINT start, UINT n, ID3D11Buffer *const *bufs)
    {
        auto lk = c->guard();
        StageState &st = c->stage[size_t(s)];
        for (UINT i = 0; i < n && start + i < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT; ++i)
            set_descriptor_ref(st.cb[start + i], bufs ? impl_of<Buffer>(bufs[i]) : nullptr);
    }

    void set_srvs(Context *c, Stage s, UINT start, UINT n, ID3D11ShaderResourceView *const *views)
    {
        auto lk = c->guard();
        StageState &st = c->stage[size_t(s)];
        for (UINT i = 0; i < n && start + i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; ++i)
        {
            ShaderResourceView *v = views ? impl_of<ShaderResourceView>(views[i]) : nullptr;
            if (set_descriptor_ref(st.srv[start + i], v))
                c->mark_srv_dirty(s, start + i); // r__vk_descriptor_skip
            // XR_VK_SCOPE_SYNC: bound while a scope records, read in its epoch; outside one, begin_rendering marks it.
            // A skipped scope must not read what an earlier scope attached since the last barrier: it ends here, and
            // the next draw begins it again behind the barrier (an SRV of a current attachment reads the null view).
            if (v && v->v.img && c->rendering && s != Stage::Compute && scope_sync_env())
            {
                Image *img = v->v.img;
                img->read_epoch = c->sync_epoch;
                if (c->scope_skipped && !c->targets_changed && (img->written_epoch == c->sync_epoch || handed_out(img)) &&
                    !c->is_attachment(img))
                {
                    c->outside_rendering();
                    ++c->stats.sync_resumed;
                }
            }
        }
    }

    void set_samplers(Context *c, Stage s, UINT start, UINT n, ID3D11SamplerState *const *samplers)
    {
        auto lk = c->guard();
        StageState &st = c->stage[size_t(s)];
        for (UINT i = 0; i < n && start + i < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT; ++i)
        {
            SamplerState *sm = samplers ? impl_of<SamplerState>(samplers[i]) : nullptr;
            if (set_descriptor_ref(st.sampler[start + i], sm))
                c->descriptor_dirty[size_t(s)].sampler |= 1u << (start + i); // r__vk_descriptor_skip
        }
    }
} // namespace

void ID3D11DeviceContext::VSSetShader(ID3D11VertexShader *p, ID3D11ClassInstance *const *, UINT)
{
    auto lk = static_cast<Context *>(this)->guard();
    set_shader(impl(this), Stage::Vertex, p);
}
void ID3D11DeviceContext::HSSetShader(ID3D11HullShader *p, ID3D11ClassInstance *const *, UINT)
{
    auto lk = static_cast<Context *>(this)->guard();
    set_shader(impl(this), Stage::Hull, p);
}
void ID3D11DeviceContext::DSSetShader(ID3D11DomainShader *p, ID3D11ClassInstance *const *, UINT)
{
    auto lk = static_cast<Context *>(this)->guard();
    set_shader(impl(this), Stage::Domain, p);
}
void ID3D11DeviceContext::GSSetShader(ID3D11GeometryShader *p, ID3D11ClassInstance *const *, UINT)
{
    auto lk = static_cast<Context *>(this)->guard();
    set_shader(impl(this), Stage::Geometry, p);
}
void ID3D11DeviceContext::PSSetShader(ID3D11PixelShader *p, ID3D11ClassInstance *const *, UINT)
{
    auto lk = static_cast<Context *>(this)->guard();
    set_shader(impl(this), Stage::Pixel, p);
}
void ID3D11DeviceContext::CSSetShader(ID3D11ComputeShader *p, ID3D11ClassInstance *const *, UINT)
{
    auto lk = static_cast<Context *>(this)->guard();
    set_shader(impl(this), Stage::Compute, p);
}
void ID3D11DeviceContext::VSGetShader(ID3D11VertexShader **pp, ID3D11ClassInstance **, UINT *n)
{
    auto lk = static_cast<Context *>(this)->guard();
    get_shader(impl(this), Stage::Vertex, pp);
    if (n)
        *n = 0;
}
void ID3D11DeviceContext::GSGetShader(ID3D11GeometryShader **pp, ID3D11ClassInstance **, UINT *n)
{
    auto lk = static_cast<Context *>(this)->guard();
    get_shader(impl(this), Stage::Geometry, pp);
    if (n)
        *n = 0;
}
void ID3D11DeviceContext::PSGetShader(ID3D11PixelShader **pp, ID3D11ClassInstance **, UINT *n)
{
    auto lk = static_cast<Context *>(this)->guard();
    get_shader(impl(this), Stage::Pixel, pp);
    if (n)
        *n = 0;
}

#define XRVK_STAGE_SETTERS(P, S)                                                                                        \
    void ID3D11DeviceContext::P##SetConstantBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer *const *pp)           \
    {                                                                                                                   \
        set_cbs(impl(this), Stage::S, StartSlot, NumBuffers, pp);                                                       \
    }                                                                                                                   \
    void ID3D11DeviceContext::P##SetShaderResources(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView *const *pp) \
    {                                                                                                                   \
        set_srvs(impl(this), Stage::S, StartSlot, NumViews, pp);                                                        \
    }                                                                                                                   \
    void ID3D11DeviceContext::P##SetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState *const *pp)           \
    {                                                                                                                   \
        set_samplers(impl(this), Stage::S, StartSlot, NumSamplers, pp);                                                 \
    }
XRVK_STAGE_SETTERS(VS, Vertex)
XRVK_STAGE_SETTERS(HS, Hull)
XRVK_STAGE_SETTERS(DS, Domain)
XRVK_STAGE_SETTERS(GS, Geometry)
XRVK_STAGE_SETTERS(PS, Pixel)
XRVK_STAGE_SETTERS(CS, Compute)
#undef XRVK_STAGE_SETTERS

void ID3D11DeviceContext::VSGetConstantBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer **pp)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    for (UINT i = 0; i < NumBuffers; ++i)
    {
        const UINT s = StartSlot + i;
        pp[i] = s < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT ? c->stage[0].cb[s] : nullptr;
        if (pp[i])
            pp[i]->AddRef();
    }
}

void ID3D11DeviceContext::PSGetShaderResources(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView **pp)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    for (UINT i = 0; i < NumViews; ++i)
    {
        const UINT s = StartSlot + i;
        pp[i] = s < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT ? c->stage[size_t(Stage::Pixel)].srv[s] : nullptr;
        if (pp[i])
            pp[i]->AddRef();
    }
}

void ID3D11DeviceContext::PSGetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState **pp)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    for (UINT i = 0; i < NumSamplers; ++i)
    {
        const UINT s = StartSlot + i;
        pp[i] = s < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT ? c->stage[size_t(Stage::Pixel)].sampler[s] : nullptr;
        if (pp[i])
            pp[i]->AddRef();
    }
}

void ID3D11DeviceContext::CSGetShader(ID3D11ComputeShader **pp, ID3D11ClassInstance **, UINT *n)
{
    get_shader(impl(this), Stage::Compute, pp);
    if (n)
        *n = 0;
}

void ID3D11DeviceContext::CSGetConstantBuffers(UINT StartSlot, UINT NumBuffers, ID3D11Buffer **pp)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    for (UINT i = 0; i < NumBuffers; ++i)
    {
        const UINT s = StartSlot + i;
        pp[i] = s < D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT ? c->stage[size_t(Stage::Compute)].cb[s] : nullptr;
        if (pp[i])
            pp[i]->AddRef();
    }
}

void ID3D11DeviceContext::CSGetShaderResources(UINT StartSlot, UINT NumViews, ID3D11ShaderResourceView **pp)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    for (UINT i = 0; i < NumViews; ++i)
    {
        const UINT s = StartSlot + i;
        pp[i] = s < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT ? c->stage[size_t(Stage::Compute)].srv[s] : nullptr;
        if (pp[i])
            pp[i]->AddRef();
    }
}

void ID3D11DeviceContext::CSGetSamplers(UINT StartSlot, UINT NumSamplers, ID3D11SamplerState **pp)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    for (UINT i = 0; i < NumSamplers; ++i)
    {
        const UINT s = StartSlot + i;
        pp[i] = s < D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT ? c->stage[size_t(Stage::Compute)].sampler[s] : nullptr;
        if (pp[i])
            pp[i]->AddRef();
    }
}

void ID3D11DeviceContext::CSGetUnorderedAccessViews(UINT StartSlot, UINT NumUAVs, ID3D11UnorderedAccessView **pp)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    for (UINT i = 0; i < NumUAVs; ++i)
    {
        const UINT s = StartSlot + i;
        pp[i] = s < D3D11_1_UAV_SLOT_COUNT ? c->cs_uav[s] : nullptr;
        if (pp[i])
            pp[i]->AddRef();
    }
}

void ID3D11DeviceContext::CSSetUnorderedAccessViews(UINT StartSlot, UINT NumUAVs, ID3D11UnorderedAccessView *const *pp, const UINT *pUAVInitialCounts)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    if (pUAVInitialCounts)
        for (UINT i = 0; i < NumUAVs; ++i)
            if (pUAVInitialCounts[i] != UINT(-1))
                log_once(c, "! vk: UAV counters are not supported yet%s", "");
    for (UINT i = 0; i < NumUAVs && StartSlot + i < D3D11_1_UAV_SLOT_COUNT; ++i)
        set_descriptor_ref(c->cs_uav[StartSlot + i], pp ? impl_of<UnorderedAccessView>(pp[i]) : nullptr);
}

// ---- rasterizer and output merger -------------------------------------------------------------------

void ID3D11DeviceContext::RSSetState(ID3D11RasterizerState *pRasterizerState)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    set_ref(c->rasterizer, impl_of<RasterizerState>(pRasterizerState));
    c->dirty |= kRaster;
}

void ID3D11DeviceContext::RSGetState(ID3D11RasterizerState **ppRasterizerState)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    *ppRasterizerState = c->rasterizer;
    if (c->rasterizer)
        c->rasterizer->AddRef();
}

void ID3D11DeviceContext::RSSetViewports(UINT NumViewports, const D3D11_VIEWPORT *pViewports)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    c->num_viewports = std::min<UINT>(NumViewports, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
    for (UINT i = 0; i < c->num_viewports; ++i)
        c->viewports[i] = pViewports[i];
    c->dirty |= kViewport;
}

void ID3D11DeviceContext::RSGetViewports(UINT *pNumViewports, D3D11_VIEWPORT *pViewports)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    if (pViewports)
        for (UINT i = 0; i < *pNumViewports && i < c->num_viewports; ++i)
            pViewports[i] = c->viewports[i];
    *pNumViewports = c->num_viewports;
}

void ID3D11DeviceContext::RSSetScissorRects(UINT NumRects, const D3D11_RECT *pRects)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    c->num_scissors = std::min<UINT>(NumRects, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE);
    for (UINT i = 0; i < c->num_scissors; ++i)
        c->scissors[i] = pRects[i];
    c->dirty |= kViewport;
}

void ID3D11DeviceContext::RSGetScissorRects(UINT *pNumRects, D3D11_RECT *pRects)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    if (pRects)
        for (UINT i = 0; i < *pNumRects && i < c->num_scissors; ++i)
            pRects[i] = c->scissors[i];
    *pNumRects = c->num_scissors;
}

void ID3D11DeviceContext::OMSetRenderTargets(UINT NumViews, ID3D11RenderTargetView *const *ppRenderTargetViews, ID3D11DepthStencilView *pDepthStencilView)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    bool changed = c->dsv != pDepthStencilView;
    for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
    {
        RenderTargetView *v = i < NumViews && ppRenderTargetViews ? impl_of<RenderTargetView>(ppRenderTargetViews[i]) : nullptr;
        changed |= c->rtv[i] != v;
        set_ref(c->rtv[i], v);
    }
    set_ref(c->dsv, impl_of<DepthStencilView>(pDepthStencilView));
    if (changed)
        c->targets_changed = true;
}

void ID3D11DeviceContext::OMGetRenderTargets(UINT NumViews, ID3D11RenderTargetView **ppRenderTargetViews, ID3D11DepthStencilView **ppDepthStencilView)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    if (ppRenderTargetViews)
        for (UINT i = 0; i < NumViews; ++i)
        {
            ppRenderTargetViews[i] = i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT ? c->rtv[i] : nullptr;
            if (ppRenderTargetViews[i])
                ppRenderTargetViews[i]->AddRef();
        }
    if (ppDepthStencilView)
    {
        *ppDepthStencilView = c->dsv;
        if (c->dsv)
            c->dsv->AddRef();
    }
}

void ID3D11DeviceContext::OMSetBlendState(ID3D11BlendState *pBlendState, const FLOAT BlendFactor[4], UINT SampleMask)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    set_ref(c->blend, impl_of<BlendState>(pBlendState));
    for (int i = 0; i < 4; ++i)
        c->blend_factor[i] = BlendFactor ? BlendFactor[i] : 1.f;
    c->sample_mask = SampleMask;
    c->dirty |= kBlend | kSamples;
}

void ID3D11DeviceContext::OMGetBlendState(ID3D11BlendState **ppBlendState, FLOAT BlendFactor[4], UINT *pSampleMask)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    if (ppBlendState)
    {
        *ppBlendState = c->blend;
        if (c->blend)
            c->blend->AddRef();
    }
    if (BlendFactor)
        memcpy(BlendFactor, c->blend_factor, sizeof(c->blend_factor));
    if (pSampleMask)
        *pSampleMask = c->sample_mask;
}

void ID3D11DeviceContext::OMSetDepthStencilState(ID3D11DepthStencilState *pDepthStencilState, UINT StencilRef)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    set_ref(c->depth_stencil, impl_of<DepthStencilState>(pDepthStencilState));
    c->stencil_ref = StencilRef;
    c->dirty |= kDepth;
}

void ID3D11DeviceContext::OMGetDepthStencilState(ID3D11DepthStencilState **ppDepthStencilState, UINT *pStencilRef)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    if (ppDepthStencilState)
    {
        *ppDepthStencilState = c->depth_stencil;
        if (c->depth_stencil)
            c->depth_stencil->AddRef();
    }
    if (pStencilRef)
        *pStencilRef = c->stencil_ref;
}

void ID3D11DeviceContext::ClearState()
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    c->outside_rendering();
    set_ref(c->layout, (InputLayout *)nullptr);
    for (auto &b : c->vb)
        set_ref(b, (Buffer *)nullptr);
    set_ref(c->ib, (Buffer *)nullptr);
    for (size_t s = 0; s < size_t(Stage::Count); ++s)
    {
        StageState &st = c->stage[s];
        if (st.shader)
            st.shader->Release();
        st.shader = nullptr;
        st.module = nullptr;
        for (auto &b : st.cb)
            set_ref(b, (Buffer *)nullptr);
        for (auto &v : st.srv)
            set_ref(v, (ShaderResourceView *)nullptr);
        for (auto &v : st.sampler)
            set_ref(v, (SamplerState *)nullptr);
        c->descriptor_dirty[s] = Context::DescriptorDirty{}; // r__vk_descriptor_skip: every slot changed
    }
    for (auto &u : c->cs_uav)
        set_ref(u, (UnorderedAccessView *)nullptr);
    set_ref(c->blend, (BlendState *)nullptr);
    set_ref(c->depth_stencil, (DepthStencilState *)nullptr);
    set_ref(c->rasterizer, (RasterizerState *)nullptr);
    for (auto &r : c->rtv)
        set_ref(r, (RenderTargetView *)nullptr);
    set_ref(c->dsv, (DepthStencilView *)nullptr);
    for (int i = 0; i < 4; ++i)
        c->blend_factor[i] = 1.f;
    c->sample_mask = 0xffffffff;
    c->stencil_ref = 0;
    c->topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    c->num_viewports = c->num_scissors = 0;
    c->targets_changed = true;
    c->dirty = kAll;
}

// ---- draws and dispatches ---------------------------------------------------------------------------

void ID3D11DeviceContext::Draw(UINT VertexCount, UINT StartVertexLocation)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    if (!VertexCount || !c->prepare_draw())
        return;
    vkCmdDraw(core()->cmd(), VertexCount, 1, StartVertexLocation, 0);
}

void ID3D11DeviceContext::DrawIndexed(UINT IndexCount, UINT StartIndexLocation, INT BaseVertexLocation)
{
    DrawIndexedInstanced(IndexCount, 1, StartIndexLocation, BaseVertexLocation, 0);
}

void ID3D11DeviceContext::DrawIndexedInstanced(UINT IndexCountPerInstance, UINT InstanceCount, UINT StartIndexLocation,
                                               INT BaseVertexLocation, UINT StartInstanceLocation)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    if (!IndexCountPerInstance || !InstanceCount || !c->ib || !c->prepare_draw())
        return;
    VkCommandBuffer cb = core()->cmd();
    const VkIndexType type = c->ib_format == DXGI_FORMAT_R32_UINT ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    const VkBuffer b = c->ib->vk();
    const VkDeviceSize off = c->ib->base() + c->ib_offset;
    if (b != c->bound_ib || off != c->bound_ib_offset || type != c->bound_ib_type)
    {
        vkCmdBindIndexBuffer(cb, b, off, type);
        c->bound_ib = b;
        c->bound_ib_offset = off;
        c->bound_ib_type = type;
    }
    vkCmdDrawIndexed(cb, IndexCountPerInstance, InstanceCount, StartIndexLocation, BaseVertexLocation, StartInstanceLocation);
}

// The five uints of D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS are VkDrawIndexedIndirectCommand in the same order.
// A compute pass writes them: Dispatch ends with a full barrier (memory writes -> all reads, the indirect read too).
void ID3D11DeviceContext::DrawIndexedInstancedIndirect(ID3D11Buffer *pBufferForArgs, UINT AlignedByteOffsetForArgs)
{
    static_assert(sizeof(VkDrawIndexedIndirectCommand) == 20, "D3D11 indexed indirect arguments are 5 uints");
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    auto *args = impl_of<Buffer>(pBufferForArgs);
    if (!args || !(args->desc.MiscFlags & D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS) ||
        AlignedByteOffsetForArgs % 4 || AlignedByteOffsetForArgs + 20 > args->desc.ByteWidth)
    {
        log_once(args, "! vk: DrawIndexedInstancedIndirect with an unusable argument buffer%s", "");
        return;
    }
    if (!c->ib || !c->prepare_draw())
        return;
    VkCommandBuffer cb = core()->cmd();
    const VkIndexType type = c->ib_format == DXGI_FORMAT_R32_UINT ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    const VkBuffer b = c->ib->vk();
    const VkDeviceSize off = c->ib->base() + c->ib_offset;
    if (b != c->bound_ib || off != c->bound_ib_offset || type != c->bound_ib_type)
    {
        vkCmdBindIndexBuffer(cb, b, off, type);
        c->bound_ib = b;
        c->bound_ib_offset = off;
        c->bound_ib_type = type;
    }
    vkCmdDrawIndexedIndirect(cb, args->vk(), args->base() + AlignedByteOffsetForArgs, 1, sizeof(VkDrawIndexedIndirectCommand));
}

// D3D11: send the commands recorded so far to the GPU without waiting (the GPU timeline submits its
// post-Present timestamp this way). An open rendering scope ends first, as at the cut in begin_rendering.
void ID3D11DeviceContext::Flush()
{
    auto lk = static_cast<Context *>(this)->guard();
    Core *c = core();
    if (!c || !c->recording)
        return;
    impl(this)->outside_rendering();
    c->flush();
}

void ID3D11DeviceContext::Dispatch(UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    VkCommandBuffer cb = c->outside_rendering();
    if (cb != c->state_cb)
    {
        c->state_cb = cb;
        c->dirty = kAll;
        c->bound_program = c->bound_compute = nullptr;
        c->new_command_buffer_programs();
        // a new command buffer holds no descriptors: the next draw (same program or not) pushes all of them
        c->pushed_program = nullptr;
        std::fill(std::begin(c->bound_vb), std::end(c->bound_vb), VK_NULL_HANDLE);
        c->bound_ib = VK_NULL_HANDLE;
        g_trace.new_command_buffer();
    }
    const Program *p = c->bind_program(cb, true);
    if (!p)
        return;
    full_barrier(cb);
    c->fenced();
    XR_OPT_STAT(count_full_barrier(c->stats, Context::Stats::kBarrierDispatch));
    if (!c->push_descriptors(cb, p, VK_PIPELINE_BIND_POINT_COMPUTE))
        return;
    vkCmdDispatch(cb, ThreadGroupCountX, ThreadGroupCountY, ThreadGroupCountZ);
    full_barrier(cb);
    c->fenced();
    XR_OPT_STAT(count_full_barrier(c->stats, Context::Stats::kBarrierDispatch));
    XR_OPT_STAT(++c->stats.opt.dispatch_calls);
}

void ID3D11DeviceContext::DispatchIndirect(ID3D11Buffer *pBufferForArgs, UINT AlignedByteOffsetForArgs)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    auto *args = impl_of<Buffer>(pBufferForArgs);
    // D3D11 requires the argument buffer to be made with DRAWINDIRECT_ARGS (the Vulkan indirect usage)
    if (!args || !(args->desc.MiscFlags & D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS) ||
        AlignedByteOffsetForArgs % 4 || AlignedByteOffsetForArgs + 12 > args->desc.ByteWidth)
    {
        log_once(args, "! vk: DispatchIndirect with an unusable argument buffer%s", "");
        return;
    }
    VkCommandBuffer cb = c->outside_rendering();
    if (cb != c->state_cb)
    {
        c->state_cb = cb;
        c->dirty = kAll;
        c->bound_program = c->bound_compute = nullptr;
        c->new_command_buffer_programs();
        // a new command buffer holds no descriptors: the next draw (same program or not) pushes all of them
        c->pushed_program = nullptr;
        std::fill(std::begin(c->bound_vb), std::end(c->bound_vb), VK_NULL_HANDLE);
        c->bound_ib = VK_NULL_HANDLE;
        g_trace.new_command_buffer();
    }
    const Program *p = c->bind_program(cb, true);
    if (!p)
        return;
    full_barrier(cb); // also makes compute writes of the arguments visible to the indirect read
    c->fenced();
    XR_OPT_STAT(count_full_barrier(c->stats, Context::Stats::kBarrierDispatch));
    if (!c->push_descriptors(cb, p, VK_PIPELINE_BIND_POINT_COMPUTE))
        return;
    vkCmdDispatchIndirect(cb, args->vk(), args->base() + AlignedByteOffsetForArgs);
    full_barrier(cb);
    c->fenced();
    XR_OPT_STAT(count_full_barrier(c->stats, Context::Stats::kBarrierDispatch));
    XR_OPT_STAT(++c->stats.opt.dispatch_calls);
}

// D3D11 fills the mips below the view's most detailed one from it, in every array slice of the view.
// Here a chain of linear blits, each level from the one above (box filter for halving sizes, like D3D11).
void ID3D11DeviceContext::GenerateMips(ID3D11ShaderResourceView *pShaderResourceView)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    auto *srv = impl_of<ShaderResourceView>(pShaderResourceView);
    Image *img = srv ? srv->v.img : nullptr;
    if (!img || !img->image)
        return;
    const VkImageSubresourceRange &r = srv->v.range;
    const uint32_t base = r.baseMipLevel;
    const uint32_t levels = r.levelCount == VK_REMAINING_MIP_LEVELS ? img->mips - base : r.levelCount;
    const uint32_t layers = r.layerCount == VK_REMAINING_ARRAY_LAYERS ? img->layers - r.baseArrayLayer : r.layerCount;
    if (levels < 2 || base + levels > img->mips)
        return;
    VkFormatProperties fp{};
    vkGetPhysicalDeviceFormatProperties(core()->phys, img->format, &fp);
    const VkFormatFeatureFlags f = fp.optimalTilingFeatures;
    if (!(f & VK_FORMAT_FEATURE_BLIT_SRC_BIT) || !(f & VK_FORMAT_FEATURE_BLIT_DST_BIT))
    {
        log_once(reinterpret_cast<const void *>(uintptr_t(img->format)),
                 "! vk: GenerateMips: the format can't be blitted, mips left as they are%s", "");
        return;
    }
    const VkFilter filter = (f & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    VkCommandBuffer cb = c->outside_rendering();
    transition(cb, img, VK_IMAGE_LAYOUT_GENERAL);
    transfer_barrier(cb, true);
    for (uint32_t m = base + 1; m < base + levels; ++m)
    {
        VkImageBlit b{};
        b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, m - 1, r.baseArrayLayer, layers};
        b.srcOffsets[1] = {int32_t(img->mip_width(m - 1)), int32_t(img->mip_height(m - 1)), int32_t(img->mip_depth(m - 1))};
        b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, m, r.baseArrayLayer, layers};
        b.dstOffsets[1] = {int32_t(img->mip_width(m)), int32_t(img->mip_height(m)), int32_t(img->mip_depth(m))};
        vkCmdBlitImage(cb, img->image, VK_IMAGE_LAYOUT_GENERAL, img->image, VK_IMAGE_LAYOUT_GENERAL, 1, &b, filter);
        // the next level reads this one
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = mb.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        d.memoryBarrierCount = 1;
        d.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cb, &d);
    }
    transfer_done(c, cb);
}

// ---- clears ---------------------------------------------------------------------------------------------

// r__vk_color_clear_sync (xrRender_console.cpp, opt-in, session-only): a ClearRenderTargetView outside the rendering
// scope is fenced by two image barriers on the cleared range instead of the two global transfer barriers. An A/B
// experiment only: applied with the switch on in an XR_VK_AB variant B window, never without XR_VK_AB (and then
// nothing is counted either). Why the narrower dependencies suffice, per eligible clear:
//  - Execution: the barriers keep ALL_COMMANDS on the far side (before: ALL_COMMANDS -> CLEAR, after: CLEAR ->
//    ALL_COMMANDS). The execution dependency of a barrier is not limited by its image, so every earlier command is
//    still ordered before the clear and every later one after it; only the clear stage itself is named instead of
//    all transfer commands, and every other transfer command of the backend has its own barriers on both sides
//    (copies, resolves, mips, buffer and UAV clears, depth clears: transfer_barrier; external records, capture
//    copies: full_barrier; uploads: the closing barrier of the upload command buffer).
//  - Producers (before): any earlier write of the range (attachment writes of an earlier scope, storage writes,
//    transfers) is in srcAccess MEMORY_WRITE of ALL_COMMANDS and made available and visible to the clear's
//    TRANSFER_WRITE; earlier reads only need the execution dependency (write-after-read).
//  - Consumers (after): the clear's TRANSFER_WRITE of the range is made visible to MEMORY_READ | MEMORY_WRITE of
//    ALL_COMMANDS, a superset of every later access (attachments, sampling, storage, transfers, the present pass).
//    Later accesses of other resources never depended on the clear's global barriers: every consumer kind carries
//    its own global barrier in front (rendering scope: full_barrier; dispatch: full_barrier; transfer:
//    transfer_barrier; external: full_barrier; present: transfer_barrier and the present pass's memory barrier).
//    XR_VK_SCOPE_SYNC may skip the scope's barrier; these image barriers do not count as a global one there.
//  - Layout: the image is already GENERAL (no transition is recorded; oldLayout = newLayout = GENERAL).
//  - Ownership: one queue, images in VK_SHARING_MODE_EXCLUSIVE, no queue family transfer (QUEUE_FAMILY_IGNORED).
//  - Aliasing: only D3D11_BIND_RENDER_TARGET images, which get dedicated memory (VMA_ALLOCATION_CREATE_DEDICATED_
//    MEMORY_BIT, vkTexture.cpp); nothing else is bound to that memory, so a barrier on the image covers it.
// Kept on the coarse path: images not yet GENERAL, 3D images (slices counted as layers), images handed out by
// external_image (Image::exported, for the image's life: upscalers, frame generation and scope optics may record
// into other command buffers), ranges outside the image, variant A windows, the switch off, no XR_VK_AB.
namespace xrvk
{
    namespace
    {
        std::atomic<bool> g_color_clear_sync{false};
        std::atomic<bool> g_color_clear_switched{false}; // the switch changed during the current statistics window

        bool clear_sync_ab()
        {
            static const bool ab = getenv("XR_VK_AB") != nullptr;
            return ab;
        }

        enum ColorClearPath : uint32_t
        {
            kClearApplied,     // eligible, image barriers recorded (switch on, XR_VK_AB variant B)
            kClearOff,         // eligible, global barriers because the switch is off or the window runs variant A
            kClearNotGeneral,  // first use: the transition is recorded
            kClearExported,    // handed out by external_image
            kClearUnsupported, // 3D, no device image, not a render target image, range outside the image
            kClearPaths
        };

        // Counts of the current statistics window; logged and reset by color_clear_window_end at the window boundary
        // of "* vk stats" (vkDXGI.cpp frame_stats), so every 600-present window gets a line, clears or not.
        std::atomic<uint64_t> g_clear_counts[kClearPaths]; // zero: static storage, C++20 value-initialising constructor
        uint32_t g_clear_windows = 0; // windows ended; frame_stats only (Present holds the context lock)

        bool image_exported(const Image *img)
        {
            return std::atomic_ref<bool>(const_cast<Image *>(img)->exported).load(std::memory_order_relaxed);
        }

        // Whether a clear outside the rendering scope gets the image barriers. Without XR_VK_AB: never, and nothing
        // is counted. With it: only with the switch on in a variant B window; every clear is counted by its path.
        bool color_clear_scoped(const Image *img, const VkImageSubresourceRange &r)
        {
            if (!clear_sync_ab())
                return false;
            ColorClearPath path;
            if (!img || img->image == VK_NULL_HANDLE || img->usage != D3D11_USAGE_DEFAULT || !(img->bind & D3D11_BIND_RENDER_TARGET) ||
                (img->bind & D3D11_BIND_DEPTH_STENCIL) || img->dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D ||
                r.aspectMask != VK_IMAGE_ASPECT_COLOR_BIT || r.levelCount == 0 || r.layerCount == 0 ||
                r.levelCount == VK_REMAINING_MIP_LEVELS || r.layerCount == VK_REMAINING_ARRAY_LAYERS || r.baseMipLevel >= img->mips ||
                r.levelCount > img->mips - r.baseMipLevel || r.baseArrayLayer >= img->layers || r.layerCount > img->layers - r.baseArrayLayer)
                path = kClearUnsupported;
            else if (img->layout != VK_IMAGE_LAYOUT_GENERAL)
                path = kClearNotGeneral;
            else if (image_exported(img))
                path = kClearExported;
            else if (!core()->ab_b || !g_color_clear_sync.load(std::memory_order_relaxed))
                path = kClearOff;
            else
                path = kClearApplied;
            g_clear_counts[path].fetch_add(1, std::memory_order_relaxed);
            return path == kClearApplied;
        }

        // before: every earlier access of the range -> the clear; after: the clear -> every later access of the range
        void color_clear_barrier(VkCommandBuffer cb, const Image *img, const VkImageSubresourceRange &r, bool before)
        {
            VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            if (before)
            {
                b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT; // reads before the clear need the execution dependency only
                b.dstStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
                b.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            }
            else
            {
                b.srcStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
                b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            }
            b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = img->image;
            b.subresourceRange = r;
            VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            d.imageMemoryBarrierCount = 1;
            d.pImageMemoryBarriers = &b;
            vkCmdPipelineBarrier2(cb, &d);
        }
    } // namespace

    // console side of r__vk_color_clear_sync (xrRender_console.cpp)
    void color_clear_sync(bool on)
    {
        if (g_color_clear_sync.exchange(on, std::memory_order_relaxed) != on)
            g_color_clear_switched.store(true, std::memory_order_relaxed);
    }
    bool color_clear_sync()
    {
        return g_color_clear_sync.load(std::memory_order_relaxed);
    }

    // console side of r__vk_part_draws (xrRender_console.cpp): Context::kPartDraws or Context::kPartDrawsLarge, and
    // the probe naming the competing XR_VK_AB experiments that are on (part_cut_threshold keeps 512 while it names any)
    bool part_draws(uint32_t draws, bool (*competing)(char *names, size_t size))
    {
        if (draws != Context::kPartDraws && draws != Context::kPartDrawsLarge)
            return false;
        g_part_draws_competing.store(competing, std::memory_order_relaxed);
        if (g_part_draws.exchange(draws, std::memory_order_relaxed) != draws)
            g_part_draws_switched.store(true, std::memory_order_relaxed);
        return true;
    }
    uint32_t part_draws()
    {
        return g_part_draws.load(std::memory_order_relaxed);
    }

    // console side of r__vk_descriptor_skip (xrRender_console.cpp), with the probe for competing XR_VK_AB experiments
    // (called with null names to test, with a buffer to name them); takes effect at the next rendering scope
    void descriptor_skip(bool on, bool (*competing)(char *names, size_t size))
    {
        g_descriptor_skip_competing.store(competing, std::memory_order_relaxed);
        if (g_descriptor_skip.exchange(on, std::memory_order_relaxed) != on)
            g_descriptor_skip_switched.store(true, std::memory_order_relaxed);
    }
    bool descriptor_skip()
    {
        return g_descriptor_skip.load(std::memory_order_relaxed);
    }

    // frame_stats (vkDXGI.cpp), every 600 presents before the statistics reset and A/B flip.
    void scope_sync_window_end(const Context::Stats &s)
    {
        if (g_draw_fast.enabled && (!g_draw_fast.ab || core()->ab_b))
        {
            DrawFastPath &f = g_draw_fast;
            const double percent = f.fast + f.full ? 100.0 / double(f.fast + f.full) : 0.0;
            log("* vk draw fastpath: desc fast %.1f%%, full %.1f%%, vb checks saved %.0f/frame",
                f.fast * percent, f.full * percent, f.saved / 600.0);
            f.fast = f.full = f.saved = 0;
            f.active = false; // the next scope samples the new variant
        }
        if (scope_sync_env())
            log("* vk scope sync: %llu scopes, %llu barriers skipped, %llu resumed for RAW", (unsigned long long)s.sync_scopes,
                (unsigned long long)s.sync_skipped, (unsigned long long)s.sync_resumed);
    }

    // frame_stats (vkDXGI.cpp), at the end of every 600-present window and before XR_VK_AB flips the variant (Present
    // holds the context lock, as begin_rendering does): one line per window with its exact automatic cuts, then a
    // reset. "mixed" marks a window in which the switch changed; the first window also holds the cuts from startup.
    // Threshold: the thresholds the window's cuts ran at. "1024 blocked" counts variant B threshold queries that kept
    // 512 because a competing experiment was on (named), so the window does not test 1024 in isolation.
    void part_draws_window_end(bool variant_b)
    {
        if (!part_draws_ab())
            return;
        PartCutWindow &w = g_part_cuts;
        const bool mixed = g_part_draws_switched.exchange(false, std::memory_order_relaxed);
        const bool first = w.ended++ == 0;
        char range[64] = "-";
        if (w.cuts)
            snprintf(range, sizeof(range), "%.1f (min %u, max %u)", double(w.draws) / double(w.cuts), w.min_draws, w.max_draws);
        const char *applied = w.thresholds == 3 ? "512 and 1024" : w.thresholds == 2 ? "1024" : w.thresholds == 1 ? "512" : "-";
        char setting[48];
        if (mixed)
            snprintf(setting, sizeof(setting), "mixed (changed in the window)");
        else
            snprintf(setting, sizeof(setting), "%u", g_part_draws.load(std::memory_order_relaxed));
        char blocked[160] = "0";
        if (w.blocked)
            snprintf(blocked, sizeof(blocked), "%llu queries kept 512 (competing: %s)", (unsigned long long)w.blocked, w.blockers);
        log("* vk part draws: window %u, variant %s, r__vk_part_draws %s%s | automatic cuts %llu at threshold %s, "
            "draws per cut part %s | 1024 blocked: %s",
            w.ended, variant_b ? "B" : "A", setting, first ? " (first window: includes startup)" : "", (unsigned long long)w.cuts,
            applied, range, blocked);
        w.cuts = w.draws = w.blocked = 0;
        w.min_draws = UINT32_MAX;
        w.max_draws = 0;
        w.thresholds = 0;
        w.blockers[0] = 0;
    }

    // frame_stats (vkDXGI.cpp), at the end of every 600-present window and before XR_VK_AB flips the variant: one
    // line per window with its counts. "mixed" marks a window in which the switch changed; the first window also
    // holds the clears from startup (loading) before the first present.
    void color_clear_window_end(bool variant_b)
    {
        if (!clear_sync_ab())
            return;
        uint64_t n[kClearPaths];
        uint64_t total = 0;
        for (uint32_t i = 0; i < kClearPaths; ++i)
        {
            n[i] = g_clear_counts[i].exchange(0, std::memory_order_relaxed);
            total += n[i];
        }
        const bool mixed = g_color_clear_switched.exchange(false, std::memory_order_relaxed);
        const bool first = g_clear_windows++ == 0;
        log("* vk color clear sync: window %u, variant %s, r__vk_color_clear_sync %s%s | %llu color clears outside "
            "rendering, %llu eligible, %llu on image barriers (%llu global transfer barriers avoided) | global barriers: "
            "eligible while off %llu, not GENERAL %llu, external %llu, unsupported %llu",
            g_clear_windows, variant_b ? "B" : "A", mixed ? "mixed (changed in the window)" : color_clear_sync() ? "1" : "0",
            first ? " (first window: includes startup)" : "", (unsigned long long)total,
            (unsigned long long)(n[kClearApplied] + n[kClearOff]), (unsigned long long)n[kClearApplied],
            (unsigned long long)(2 * n[kClearApplied]), (unsigned long long)n[kClearOff], (unsigned long long)n[kClearNotGeneral],
            (unsigned long long)n[kClearExported], (unsigned long long)n[kClearUnsupported]);
    }
} // namespace xrvk

void ID3D11DeviceContext::ClearRenderTargetView(ID3D11RenderTargetView *pRenderTargetView, const FLOAT ColorRGBA[4])
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    auto *v = impl_of<RenderTargetView>(pRenderTargetView);
    if (!v)
        return;
    VkClearColorValue cv;
    memcpy(cv.float32, ColorRGBA, sizeof(cv.float32));
    // inside the current rendering scope: clear the attachment without ending the scope
    for (uint32_t i = 0; c->rendering && !c->targets_changed && i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        if (c->current_rtv[i] == v)
        {
            VkClearAttachment a{VK_IMAGE_ASPECT_COLOR_BIT, i, {}};
            a.clearValue.color = cv;
            const VkClearRect r{{{0, 0}, v->v.extent}, 0, v->v.range.layerCount};
            vkCmdClearAttachments(core()->cmd(), 1, &a, 1, &r);
            return;
        }
    VkCommandBuffer cb = c->outside_rendering();
    // decided before the transition: an image that needs one keeps the coarse path
    if (color_clear_scoped(v->v.img, v->v.range))
    {
        color_clear_barrier(cb, v->v.img, v->v.range, true);
        vkCmdClearColorImage(cb, v->v.img->image, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &v->v.range);
        color_clear_barrier(cb, v->v.img, v->v.range, false);
        XR_OPT_STAT(++c->stats.opt.clears_outside);
        return;
    }
    transition(cb, v->v.img, VK_IMAGE_LAYOUT_GENERAL);
    transfer_barrier(cb, true);
    vkCmdClearColorImage(cb, v->v.img->image, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &v->v.range);
    transfer_done(c, cb);
    XR_OPT_STAT(++c->stats.opt.clears_outside);
}

void ID3D11DeviceContext::ClearUnorderedAccessViewUint(ID3D11UnorderedAccessView *pUnorderedAccessView, const UINT Values[4])
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    auto *v = impl_of<UnorderedAccessView>(pUnorderedAccessView);
    if (!v)
        return;
    VkCommandBuffer cb = c->outside_rendering();
    if (!v->v.img)
    {
        // D3D11 clears buffer UAVs element-wise; vkCmdFillBuffer repeats one 32-bit word, exact for
        // the 32-bit single-channel and raw views the renderer creates.
        if (!v->v.buffer)
            return;
        if (v->desc.Format != DXGI_FORMAT_UNKNOWN && v->desc.Format != DXGI_FORMAT_R32_UINT &&
            v->desc.Format != DXGI_FORMAT_R32_SINT && v->desc.Format != DXGI_FORMAT_R32_FLOAT &&
            v->desc.Format != DXGI_FORMAT_R32_TYPELESS)
            log_once(c, "! vk: ClearUnorderedAccessViewUint on a multi-channel buffer view clears with the first value%s", "");
        transfer_barrier(cb, true);
        vkCmdFillBuffer(cb, v->v.buffer->vk(), v->v.buffer->base() + v->v.offset, v->v.size, Values[0]);
        transfer_done(c, cb);
        XR_OPT_STAT(++c->stats.opt.clears_outside);
        return;
    }
    // the bits go in unconverted, as in D3D11; float formats read them as float32
    VkClearColorValue cv;
    memcpy(cv.uint32, Values, sizeof(cv.uint32));
    transition(cb, v->v.img, VK_IMAGE_LAYOUT_GENERAL);
    transfer_barrier(cb, true);
    vkCmdClearColorImage(cb, v->v.img->image, VK_IMAGE_LAYOUT_GENERAL, &cv, 1, &v->v.range);
    transfer_done(c, cb);
    XR_OPT_STAT(++c->stats.opt.clears_outside);
}

void ID3D11DeviceContext::ClearDepthStencilView(ID3D11DepthStencilView *pDepthStencilView, UINT ClearFlags, FLOAT Depth, UINT8 Stencil)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    auto *v = impl_of<DepthStencilView>(pDepthStencilView);
    if (!v)
        return;
    VkImageAspectFlags aspect = 0;
    if (ClearFlags & D3D11_CLEAR_DEPTH)
        aspect |= v->v.range.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT;
    if (ClearFlags & D3D11_CLEAR_STENCIL)
        aspect |= v->v.range.aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!aspect)
        return;
    const VkClearDepthStencilValue dv{Depth, Stencil};
    if (c->rendering && !c->targets_changed && c->current_dsv == v)
    {
        VkClearAttachment a{aspect, 0, {}};
        a.clearValue.depthStencil = dv;
        const VkClearRect r{{{0, 0}, v->v.extent}, 0, v->v.range.layerCount};
        vkCmdClearAttachments(core()->cmd(), 1, &a, 1, &r);
        return;
    }
    VkCommandBuffer cb = c->outside_rendering();
    transition(cb, v->v.img, VK_IMAGE_LAYOUT_GENERAL);
    transfer_barrier(cb, true);
    VkImageSubresourceRange range = v->v.range;
    range.aspectMask = aspect;
    vkCmdClearDepthStencilImage(cb, v->v.img->image, VK_IMAGE_LAYOUT_GENERAL, &dv, 1, &range);
    transfer_done(c, cb);
    XR_OPT_STAT(++c->stats.opt.clears_outside);
}

// ---- copies -------------------------------------------------------------------------------------------

namespace
{
    // copies whole subresources src_sub -> dst_sub (or a box of it) between two images / staging memory
    // D3D11 copies only between formats of one size class (CopyResource/CopySubresourceRegion) and drops
    // other copies (a debug-layer error); Vulkan's are undefined. Drop them too, and name the caller once.
    bool copy_formats_compatible(const Image *dst, const Image *src, const void *caller)
    {
        auto size_of = [](DXGI_FORMAT f)
        {
            const auto df = xr_dds::Format(f);
            return xr_dds::is_block_compressed(df) ? xr_dds::block_bytes(df) * 8 : xr_dds::bits_per_pixel(df);
        };
        // texel block sizes, as Vulkan's size-compatibility rule (BC1 and R32G32_UINT are both 64 bits)
        const uint32_t ds = size_of(dst->dxgi), ss = size_of(src->dxgi);
        if (!ds || !ss || ds == ss)
            return true; // a format the table does not know is left to the copy as before
        char text[160];
        snprintf(text, sizeof(text), "DXGI format %u -> %u, called from %p", unsigned(src->dxgi), unsigned(dst->dxgi), caller);
        log_once(caller, "! vk: dropped a copy between incompatible formats (%s)", text);
        return false;
    }

    void copy_image_region(VkCommandBuffer cb, Image *dst, UINT dst_sub, int32_t dx, int32_t dy, int32_t dz, Image *src, UINT src_sub,
                           const D3D11_BOX *box)
    {
        if (dst->mapped)
            dst->copied = core()->recording_value();
        if (src->mapped && src->alloc) // the CPU's writes into non-coherent staging memory reach the GPU (no-op when coherent)
            vmaFlushAllocation(core()->vma, src->alloc, 0, VK_WHOLE_SIZE);
        const uint32_t sm = src_sub % src->mips, sl = src_sub / src->mips, dm = dst_sub % dst->mips, dl = dst_sub / dst->mips;
        VkOffset3D so{0, 0, 0};
        VkExtent3D ext{src->mip_width(sm), src->mip_height(sm), src->mip_depth(sm)};
        if (box)
        {
            so = {int32_t(box->left), int32_t(box->top), int32_t(box->front)};
            ext = {box->right - box->left, box->bottom - box->top, box->back - box->front};
        }
        if (src->image && dst->image)
        {
            VkImageCopy r{{src->copy_aspect(), sm, sl, 1}, so, {dst->copy_aspect(), dm, dl, 1}, {dx, dy, dz}, ext};
            vkCmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        }
        else if (src->image && dst->staging) // GPU -> CPU readback (whole subresource)
        {
            VkBufferImageCopy r{};
            r.bufferOffset = dst->sub_offset[dst_sub];
            r.imageSubresource = {src->copy_aspect() & ~VK_IMAGE_ASPECT_STENCIL_BIT, sm, sl, 1};
            r.imageOffset = so;
            r.imageExtent = ext;
            vkCmdCopyImageToBuffer(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->staging, 1, &r);
        }
        else if (!src->host.empty() && dst->image) // CPU -> GPU from process memory: through a GPU-visible copy
        {
            Core *c = core();
            const VkDeviceSize size = VkDeviceSize(src->sub_pitch[src_sub]) * src->sub_rows[src_sub] * src->mip_depth(sm);
            const uint8_t *data = src->host.data() + src->sub_offset[src_sub];
            VkBuffer buffer;
            VkDeviceSize offset = 0;
            if (size <= (256u << 10))
            {
                const Slice s = c->heap->alloc(size);
                memcpy(s.ptr, data, size);
                buffer = s.buffer;
                offset = s.offset;
                c->heap->release(s, c->recording_value());
            }
            else
            {
                // large textures get a buffer of their own, freed after the copy: keeps the host heap from
                // growing by the size of the largest burst of first uses
                VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
                bi.size = size;
                bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
                VmaAllocationCreateInfo ai{};
                ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
                ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
                VmaAllocation a;
                VmaAllocationInfo info{};
                XRVK_CHECK(vmaCreateBuffer(c->vma, &bi, &ai, &buffer, &a, &info));
                memcpy(info.pMappedData, data, size);
                c->defer([c, buffer, a] { vmaDestroyBuffer(c->vma, buffer, a); });
            }
            VkBufferImageCopy r{};
            r.bufferOffset = offset;
            r.imageSubresource = {dst->copy_aspect() & ~VK_IMAGE_ASPECT_STENCIL_BIT, dm, dl, 1};
            r.imageOffset = {dx, dy, dz};
            r.imageExtent = ext;
            vkCmdCopyBufferToImage(cb, buffer, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        }
        else if (src->staging && dst->image) // CPU -> GPU
        {
            VkBufferImageCopy r{};
            r.bufferOffset = src->sub_offset[src_sub];
            r.imageSubresource = {dst->copy_aspect() & ~VK_IMAGE_ASPECT_STENCIL_BIT, dm, dl, 1};
            r.imageOffset = {dx, dy, dz};
            r.imageExtent = ext;
            vkCmdCopyBufferToImage(cb, src->staging, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
        }
        else
            log("! vk: copy between two staging textures is not supported");
    }

    void copy_buffer_region(VkCommandBuffer cb, Buffer *dst, UINT dx, Buffer *src, const D3D11_BOX *box)
    {
        const UINT begin = box ? box->left : 0, end = box ? box->right : src->desc.ByteWidth;
        if (end <= begin || dx + (end - begin) > dst->desc.ByteWidth)
            return;
        if (dst->mapped)
            dst->copied = core()->recording_value();
        if (src->mapped && src->alloc) // the CPU's writes into non-coherent staging memory reach the GPU (no-op when coherent)
            vmaFlushAllocation(core()->vma, src->alloc, 0, VK_WHOLE_SIZE);
        const VkBuffer sb = src->dynamic() ? src->slice.buffer : src->buffer, db = dst->buffer;
        if (!db)
        {
            log("! vk: copies into dynamic buffers are not supported (D3D11 forbids them too)");
            return;
        }
        VkBufferCopy r{src->base() + begin, dx, end - begin};
        vkCmdCopyBuffer(cb, sb, db, 1, &r);
    }
} // namespace

void ID3D11DeviceContext::CopyResource(ID3D11Resource *pDstResource, ID3D11Resource *pSrcResource)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    if (!pDstResource || !pSrcResource || pDstResource->xrvk_dimension != pSrcResource->xrvk_dimension)
        return;
    if (pDstResource->xrvk_dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
    {
        // First use of a staged texture (ProcessStaging): the engine creates a sampled-only texture and copies
        // the staging data in mid-frame. Recorded here, that ended the open rendering scope and drained the GPU
        // twice. The destination was created in this frame and nothing could have written it, so the copy goes
        // to the upload command buffer, which runs before this frame's commands, as init_image's uploads do.
        Image *dst = image_of(pDstResource), *src = image_of(pSrcResource);
        Core *core_ = core();
        if (dst && src && dst->image && !src->host.empty() && dst->bind == D3D11_BIND_SHADER_RESOURCE &&
            dst->created == core_->recording_value() && dst->subresources() == src->subresources() &&
            copy_formats_compatible(dst, src, __builtin_return_address(0)))
        {
            std::lock_guard<std::mutex> g(core_->upload_lock);
            VkCommandBuffer ucb = core_->upload_cmd();
            for (uint32_t s = 0; s < dst->subresources(); ++s)
                copy_image_region(ucb, dst, s, 0, 0, 0, src, s, nullptr);
            static std::atomic<uint32_t> uploads{0};
            const uint32_t n = ++uploads;
            if ((n & (n - 1)) == 0) // 1, 2, 4, 8...: shows the path is taken without flooding the log
                log("* vk: %u first-use texture copies recorded on the upload command buffer", n);
            return;
        }
    }
    VkCommandBuffer cb = c->outside_rendering();
    transfer_barrier(cb, true);
    if (pDstResource->xrvk_dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
        copy_buffer_region(cb, static_cast<Buffer *>(pDstResource), 0, static_cast<Buffer *>(pSrcResource), nullptr);
    else
    {
        Image *dst = image_of(pDstResource), *src = image_of(pSrcResource);
        if (!copy_formats_compatible(dst, src, __builtin_return_address(0)))
        {
            transfer_done(c, cb);
            return;
        }
        transition(cb, dst, VK_IMAGE_LAYOUT_GENERAL);
        transition(cb, src, VK_IMAGE_LAYOUT_GENERAL);
        const uint32_t n = std::min(dst->subresources(), src->subresources());
        for (uint32_t s = 0; s < n; ++s)
            copy_image_region(cb, dst, s, 0, 0, 0, src, s, nullptr);
    }
    transfer_done(c, cb);
}

void ID3D11DeviceContext::CopySubresourceRegion(ID3D11Resource *pDstResource, UINT DstSubresource, UINT DstX, UINT DstY, UINT DstZ,
                                                ID3D11Resource *pSrcResource, UINT SrcSubresource, const D3D11_BOX *pSrcBox)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    if (!pDstResource || !pSrcResource)
        return;
    VkCommandBuffer cb = c->outside_rendering();
    transfer_barrier(cb, true);
    if (pDstResource->xrvk_dimension == D3D11_RESOURCE_DIMENSION_BUFFER && pSrcResource->xrvk_dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
        copy_buffer_region(cb, static_cast<Buffer *>(pDstResource), DstX, static_cast<Buffer *>(pSrcResource), pSrcBox);
    else if (Image *dst = image_of(pDstResource), *src = image_of(pSrcResource); dst && src && DstSubresource < dst->subresources() &&
                                                                                 SrcSubresource < src->subresources() &&
                                                                                 copy_formats_compatible(dst, src, __builtin_return_address(0)))
    {
        transition(cb, dst, VK_IMAGE_LAYOUT_GENERAL);
        transition(cb, src, VK_IMAGE_LAYOUT_GENERAL);
        copy_image_region(cb, dst, DstSubresource, int32_t(DstX), int32_t(DstY), int32_t(DstZ), src, SrcSubresource, pSrcBox);
    }
    transfer_done(c, cb);
}

void ID3D11DeviceContext::ResolveSubresource(ID3D11Resource *pDstResource, UINT DstSubresource, ID3D11Resource *pSrcResource, UINT SrcSubresource,
                                             DXGI_FORMAT)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    Image *dst = image_of(pDstResource), *src = image_of(pSrcResource);
    if (!dst || !src || !dst->image || !src->image)
        return;
    VkCommandBuffer cb = c->outside_rendering();
    transfer_barrier(cb, true);
    transition(cb, dst, VK_IMAGE_LAYOUT_GENERAL);
    transition(cb, src, VK_IMAGE_LAYOUT_GENERAL);
    const uint32_t sm = SrcSubresource % src->mips, dm = DstSubresource % dst->mips;
    if (src->samples > 1)
    {
        VkImageResolve r{{VK_IMAGE_ASPECT_COLOR_BIT, sm, SrcSubresource / src->mips, 1}, {}, {VK_IMAGE_ASPECT_COLOR_BIT, dm, DstSubresource / dst->mips, 1}, {}, {src->mip_width(sm), src->mip_height(sm), 1}};
        vkCmdResolveImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    }
    else // D3D11 also accepts a single-sampled source (plain copy)
        copy_image_region(cb, dst, DstSubresource, 0, 0, 0, src, SrcSubresource, nullptr);
    transfer_done(c, cb);
}

void ID3D11DeviceContext::UpdateSubresource(ID3D11Resource *pDstResource, UINT DstSubresource, const D3D11_BOX *pDstBox, const void *pSrcData,
                                            UINT SrcRowPitch, UINT SrcDepthPitch)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    if (!pDstResource)
        return;
    if (pDstResource->xrvk_dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
        update_buffer(c, static_cast<Buffer *>(pDstResource), pDstBox, pSrcData);
    else if (Image *img = image_of(pDstResource))
        update_texture(c, img, DstSubresource, pDstBox, pSrcData, SrcRowPitch, SrcDepthPitch);
}

HRESULT ID3D11DeviceContext::Map(ID3D11Resource *pResource, UINT Subresource, D3D11_MAP MapType, UINT MapFlags, D3D11_MAPPED_SUBRESOURCE *pMappedResource)
{
    auto lk = static_cast<Context *>(this)->guard();
    auto *c = impl(this);
    if (!pResource || !pMappedResource)
        return E_INVALIDARG;
    if (pResource->xrvk_dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
        return Subresource == 0 ? map_buffer(c, static_cast<Buffer *>(pResource), MapType, MapFlags, pMappedResource) : E_INVALIDARG;
    Image *img = image_of(pResource);
    return img ? map_texture(c, img, Subresource, MapType, MapFlags, pMappedResource) : E_INVALIDARG;
}

void ID3D11DeviceContext::Unmap(ID3D11Resource *pResource, UINT Subresource)
{
    // buffers and staging memory are persistently mapped and coherent: nothing to do, and no lock (one Unmap per
    // constant buffer update made the lock ~2 % of the render thread in a crowded scene). The dimension never changes.
    if (!pResource || pResource->xrvk_dimension == D3D11_RESOURCE_DIMENSION_BUFFER)
        return;
    auto lk = static_cast<Context *>(this)->guard();
    if (Image *img = image_of(pResource))
        unmap_texture(impl(this), img, Subresource);
}

// copy_image_regions / copy_depth_regions. depth_only: between two depth(-stencil) images only the depth aspect is
// copied (a D24S8 atlas is D32S8 on many GPUs: the stencil plane is a second copy the light shadow cache never reads).
static void copy_regions(ID3D11DeviceContext *context, const xrvk::ImageRegionCopy *copies, uint32_t count, bool depth_only,
                         const void *caller)
{
    if (!context || !copies || !count)
        return;
    auto *c = impl(context);
    auto lk = c->guard();
    VkCommandBuffer cb = c->outside_rendering();
    transfer_barrier(cb, true);
    for (uint32_t i = 0; i < count; ++i)
    {
        const xrvk::ImageRegionCopy &r = copies[i];
        Image *dst = r.dst ? image_of(r.dst) : nullptr, *src = r.src ? image_of(r.src) : nullptr;
        if (!dst || !src || !dst->image || !src->image || !r.width || !r.height || !copy_formats_compatible(dst, src, caller))
            continue;
        transition(cb, dst, VK_IMAGE_LAYOUT_GENERAL);
        transition(cb, src, VK_IMAGE_LAYOUT_GENERAL);
        if (depth_only && (src->copy_aspect() & VK_IMAGE_ASPECT_DEPTH_BIT) && (dst->copy_aspect() & VK_IMAGE_ASPECT_DEPTH_BIT))
        {
            const VkImageCopy region{{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, {int32_t(r.src_x), int32_t(r.src_y), 0},
                                     {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, {int32_t(r.dst_x), int32_t(r.dst_y), 0},
                                     {r.width, r.height, 1}};
            vkCmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
            continue;
        }
        const D3D11_BOX box{r.src_x, r.src_y, 0, r.src_x + r.width, r.src_y + r.height, 1};
        copy_image_region(cb, dst, 0, int32_t(r.dst_x), int32_t(r.dst_y), 0, src, 0, &box);
    }
    transfer_done(c, cb);
}

void xrvk::copy_image_regions(ID3D11DeviceContext *context, const ImageRegionCopy *copies, uint32_t count)
{
    copy_regions(context, copies, count, false, __builtin_return_address(0));
}

namespace xrvk
{
    // lights_render.cpp (light_smap_cache) declares it itself: vkExternal.h stays as it is. copy_image_regions with
    // the depth aspect only between depth-stencil images (stencil left as it was in the destination).
    void copy_depth_regions(ID3D11DeviceContext *context, const ImageRegionCopy *copies, uint32_t count);
    void copy_depth_regions(ID3D11DeviceContext *context, const ImageRegionCopy *copies, uint32_t count)
    {
        copy_regions(context, copies, count, true, __builtin_return_address(0));
    }
} // namespace xrvk

uint64_t xrvk::image_memory_bytes(ID3D11Resource *texture)
{
    Image *img = texture ? image_of(texture) : nullptr;
    Core *c = core();
    if (!img || !img->image || !img->alloc || !c)
        return 0;
    VmaAllocationInfo info{};
    vmaGetAllocationInfo(c->vma, img->alloc, &info);
    return uint64_t(info.size);
}

bool xrvk::external_image(ID3D11Resource *texture, xrvk::ExternalImage &out)
{
    Image *img = image_of(texture);
    if (!img || img->dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D || img->image == VK_NULL_HANDLE || img->layers != 1)
        return false;
    // r__vk_color_clear_sync: its clears keep the global barriers for the rest of the image's life
    std::atomic_ref<bool>(img->exported).store(true, std::memory_order_relaxed);
    out.image = img->image;
    out.format = img->format;
    out.width = img->width;
    out.height = img->height;
    out.aspect = (img->copy_aspect() & VK_IMAGE_ASPECT_DEPTH_BIT) ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    return true;
}

void xrvk::record_external(ID3D11DeviceContext *context, ID3D11Resource *const *textures, uint32_t count,
                           const std::function<void(VkCommandBuffer)> &record)
{
    auto *c = impl(context);
    auto lk = c->guard();
    VkCommandBuffer cb = c->outside_rendering();
    for (uint32_t i = 0; i < count; ++i)
        if (Image *img = image_of(textures[i]); img && img->image != VK_NULL_HANDLE)
            transition(cb, img, VK_IMAGE_LAYOUT_GENERAL);
    full_barrier(cb);
    record(cb);
    full_barrier(cb);
    c->fenced();
    XR_OPT_STAT(count_full_barrier(c->stats, Context::Stats::kBarrierExternal));
    XR_OPT_STAT(count_full_barrier(c->stats, Context::Stats::kBarrierExternal));
    XR_OPT_STAT(++c->stats.opt.external_records);
    // as for a new command buffer (Dispatch): everything is bound and pushed again by the next draw or dispatch
    c->state_cb = VK_NULL_HANDLE;
}

