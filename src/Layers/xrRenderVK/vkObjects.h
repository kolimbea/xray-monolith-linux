// The concrete objects behind the D3D11/DXGI-named interfaces (ADR 0001). Each derives from the most
// derived interface it stands for; the non-virtual interface methods static_cast `this` to it.
#pragma once
#include "../../xrCore/xrCore_platform.h"
#include "vkCommonTypes.h"

#include <array>
#include <atomic>
#include <thread>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <string>
#include <vector>

// XR_OPT_STATS=1 (e.g. -DCMAKE_CXX_FLAGS=-DXR_OPT_STATS=1) compiles in diagnostic counters of the immediate
// context (barriers, descriptor work, lock acquisitions), appended to the "* vk stats" line. The default 0
// compiles every one of them out: no counter, branch or clock read is left in the D3D11 call paths.
// Because of the define below, code shared with other modules (xr_overlay_stats.h) must test the value
// (#if defined(XR_OPT_STATS) && XR_OPT_STATS), never #ifdef, or the layouts differ between modules.
#ifndef XR_OPT_STATS
#define XR_OPT_STATS 0
#endif
#if XR_OPT_STATS
#include <chrono>
#define XR_OPT_STAT(expr) ((void)(expr))
#else
#define XR_OPT_STAT(expr) ((void)0)
#endif

#include "vkCore.h"
#include "vkHeap.h"
#include "vkShader.h"

struct SDL_Window;

namespace xrvk
{
    bool iid_in(REFIID riid, std::initializer_list<GUID> ids);

    struct Factory final : public IDXGIFactory6
    {
        bool has_interface(REFIID riid) const override;
    };

    struct Adapter final : public IDXGIAdapter4
    {
        VkPhysicalDevice phys = VK_NULL_HANDLE;
        bool has_interface(REFIID riid) const override;
    };

    struct Output final : public IDXGIOutput6
    {
        uint32_t display = 0; // SDL_DisplayID
        bool has_interface(REFIID riid) const override;
    };

    // The Vulkan side of a D3D11 texture of any dimension: a device image, or for D3D11_USAGE_STAGING a
    // host buffer with the subresources packed in D3D11 order (subresource = mip + layer * mips).
    struct Image
    {
        D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        DXGI_FORMAT dxgi = DXGI_FORMAT_UNKNOWN;
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32_t width = 1, height = 1, depth = 1, mips = 1, layers = 1, samples = 1;
        D3D11_USAGE usage = D3D11_USAGE_DEFAULT;
        UINT bind = 0, misc = 0, cpu = 0; // D3D11 bind, misc and CPU access flags
        VkImage image = VK_NULL_HANDLE;
        VmaAllocation alloc = nullptr;
        int mem_kind = 0; // Core::MemKind of alloc
        // Whole-image layout. Engine images go to GENERAL on first use and stay there; hazards between
        // writes and reads are handled with barriers by the context (vkContext.cpp).
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        // STAGING textures: a mapped Vulkan buffer when the CPU reads them (the GPU copies into it), plain
        // process memory when it only writes them (the engine's "RAM textures": gigabytes of copies that
        // wait for their first use; pageable memory, not pinned driver memory)
        VkBuffer staging = VK_NULL_HANDLE;
        // default-initialised: a staged texture's data (gigabytes in GAMMA) is written over right away, and
        // zero-filling it first cost one more pass over every byte at load
        template <class T> struct uninit_alloc : std::allocator<T>
        {
            template <class U> struct rebind { using other = uninit_alloc<U>; };
            uninit_alloc() = default;
            template <class U> uninit_alloc(const uninit_alloc<U> &) noexcept {}
            template <class U> void construct(U *p) noexcept { ::new (static_cast<void *>(p)) U; }
            template <class U, class... A> void construct(U *p, A &&...a) { ::new (static_cast<void *>(p)) U(std::forward<A>(a)...); }
        };
        std::vector<uint8_t, uninit_alloc<uint8_t>> host;
        uint8_t *mapped = nullptr;
        std::vector<VkDeviceSize> sub_offset; // packing of staging memory / upload sources
        std::vector<uint32_t> sub_pitch, sub_rows;
        Slice dynamic;                     // DYNAMIC textures: data of the Map in progress
        uint32_t dynamic_sub = UINT32_MAX; // its subresource
        // XR_VK_SCOPE_SYNC (vkContext.cpp): Context::sync_epoch when a rendering scope last attached it / when it was
        // last bound as a graphics SRV while a scope recorded (0: never; the epoch starts at 1)
        uint64_t written_epoch = 0, read_epoch = 0;
        std::string name;                  // the engine's debug name (render targets), for the frame capture
        uint64_t created = 0;              // recording value of the frame the image was created in
        uint64_t copied = 0;               // STAGING: recording value of the last GPU copy into it (Map waits on it)
        // handed out by xrvk::external_image (upscalers, frame generation, scope optics); set once, never cleared.
        // Accessed through std::atomic_ref (any thread may export). r__vk_color_clear_sync keeps such images on
        // the global barriers (vkContext.cpp).
        bool exported = false;

        uint32_t subresources() const
        {
            return mips * layers;
        }
        uint32_t mip_width(uint32_t m) const
        {
            return (width >> m) ? (width >> m) : 1;
        }
        uint32_t mip_height(uint32_t m) const
        {
            return (height >> m) ? (height >> m) : 1;
        }
        uint32_t mip_depth(uint32_t m) const
        {
            return (depth >> m) ? (depth >> m) : 1;
        }
        VkImageAspectFlags copy_aspect() const; // depth for depth-stencil formats (D3D copies depth+stencil)
        ~Image();
    };

    struct Texture1D final : public ID3D11Texture1D
    {
        D3D11_TEXTURE1D_DESC desc{};
        Image img;
        bool has_interface(REFIID riid) const override;
    };
    struct Texture2D final : public ID3D11Texture2D
    {
        D3D11_TEXTURE2D_DESC desc{};
        Image img;
        bool has_interface(REFIID riid) const override;
    };
    struct Texture3D final : public ID3D11Texture3D
    {
        D3D11_TEXTURE3D_DESC desc{};
        Image img;
        bool has_interface(REFIID riid) const override;
    };
    // The image of a texture resource; null for buffers.
    Image *image_of(ID3D11Resource *r);

    struct Buffer final : public ID3D11Buffer
    {
        D3D11_BUFFER_DESC desc{};
        // DEFAULT/IMMUTABLE: device-local; STAGING: host memory (mapped); DYNAMIC: the current version is
        // a slice of the host heap, replaced on every Map(WRITE_DISCARD)
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation alloc = nullptr;
        int mem_kind = 0; // Core::MemKind of alloc
        uint8_t *mapped = nullptr; // STAGING
        uint64_t copied = 0;       // STAGING: recording value of the last GPU copy into it (Map waits on it)
        Slice slice;               // DYNAMIC
        uint64_t version = 0;      // bumped when `slice` changes (contexts re-bind)

        bool dynamic() const
        {
            return desc.Usage == D3D11_USAGE_DYNAMIC;
        }
        VkBuffer vk() const
        {
            return dynamic() ? slice.buffer : buffer;
        }
        VkDeviceSize base() const
        {
            return dynamic() ? slice.offset : 0;
        }
        ~Buffer() override;
        bool has_interface(REFIID riid) const override;
    };
    Buffer *create_buffer(ID3D11Device *dev, const D3D11_BUFFER_DESC &desc, const D3D11_SUBRESOURCE_DATA *init);
    // A coarse barrier around transfers recorded in the frame command buffer (all prior work -> transfer,
    // or transfer -> all later work).
    void transfer_barrier(VkCommandBuffer cb, bool before);

    // What every view keeps: the Vulkan image view (or buffer range) and the image it shows.
    struct ViewData
    {
        Image *img = nullptr; // null for buffer views
        VkImageView view = VK_NULL_HANDLE;
        VkImageViewType type = VK_IMAGE_VIEW_TYPE_2D;
        VkImageSubresourceRange range{};
        VkFormat format = VK_FORMAT_UNDEFINED;
        VkExtent2D extent{}; // of the viewed mip (attachments)
        // Shader resource views of cube maps and 2D arrays: a 2D view of their first layer, read when a shader
        // declares Texture2D for them (GAMMA's grad_actor_radiation color map is a cube map; D3D11 drivers
        // read its first face there, a Vulkan view of the wrong type is undefined).
        VkImageView first_layer = VK_NULL_HANDLE;
        // buffer views
        Buffer *buffer = nullptr;
        VkBufferView texel = VK_NULL_HANDLE; // typed buffer views
        VkDeviceSize offset = 0, size = 0;
        ~ViewData();
    };

    struct RenderTargetView final : public ID3D11RenderTargetView
    {
        D3D11_RENDER_TARGET_VIEW_DESC desc{};
        ViewData v;
        ~RenderTargetView() override;
        bool has_interface(REFIID riid) const override;
    };

    struct DepthStencilView final : public ID3D11DepthStencilView
    {
        D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
        ViewData v;
        ~DepthStencilView() override;
        bool has_interface(REFIID riid) const override;
    };

    struct ShaderResourceView final : public ID3D11ShaderResourceView
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
        ViewData v;
        ~ShaderResourceView() override;
        bool has_interface(REFIID riid) const override;
    };

    struct UnorderedAccessView final : public ID3D11UnorderedAccessView
    {
        D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
        ViewData v;
        ~UnorderedAccessView() override;
        bool has_interface(REFIID riid) const override;
    };

    // ---- states (vkStates.cpp): the D3D11 description and its Vulkan dynamic-state form ----------------
    struct BlendState final : public ID3D11BlendState
    {
        D3D11_BLEND_DESC desc{};
        VkBool32 enable[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        VkColorBlendEquationEXT equation[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        VkColorComponentFlags write_mask[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        bool has_interface(REFIID riid) const override;
    };
    struct DepthStencilState final : public ID3D11DepthStencilState
    {
        D3D11_DEPTH_STENCIL_DESC desc{};
        bool has_interface(REFIID riid) const override;
    };
    struct RasterizerState final : public ID3D11RasterizerState
    {
        D3D11_RASTERIZER_DESC desc{};
        bool has_interface(REFIID riid) const override;
    };
    struct SamplerState final : public ID3D11SamplerState
    {
        D3D11_SAMPLER_DESC desc{};
        VkSampler sampler = VK_NULL_HANDLE;
        ~SamplerState() override;
        bool has_interface(REFIID riid) const override;
    };
    // Vertex attributes of an input layout, resolved against the vertex shader signature it was created
    // with (D3D11 matches by semantic, Vulkan by location).
    struct InputLayout final : public ID3D11InputLayout
    {
        struct Attribute
        {
            uint32_t location, slot, offset;
            VkFormat format;
            bool per_instance;
            uint32_t step_rate;
        };
        std::vector<Attribute> attributes;
        bool has_interface(REFIID riid) const override;
    };
    // D3D11_QUERY_EVENT and D3D11_QUERY_OCCLUSION (vkQuery.cpp). An occlusion query spans rendering
    // scopes: each scope it is active in uses one slot of its pool, the result is their sum.
    struct Query final : public ID3D11Query
    {
        static constexpr uint32_t kSlots = 16;
        D3D11_QUERY_DESC desc{};
        VkQueryPool pool = VK_NULL_HANDLE;
        uint32_t used = 0;       // slots written since Begin
        bool active = false;     // between Begin and End
        bool slot_open = false;  // vkCmdBeginQuery recorded in the current rendering scope
        uint64_t end_value = 0;  // timeline value of the frame that recorded End (0: never ended)
        ~Query() override;
        bool has_interface(REFIID riid) const override;
    };

    VkCompareOp compare_op(D3D11_COMPARISON_FUNC f);
    VkStencilOp stencil_op(D3D11_STENCIL_OP op);

    // A compiled shader: its reflection and the module for vkCreateShadersEXT. Shared by the D3D shader
    // object and every program that uses it.
    struct ShaderModule
    {
        ShaderInfo info;
        std::vector<uint32_t> code; // SPIR-V without the reflection-only decorations
        uint64_t id = 0;            // unique per module; program cache key
    };

    // Drops the linked programs that use the module (vkShaderObjects.cpp): called when the shader object
    // that owned it is released, so a device reset (vid_restart) does not keep every old program.
    void forget_shader_module(ID3D11Device *device, uint64_t module_id);

    template <class I> struct Shader final : public I
    {
        std::shared_ptr<const ShaderModule> module;
        ~Shader() override
        {
            if (module)
                forget_shader_module(this->xrvk_device, module->id);
        }
        bool has_interface(REFIID r) const override
        {
            return iid_in(r, {__uuidof(ID3D11DeviceChild), __uuidof(I)});
        }
    };
    using VertexShader = Shader<ID3D11VertexShader>;
    using HullShader = Shader<ID3D11HullShader>;
    using DomainShader = Shader<ID3D11DomainShader>;
    using GeometryShader = Shader<ID3D11GeometryShader>;
    using PixelShader = Shader<ID3D11PixelShader>;
    using ComputeShader = Shader<ID3D11ComputeShader>;

    // The shader stages bound for a draw (or one compute shader) as linked shader objects with one
    // push-descriptor set layout: the union of the stages' bindings (see vkShader.h).
    struct Program
    {
        std::shared_ptr<const ShaderModule> modules[size_t(Stage::Count)];
        VkShaderEXT shaders[size_t(Stage::Count)] = {};
        VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
        VkPipelineLayout layout = VK_NULL_HANDLE;
        std::vector<VkDescriptorSetLayoutBinding> bindings;
        std::vector<const ShaderResource *> resources; // the reflection of each binding (owned by `modules`)
        // each binding decoded once (push_descriptors runs per draw)
        struct Slot
        {
            Stage stage;
            RegClass cls;
            uint32_t reg;
        };
        std::vector<Slot> slots;
        // Core::descriptor_sets: per binding, the index of its dynamic offset (constant buffers as
        // UNIFORM_BUFFER_DYNAMIC, in binding order as vkCmdBindDescriptorSets wants them), or -1
        std::vector<int32_t> dynamic_index;
        uint32_t dynamic_count = 0;
        ~Program();
    };
    struct ProgramCache;

    // IDXGIDevice of a D3D11 device (a separate object here); its parent is the adapter.
    struct DXGIDevice final : public IDXGIDevice
    {
        bool has_interface(REFIID riid) const override;
    };

    struct Device final : public ID3D11Device2
    {
        ID3D11DeviceContext *immediate = nullptr;
        std::unique_ptr<ProgramCache> programs;
        // bumped when programs leave the cache (forget_shader_module): each context then drops its own
        // program pointers before its next draw in a new command buffer
        std::atomic<uint64_t> program_generation{0};
        DXGIDevice *dxgi = nullptr;
        bool has_interface(REFIID riid) const override;
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override;
        Device();
        ~Device() override;
        // The program of these stages (null where a stage is unbound; compute alone or graphics without
        // compute), created on first use; null with a logged reason if Vulkan rejects it.
        const Program *program(const std::shared_ptr<const ShaderModule> (&stages)[size_t(Stage::Count)]);
    };

    // Resources bound to one shader stage (D3D11 keeps a reference to every bound object).
    struct StageState
    {
        ID3D11DeviceChild *shader = nullptr;
        std::shared_ptr<const ShaderModule> module;
        Buffer *cb[D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT] = {};
        ShaderResourceView *srv[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
        SamplerState *sampler[D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT] = {};
    };

    // Placeholders for unbound slots (D3D11 reads zeros from them): one zero image per view type, a
    // zero buffer and a default sampler.
    struct NullResources
    {
        ID3D11Resource *res[5] = {}; // 1D, 2D, cube, 3D, 2D multisampled
        VkImageView views[7] = {};   // indexed by VkImageViewType
        VkImageView ms_view = VK_NULL_HANDLE;
        Buffer *buffer = nullptr; // 64 KB of zeros
        VkBufferView texel = VK_NULL_HANDLE; // over buffer, as float4
        VkSampler sampler = VK_NULL_HANDLE;
    };

    // Recursive lock of the immediate context. The render thread takes it for every D3D11 call (tens of
    // thousands per frame) and almost never finds it taken: here that path is one compare-exchange and one
    // exchange; glibc's recursive mutex cost 4.6 % of the render thread in a CPU-bound fight (perf). A waiter
    // sleeps on the atomic (futex), as in a plain mutex: state 0 free, 1 held, 2 held with waiters.
    class ContextLock
    {
        std::atomic<uint32_t> state{0};
        std::atomic<std::thread::id> owner{};
        uint32_t depth = 0; // touched only by the owner

    public:
#if XR_OPT_STATS
        // Written only by the thread holding the lock, after it took it, and reset by Present under it: no
        // atomics needed. Every kSampleEvery-th first-level acquisition of a thread is timed (the clock read
        // costs about as much as the uncontended path, so the sample includes it); a contended one is always
        // timed, from the failed compare-exchange to ownership.
        static constexpr uint32_t kSampleEvery = 64;
        struct Stats
        {
            uint64_t acquisitions = 0; // every lock(), recursive ones included
            uint64_t recursive = 0;    // lock() by the thread already holding it
            uint64_t contended = 0;    // first-level lock() that found it held by another thread
            uint64_t sampled = 0;
            double sampled_ms = 0, contended_ms = 0;
        } stats;
#endif
        void lock()
        {
            const std::thread::id me = std::this_thread::get_id();
            if (owner.load(std::memory_order_relaxed) == me) // only this thread can have stored its own id
            {
                ++depth;
#if XR_OPT_STATS
                ++stats.acquisitions;
                ++stats.recursive;
#endif
                return;
            }
#if XR_OPT_STATS
            using clock = std::chrono::steady_clock;
            static thread_local uint32_t tick = 0;
            const bool sample = ++tick % kSampleEvery == 0;
            const clock::time_point t0 = sample ? clock::now() : clock::time_point();
            clock::time_point waited_from{};
            bool contended = false;
#endif
            uint32_t c = 0;
            if (!state.compare_exchange_strong(c, 1, std::memory_order_acquire))
            {
#if XR_OPT_STATS
                contended = true;
                waited_from = sample ? t0 : clock::now();
#endif
                if (c != 2)
                    c = state.exchange(2, std::memory_order_acquire);
                while (c != 0)
                {
                    state.wait(2, std::memory_order_relaxed);
                    c = state.exchange(2, std::memory_order_acquire);
                }
            }
            owner.store(me, std::memory_order_relaxed);
            depth = 1;
#if XR_OPT_STATS
            ++stats.acquisitions;
            if (sample || contended)
            {
                const clock::time_point t1 = clock::now();
                if (sample)
                {
                    ++stats.sampled;
                    stats.sampled_ms += std::chrono::duration<double, std::milli>(t1 - t0).count();
                }
                if (contended)
                {
                    ++stats.contended;
                    stats.contended_ms += std::chrono::duration<double, std::milli>(t1 - waited_from).count();
                }
            }
#endif
        }
        void unlock()
        {
            if (--depth)
                return;
            owner.store(std::thread::id(), std::memory_order_relaxed);
            if (state.exchange(0, std::memory_order_release) == 2)
                state.notify_one();
        }
    };

    struct Context final : public ID3D11DeviceContext2
    {
        // D3D11 serialises the immediate context (multithread protection; dxvk does the same): the
        // engine calls it from worker threads, e.g. texture loads in CResourceManager::DeferredUpload
        // (tbb::parallel_for_each -> UpdateSubresource / Map). Every context method holds this lock.
        ContextLock lock;
        // draws after which the command buffer is submitted at the next rendering scope (begin_rendering)
        static constexpr uint32_t kPartDraws = 512;
        // r__vk_part_draws experiment (vkContext.cpp part_cut_threshold): the larger threshold of XR_VK_AB variant B
        static constexpr uint32_t kPartDrawsLarge = 1024;
        std::unique_lock<ContextLock> guard()
        {
            return std::unique_lock<ContextLock>(lock);
        }
        // ---- D3D11 state ----
        InputLayout *layout = nullptr;
        D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
        Buffer *vb[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
        UINT vb_stride[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {}, vb_offset[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
        Buffer *ib = nullptr;
        DXGI_FORMAT ib_format = DXGI_FORMAT_R16_UINT;
        UINT ib_offset = 0;
        StageState stage[size_t(Stage::Count)];
        UnorderedAccessView *cs_uav[D3D11_1_UAV_SLOT_COUNT] = {};
        BlendState *blend = nullptr;
        float blend_factor[4] = {1, 1, 1, 1};
        UINT sample_mask = 0xffffffff;
        DepthStencilState *depth_stencil = nullptr;
        UINT stencil_ref = 0;
        RasterizerState *rasterizer = nullptr;
        D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
        UINT num_viewports = 0;
        D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
        UINT num_scissors = 0;
        RenderTargetView *rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
        DepthStencilView *dsv = nullptr;
        struct Annotation *annotation = nullptr; // ID3DUserDefinedAnnotation of this context

        // ---- recording state (vkContext.cpp) ----
        bool rendering = false;        // inside vkCmdBeginRendering (begun lazily by draws)
        bool targets_changed = true;   // OMSetRenderTargets since the current rendering began
        VkCommandBuffer state_cb = VK_NULL_HANDLE; // command buffer the dynamic state below was set in
        uint32_t dirty = ~0u;          // which dynamic state groups need setting (vkContext.cpp)
        uint32_t applied_shading_rate = 0; // fragment size last set in state_cb (Core::shading_rate)
        uint32_t applied_clip_gen = 0;     // Core::clip_gen the scissors in state_cb were set for
        const Program *bound_program = nullptr;
        VkBuffer bound_vb[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
        VkDeviceSize bound_vb_offset[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
        VkBuffer bound_ib = VK_NULL_HANDLE;
        VkDeviceSize bound_ib_offset = 0;
        VkIndexType bound_ib_type = VK_INDEX_TYPE_UINT16;
        uint32_t render_samples = 1; // of the current rendering's attachments
        VkExtent2D render_area{1, 1};
        uint32_t color_count = 0;
        RenderTargetView *current_rtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {}; // attachments of the
        DepthStencilView *current_dsv = nullptr; // current rendering (no references: the bindings hold them)
        const Program *bound_compute = nullptr;
        std::vector<VkWriteDescriptorSet> writes; // push_descriptors scratch
        std::vector<VkDescriptorImageInfo> images;
        std::vector<VkDescriptorBufferInfo> buffers;
        std::vector<VkBufferView> texels;
        // the graphics descriptors last pushed (in state_cb), per binding of pushed_program: only the
        // bindings that changed are pushed again (push descriptors can be updated incrementally)
        const Program *pushed_program = nullptr;
        std::vector<VkDescriptorImageInfo> pushed_images;
        std::vector<VkDescriptorBufferInfo> pushed_buffers;
        std::vector<VkBufferView> pushed_texels;
        // r__vk_descriptor_skip (vkContext.cpp): per stage, the SRV and sampler slots set to another object since the
        // last successful graphics push. begin_rendering marks every SRV slot (a view of an attachment resolves to the
        // null view) and ClearState every slot. While pushed_program is the program being pushed, a clear bit proves
        // that its sampler or sampled-image binding resolves to what was pushed (views and samplers are immutable and
        // bound ones are referenced), so resolution can be skipped. Maintained in every mode; used only in the scopes
        // descriptor_skip is set for.
        struct DescriptorDirty
        {
            static_assert(D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT == 128 && D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT <= 32);
            uint64_t srv[2] = {~0ull, ~0ull};
            uint32_t sampler = ~0u;
        };
        DescriptorDirty descriptor_dirty[size_t(Stage::Count)];
        bool descriptor_skip = false; // skip in the current rendering scope (set by begin_rendering)
        // XR_VK_SCOPE_SYNC (vkContext.cpp): global barriers recorded into the frame's command stream by the context so
        // far (each orders everything before it against everything after it), and whether the current rendering scope
        // began without its full barrier
        uint64_t sync_epoch = 1;
        bool scope_skipped = false;
        void fenced()
        {
            ++sync_epoch;
        }
        void mark_srv_dirty(Stage s, UINT slot)
        {
            descriptor_dirty[size_t(s)].srv[slot >> 6] |= 1ull << (slot & 63);
        }
        // Core::descriptor_sets: the pool sets are allocated from now, and full pools with the timeline value of
        // the last frame that may use them (reset and reused once the GPU passed it)
        VkDescriptorPool set_pool = VK_NULL_HANDLE;
        std::vector<std::pair<uint64_t, VkDescriptorPool>> used_set_pools;
        std::vector<VkDescriptorPool> free_set_pools;
        VkDescriptorSet allocate_set(VkDescriptorSetLayout layout);
        // sets written in this command buffer by their contents: constant buffers move by dynamic offsets,
        // so most draws repeat a set already written (views and buffers are destroyed deferred, so a handle
        // cannot be reused while the command buffer records)
        struct CachedSet
        {
            std::vector<uint64_t> key;
            VkDescriptorSet set;
        };
        std::unordered_map<uint64_t, CachedSet> set_cache;
        std::vector<uint64_t> set_key;
        std::vector<uint32_t> dynamic_offsets, pushed_offsets;
        VkDescriptorSet pushed_set = VK_NULL_HANDLE;
        NullResources null;
        // programs by stage module ids, without the device cache's lock and shared_ptr copies
        struct ProgramKeyHash
        {
            size_t operator()(const std::array<uint64_t, size_t(Stage::Count)> &k) const
            {
                uint64_t h = 0x9e3779b97f4a7c15ull;
                for (uint64_t v : k)
                    h = (h ^ v) * 0xff51afd7ed558ccdull;
                return size_t(h ^ (h >> 32));
            }
        };
        std::unordered_map<std::array<uint64_t, size_t(Stage::Count)>, const Program *, ProgramKeyHash> program_cache;
        uint64_t program_generation = 0; // Device::program_generation program_cache was filled under
        void new_command_buffer_programs(); // clears program_cache if the device dropped programs

        std::vector<Query *> active_queries; // occlusion queries between Begin and End (no references)

        // per-frame statistics (logged by Present every kStatFrames frames)
        struct Stats
        {
            uint64_t draws = 0, renderings = 0, program_binds = 0, dispatches = 0, transfers = 0;
            double prepare_ms = 0; // CPU time in prepare_draw (state, descriptors, vertex input)
            // XR_VK_SCOPE_SYNC: rendering scopes, of those begun without the full barrier, skipped scopes ended because
            // an SRV written since the last barrier was bound (begun again behind the barrier)
            uint64_t sync_scopes = 0, sync_skipped = 0, sync_resumed = 0;
#if XR_OPT_STATS
            enum Barrier
            {
                kBarrierRendering, // begin_rendering
                kBarrierDispatch,  // around Dispatch / DispatchIndirect
                kBarrierExternal,  // around record_external
                kBarrierKinds
            };
            struct Opt
            {
                uint64_t full_barriers = 0;                   // counted in the recording helper
                uint64_t full_barrier_by[kBarrierKinds] = {}; // the same calls by call site
                uint64_t dispatch_calls = 0, external_records = 0; // each recorded between 2 full barriers
                uint64_t clears_outside = 0;    // transfer clears (vkCmdClear*Image, vkCmdFillBuffer) outside rendering
                uint64_t push_calls = 0;        // vkCmdPushDescriptorSetKHR
                uint64_t set_updates = 0;       // vkUpdateDescriptorSets (descriptor sets mode, set cache miss)
                uint64_t descriptor_writes = 0; // descriptors written by both
                uint64_t set_binds = 0;         // vkCmdBindDescriptorSets
                uint64_t resolved = 0;          // bindings resolved from the D3D11 state by push_descriptors
                uint64_t unchanged = 0;         // of those, graphics bindings equal to the ones already pushed
            } opt;
#endif
        } stats;

        bool is_attachment(const Image *img) const;
        // frame capture (vkCapture.cpp, XR_VK_CAPTURE)
        uint64_t scope_draws_start = 0;
        std::string scope_phase; // the engine's render phase when the scope began (it ends lazily, in the next phase)
        void capture_scope_begin();
        void capture_scope_end(VkCommandBuffer cb, uint32_t draws);
        bool capture_pending() const;
        void capture_process();
        void capture_present();
        void begin_rendering();
        void end_rendering(VkCommandBuffer cb); // closes open query slots, then vkCmdEndRendering
        void begin_query_slot(VkCommandBuffer cb, Query *q);
        const Program *bind_program(VkCommandBuffer cb, bool compute);
        bool push_descriptors(VkCommandBuffer cb, const Program *p, VkPipelineBindPoint bind_point);
        void bind_vertex_input(VkCommandBuffer cb);
        void set_dynamic_state(VkCommandBuffer cb);
        bool prepare_draw();
        bool prepare_draw_impl();

        // The frame command buffer with any dynamic-rendering scope ended (for copies, clears, barriers).
        VkCommandBuffer outside_rendering();
        void init_null_resources();
        bool has_interface(REFIID riid) const override;
        HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override;
        ~Context() override;
    };

    // ID3DUserDefinedAnnotation of the immediate context (a separate object here).
    // the engine's PIX_EVENT scopes, for the frame capture (vkCapture.cpp)
    bool capture_listening();
    void capture_begin_event(const wchar_t *name);
    void capture_end_event();

    struct Annotation final : public ID3DUserDefinedAnnotation
    {
        bool has_interface(REFIID riid) const override;
    };

    struct PresentPacer; // vkDXGI.cpp
    struct SwapChain final : public IDXGISwapChain4
    {
        SDL_Window *window = nullptr;
        DXGI_SWAP_CHAIN_DESC1 desc{};
        VkSurfaceKHR surface = VK_NULL_HANDLE;
        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
        VkFormat swap_format = VK_FORMAT_UNDEFINED;
        VkExtent2D extent{};
        std::vector<VkImage> images;
        std::vector<VkSemaphore> present_ready; // one per swapchain image
        VkSemaphore acquired[kFramesInFlight] = {};
        VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
        Texture2D *back_buffer = nullptr; // buffer 0 as the engine sees it; blitted on Present
        Texture2D *present_source = nullptr; // shown by the next Present instead (frame generation), once
        // Frame generation: the next Present is shown this many seconds after it is made (< 0: not asked).
        // The first request starts the pacer, which then queues every present from its thread.
        double present_delay = -1;
        std::unique_ptr<PresentPacer> pacer;
        uint32_t extra_images = 0; // presents the pacer may hold: the swapchain gets as many more images
        ID3D11Device *device = nullptr; // holds a reference
        uint64_t presents = 0;          // frames presented (XR_VK_SCREENSHOT)

        ~SwapChain() override;
        bool has_interface(REFIID riid) const override;
        void create_swapchain(uint32_t width, uint32_t height);
        void destroy_swapchain();
        void create_back_buffer();
        // VK_ERROR_SURFACE_LOST_KHR (compositor restart, window system gone): a new surface for the same
        // window and a swapchain on it. False while none can be made; Present then skips showing frames.
        bool recreate_surface();
    };

    // Records a layout transition of the whole image (conservative ALL_COMMANDS barrier).
    void transition(VkCommandBuffer cb, Image *img, VkImageLayout to);
    Texture1D *create_texture1d(Device *dev, const D3D11_TEXTURE1D_DESC &desc, const D3D11_SUBRESOURCE_DATA *init);
    Texture2D *create_texture2d(Device *dev, const D3D11_TEXTURE2D_DESC &desc, const D3D11_SUBRESOURCE_DATA *init);
    Texture3D *create_texture3d(Device *dev, const D3D11_TEXTURE3D_DESC &desc, const D3D11_SUBRESOURCE_DATA *init);

    HRESULT map_texture(Context *ctx, Image *img, UINT sub, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE *out);
    void unmap_texture(Context *ctx, Image *img, UINT sub);
    void update_texture(Context *ctx, Image *img, UINT sub, const D3D11_BOX *box, const void *data, UINT row_pitch, UINT depth_pitch);
    HRESULT map_buffer(Context *ctx, Buffer *b, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE *out);
    void update_buffer(Context *ctx, Buffer *b, const D3D11_BOX *box, const void *data);

    inline Device *impl(ID3D11Device *p)
    {
        return static_cast<Device *>(p);
    }
    inline Context *impl(ID3D11DeviceContext *p)
    {
        return static_cast<Context *>(p);
    }
} // namespace xrvk
