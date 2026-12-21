// Vulkan core of xrRender_VK (ADR 0001): instance, GPU, device, VMA, per-frame command recording.
// Independent of the engine (xrVK_core library) so it can be tested on its own (tests/vk_smoke.cpp).
#pragma once
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <vector>

#include <vulkan/vulkan.h>
#include <vk_mem_alloc.h>

struct VmaAllocator_T;
struct VmaAllocation_T;
typedef VmaAllocator_T *VmaAllocator;
typedef VmaAllocation_T *VmaAllocation;

// XR_OPT_STATS (vkObjects.h; undefined counts as 0 here, the header must not define it: xr_overlay_stats.h tests
// #ifdef) adds diagnostic counters to Core, changing its layout, so it must be defined globally.

namespace xrvk
{
    // Log sink; the renderer points it at the engine log (Msg), the default writes to stderr.
    using LogFn = void (*)(const char *line);
    void set_log(LogFn fn);
    void log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
    // Unrecoverable backend error (bad VkResult, missing hardware feature): logs and aborts.
    [[noreturn]] void fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
    // "VK_ERROR_DEVICE_LOST" and the like; for a failed call, what the player can do about it (or "")
    const char *result_name(VkResult r);
    const char *result_hint(VkResult r);

#define XRVK_CHECK(expr)                                                                                       \
    do                                                                                                         \
    {                                                                                                          \
        const VkResult r_ = (expr);                                                                            \
        if (r_ != VK_SUCCESS)                                                                                  \
            ::xrvk::fail("%s failed: %s (%d) at %s:%d%s", #expr, ::xrvk::result_name(r_), int(r_), __FILE__, __LINE__, \
                         ::xrvk::result_hint(r_));                                                             \
    } while (0)

    constexpr uint32_t kFramesInFlight = 3;

    // A frame slot. A frame's commands may be submitted in several parts (flush() mid-frame lets the GPU
    // start early): each part is one command buffer of the slot's pool, reset together in next_frame().
    struct Frame
    {
        static constexpr uint32_t kTimedParts = 32; // parts with GPU timestamps (the rest is not timed)
        VkCommandPool pool = VK_NULL_HANDLE;
        std::vector<VkCommandBuffer> cmds; // allocated on demand, reused every use of the slot
        uint32_t used = 0;                 // command buffers begun since the slot was reset
        uint64_t done_value = 0;           // timeline value signalled by the slot's last submitted part
        VkQueryPool timestamps = VK_NULL_HANDLE; // (start, end) per timed part
        uint32_t timed = 0;                      // parts whose two timestamps were written
        // r__gpu_pass_stats (GpuPasses): one timestamp per pass boundary, pass_keys[i] = the label of the interval
        // starting at timestamp i (GpuPasses::kEnd: the part ends there). The pool exists once the stats were on.
        VkQueryPool pass_ts = VK_NULL_HANDLE;
        std::vector<uint16_t> pass_keys;
        bool pass_open = false;      // the last timestamp of the recording part starts an interval
        bool pass_overflow = false;  // more than GpuPasses::kMarks boundaries: the frame is not counted
        bool pass_frame_end = false; // the slot's use ended with a presented frame (not flush_and_wait mid-frame)
    };

    // r__gpu_pass_stats: GPU time per named render pass. The renderer brackets passes with gpu_pass_begin/end on its
    // render thread; passes nest and are reported by path ("sun/smap"), each with the time outside its children, and
    // a pass with children also as a group total. A boundary records nothing itself: the next command buffer request
    // (Core::cmd(), made under the context lock by every recording call) first writes one ALL_COMMANDS timestamp. So a
    // frame's timestamps are in command stream order and its intervals never overlap; time with no pass open is
    // "(unmarked)". A part's first timestamp waits for the previous submission, so idle time between parts is not
    // counted. Read back without waiting when the frame slot is reused (next_frame() already waited for it); the slots
    // of one presented frame (flush_and_wait splits a frame over several) are summed into one sample, and every 600
    // samples one "* vk gpu passes:" line goes to the log.
    // Off (the default): no query pool, no timestamp; a boundary is one test of a plain bool (inline below) and
    // Core::cmd() tests one more.
    void gpu_pass_stats(bool on); // the console command; may run before the device exists
    bool gpu_pass_stats();
    // Once per CRender::Render, on the render thread: takes the console switch over for this frame and closes every
    // pass left open (the pass spanning the end of the previous frame). The switch changes only here, so the
    // begin/end calls of one frame always pair.
    void gpu_pass_frame();
    namespace gpu_pass_detail
    {
        extern bool active; // render thread only (gpu_pass_frame)
        void begin(const char *name);
        void end();
    } // namespace gpu_pass_detail
    // name: a string that outlives the pass (a literal)
    inline void gpu_pass_begin(const char *name)
    {
        if (gpu_pass_detail::active)
            gpu_pass_detail::begin(name);
    }
    inline void gpu_pass_end()
    {
        if (gpu_pass_detail::active)
            gpu_pass_detail::end();
    }
    struct GpuPassScope
    {
        explicit GpuPassScope(const char *name)
        {
            gpu_pass_begin(name);
        }
        ~GpuPassScope()
        {
            gpu_pass_end();
        }
        GpuPassScope(const GpuPassScope &) = delete;
        GpuPassScope &operator=(const GpuPassScope &) = delete;
    };
    struct GpuPasses
    {
        static constexpr uint32_t kMarks = 1024; // timestamps per frame slot
        static constexpr uint32_t kKeys = 192;   // labels; 0: no pass open, 1: every label past kKeys
        static constexpr uint32_t kLabel = 64;   // a path longer than this is cut
        static constexpr uint16_t kEnd = 0xffff;
        static constexpr int kDepth = 8;         // deeper passes count to their ancestor at this depth
        static constexpr uint32_t kWindow = 600; // presented frames per log line
        std::atomic<bool> on{false};             // timestamps are written; changed at a frame end in next_frame()
        // render thread: the open passes and the labels made of them. A label is its parent's key and a name.
        uint16_t stack[kDepth + 1] = {}; // stack[d]: key of the open path of depth d (stack[0] = 0)
        int depth = 0;
        const char *names[kKeys] = {};
        uint16_t parent[kKeys] = {};
        char labels[kKeys][kLabel] = {};
        std::atomic<uint32_t> count{0};
        std::atomic<uint32_t> key{0};   // label of the innermost open pass
        std::atomic<bool> dirty{false}; // key changed since the last timestamp
        // next_frame: the presented frame being summed from its slots, and the window of finished frames
        double cur_ms[kKeys] = {};
        double cur_frame_ms = 0;
        bool cur_any = false, cur_not_ready = false, cur_overflow = false, cur_truncated = false;
        double ms[kKeys] = {};
        double frame_ms = 0; // Frame::timestamps of the same frames (what "* vk stats" calls GPU ms)
        uint32_t window = 0, frames = 0, not_ready = 0, overflow = 0, truncated = 0;
        std::vector<uint64_t> results; // readback buffer, kMarks
    };
    class HostHeap;

    struct Core
    {
        VkInstance instance = VK_NULL_HANDLE;
        VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
        VkPhysicalDevice phys = VK_NULL_HANDLE;
        VkPhysicalDeviceProperties props{};
        VkPhysicalDeviceMemoryProperties mem_props{};
        VkDevice device = VK_NULL_HANDLE;
        uint32_t queue_family = 0;
        uint32_t timestamp_bits = 0; // valid bits of the queue's timestamps; 0: none (D3D11_QUERY_TIMESTAMP refused)
        VkQueue queue = VK_NULL_HANDLE;
        VmaAllocator vma = nullptr;
        bool validation = false;
        bool memory_budget = false;
        bool ngx = false; // the device extensions NVIDIA NGX needs are enabled (vkCore.cpp create_device)
        uint32_t max_push_descriptors = 0; // VK_KHR_push_descriptor limit per set
        uint32_t max_dynamic_uniform_buffers = 0; // maxDescriptorSetUniformBuffersDynamic
        // Program descriptors in allocated sets instead of push descriptors. On discrete Intel (Mesa ANV) a push
        // after a draw copies the whole previous set out of write-combined VRAM with the CPU (~17 us a draw over
        // PCIe); a full set written to a new descriptor set is writes only. On for discrete Intel GPUs,
        // XR_VK_DESCRIPTOR_SETS=0/1 forces it off/on (tests on other GPUs).
        bool descriptor_sets = false;
        // XR_VK_AB=1: an A/B switch flipped every statistics window (600 presents), so two variants alternate
        // inside one run and GPU clock drift between runs does not decide a comparison; b = the variant
        bool ab_b = false;
        // VK_KHR_fragment_shading_rate (pipeline rate only): vrs = enabled on the device; shading_rate = the
        // fragment size (1 or 2, square) the engine asks for the next draws (xrRender vrs_scope)
        bool vrs = false;
        uint32_t shading_rate = 1;
        // r__scope_scissor: while clip_gen is odd, draws into targets of exactly clip_size are scissored to clip_rect
        // (the scope pass of a 3DSS lens only needs the part of the frame the lens samples); clip_gen changes on
        // every set and clear so contexts reset their scissors
        uint32_t clip_gen = 0;
        VkExtent2D clip_size{};
        VkRect2D clip_rect{};
        // identity of the driver's shader binaries (VK_EXT_shader_object): a cached binary is valid only for these
        uint8_t shader_binary_uuid[VK_UUID_SIZE] = {};
        uint32_t shader_binary_version = 0;

        // device-level entry points of the required extensions (the loader exports core functions only)
        struct
        {
            PFN_vkCreateShadersEXT create_shaders = nullptr;
            PFN_vkDestroyShaderEXT destroy_shader = nullptr;
            PFN_vkGetShaderBinaryDataEXT get_shader_binary = nullptr;
            PFN_vkCmdBindShadersEXT bind_shaders = nullptr;
            PFN_vkCmdPushDescriptorSetKHR push_descriptor_set = nullptr;
            PFN_vkCmdSetVertexInputEXT set_vertex_input = nullptr;
            PFN_vkCmdSetPolygonModeEXT set_polygon_mode = nullptr;
            PFN_vkCmdSetRasterizationSamplesEXT set_rasterization_samples = nullptr;
            PFN_vkCmdSetSampleMaskEXT set_sample_mask = nullptr;
            PFN_vkCmdSetAlphaToCoverageEnableEXT set_alpha_to_coverage = nullptr;
            PFN_vkCmdSetAlphaToOneEnableEXT set_alpha_to_one = nullptr;
            PFN_vkCmdSetColorBlendEnableEXT set_color_blend_enable = nullptr;
            PFN_vkCmdSetColorBlendEquationEXT set_color_blend_equation = nullptr;
            PFN_vkCmdSetColorWriteMaskEXT set_color_write_mask = nullptr;
            PFN_vkCmdSetDepthClampEnableEXT set_depth_clamp = nullptr;
            PFN_vkCmdSetTessellationDomainOriginEXT set_tess_domain_origin = nullptr;
            PFN_vkCmdSetPatchControlPointsEXT set_patch_control_points = nullptr;
            PFN_vkCmdSetFragmentShadingRateKHR set_fragment_shading_rate = nullptr; // only when vrs
        } ext;
        VkPhysicalDeviceFeatures features{}; // the base features enabled on the device

        VkSemaphore timeline = VK_NULL_HANDLE;
        uint64_t timeline_value = 0; // last value submitted
        Frame frames[kFramesInFlight];
        uint32_t frame = 0; // index into frames
        bool recording = false;

        // r_low_latency (set by the renderer before each Present): how far the CPU may run ahead of the GPU.
        // 0: kFramesInFlight frame slots; 1: the next frame starts once the GPU finished the previous one
        // (one frame queued, input read later); 2: once it finished this one (no overlap, lowest latency).
        int low_latency = 0;
        HostHeap *heap = nullptr; // dynamic buffer versions and upload staging (vkHeap.h)
        // Called with the frame command buffer right before submit() ends it (the immediate context
        // closes its rendering scope there).
        std::function<void(VkCommandBuffer)> before_submit;
        // Uploads of resource creation are recorded on any thread into command buffers that belong to no
        // frame slot: submit() takes the open one (submitted before the frame's commands) and it is reused
        // once the GPU passed that submission. upload_lock guards all of it (and the pool).
        std::mutex upload_lock;
        // Host access to the queue (vkQueueSubmit2, vkQueuePresentKHR, vkQueueWaitIdle, vkDeviceWaitIdle) is
        // externally synchronized: with frame generation a thread presents (vkDXGI.cpp, PresentPacer).
        std::mutex queue_lock;
        void wait_idle(); // vkDeviceWaitIdle under queue_lock
        VkCommandPool upload_pool = VK_NULL_HANDLE;
        VkCommandBuffer upload_open = VK_NULL_HANDLE;
        std::vector<VkCommandBuffer> upload_free;
        std::deque<std::pair<uint64_t, VkCommandBuffer>> upload_pending;

        // Command buffer of the current frame, begun on first use (after a flush(), a new one).
        VkCommandBuffer cmd();
        // Submits the recorded part when it holds `draws` draws or more (keeps the GPU busy mid-frame).
        uint32_t part_draws = 0;
        // Upload command buffer of the current frame: initial data of new resources. Runs before the
        // frame's cmd() in the same submit and ends with a barrier making its writes visible to it.
        // The caller holds upload_lock.
        VkCommandBuffer upload_cmd();
        // The timeline value the frame being recorded will signal; and the value the GPU has reached.
        uint64_t recording_value() const
        {
            return timeline_value + 1;
        }
        uint64_t completed_value();
        // live VMA allocations of engine resources by kind (frame statistics; the host heap is separate)
        enum MemKind
        {
            kMemTexture,        // images only sampled (textures)
            kMemTarget,         // render targets, depth buffers, UAV images
            kMemStagingTexture, // D3D11_USAGE_STAGING textures (host buffers)
            kMemBuffer,         // default/immutable buffers
            kMemStagingBuffer,  // D3D11_USAGE_STAGING buffers
            kMemKinds
        };
        std::atomic<int64_t> mem_bytes[kMemKinds] = {};
        std::atomic<int32_t> mem_count[kMemKinds] = {};
        // bytes of each kind the driver placed outside device-local memory (VRAM full): the GPU reaches them over PCIe
        std::atomic<int64_t> mem_bytes_sysmem[kMemKinds] = {};
        // adds (sign 1) or removes (-1) a live allocation of `kind`
        void track(int kind, VmaAllocation a, int sign);
        // performance counters, accumulated until read (frame statistics)
        // gpu_ms / gpu_samples: complete slots only. A slot with more parts than Frame::kTimedParts has no GPU total
        // and counts in gpu_incomplete instead (cumulative; "* vk stats" prints its delta per window).
        double gpu_ms = 0, wait_ms = 0;
        uint32_t gpu_samples = 0, submits = 0, query_polls = 0; // query_polls: GetData answered "not ready"
        uint64_t gpu_incomplete = 0;
#if XR_OPT_STATS
        // Wait and submission accounting for the XR_OPT_STATS suffix of "* vk stats", reset with the window. Written
        // by the thread recording/presenting with the immediate context (as wait_ms), except the device idle pair.
        // Waits that never overlap: wait_ms (frame slot waits, flush_and_wait's included, and the r_low_latency
        // wait), fw_idle_ms and idle_ns. fw_ms is inclusive: fw_slot_ms (already in wait_ms) + fw_idle_ms + CPU work.
        struct OptStats
        {
            // Context::kPartDraws: Core::flush() of a part with at least this many draws is counted as the
            // automatic cut of Context::begin_rendering (a GetData/Flush landing past it is counted there too)
            static constexpr uint32_t kAutoCutDraws = 512;
            uint64_t flushes = 0, flush_cuts = 0;           // Core::flush() calls that submitted a part
            uint64_t fw_calls = 0, fw_submits = 0;          // flush_and_wait calls, those that submitted a part
            double fw_ms = 0, fw_slot_ms = 0, fw_idle_ms = 0; // inclusive; its next_frame slot wait; vkQueueWaitIdle
            // wait_idle (vkDeviceWaitIdle) on any thread; the reader takes them with exchange(0), reset() skips them
            std::atomic<uint64_t> idle_calls{0}, idle_ns{0};
            uint64_t slots = 0, untimed_parts = 0, unanswered = 0; // slots read back; parts past kTimedParts; no result
            uint32_t peak_parts = 0;                               // most parts in one slot
            void reset()
            {
                flushes = flush_cuts = fw_calls = fw_submits = 0;
                fw_ms = fw_slot_ms = fw_idle_ms = 0;
                slots = untimed_parts = unanswered = 0;
                peak_parts = 0;
            }
        } opt;
#endif
        GpuPasses passes;
        void pass_stamp(VkCommandBuffer cb, uint16_t key); // one timestamp into the frame slot being recorded
        void pass_collect(Frame &f, double frame_ms, bool truncated); // frame_ms < 0: the slot's GPU time is unknown
        void pass_latch();                                            // applies the console command at a frame end
        void pass_log();
        uint64_t timestamp_mask() const; // timestamp_bits as a mask for differences
        bool mid_frame = false;          // next_frame() called by flush_and_wait (the frame goes on)
        // Runs `fn` (destroying Vulkan objects) once the GPU finished every frame recorded so far.
        // Thread-safe.
        void defer(std::function<void()> fn);
        std::mutex deferred_lock;
        std::deque<std::pair<uint64_t, std::function<void()>>> deferred;
        // Ends and submits the current frame's commands; the waits/signals are for the swapchain.
        void submit(VkSemaphore wait = VK_NULL_HANDLE, VkPipelineStageFlags2 wait_stage = 0,
                    VkSemaphore signal = VK_NULL_HANDLE);
        // Advances to the next frame slot, waiting until its previous use has finished on the GPU.
        void next_frame();
        // Submits pending work and waits for the GPU to finish everything (readbacks, teardown).
        void flush_and_wait();
        // Runs the deferred releases the GPU is done with and frees finished upload memory (each frame does it
        // for its slot; a device reset calls it after flush_and_wait, before the new render targets are made).
        // idle: the caller waited for the queue (flush_and_wait), so with nothing recorded every release runs.
        void collect_completed(bool idle = false);
        // Submits the work recorded so far without waiting and stays in the frame slot (D3D11's implicit
        // flush in GetData; a driver submitting large frames in parts).
        void flush();
    };

    // The process-wide Vulkan core; null until create_device() ran.
    Core *core();
    // Instance with the window-system extensions SDL reports; idempotent.
    // XR_VK_VALIDATION=1 enables VK_LAYER_KHRONOS_validation.
    VkInstance create_instance();
    // GPUs in enumeration order (DXGI adapters map onto these) and the preferred one: a discrete GPU with
    // the most device-local memory, overridable with XR_VK_GPU=<index>.
    const std::vector<VkPhysicalDevice> &physical_devices();
    VkPhysicalDevice preferred_physical_device();
    // Device, queue, VMA and frame resources on `phys`; fails if a required feature is missing.
    Core &create_device(VkPhysicalDevice phys);
    void destroy_core();
} // namespace xrvk
