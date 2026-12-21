// Frame generation of the Vulkan renderer (r_frame_generation fsr): FidelityFX frame interpolation 1.1 and
// optical flow 1.1 (sdk/FSR3, SDK v1.1.1 host code) through the SDK's DX11 backend on this renderer's
// D3D11 layer, like the FSR 3 upscaler (Fsr3D3D11.cpp). Each engine frame is presented twice: first a
// frame interpolated between the previous one and this one, then this one.
//
// Inputs: the scene depth and motion vectors of the temporal upscaler, so it only runs while one is
// active (dlss::Active() at CaptureScene), and the finished back buffer (HUD included: the HUD-less
// copy of the DX12 path is not taken here yet, so HUD elements that move are interpolated too).
// Pacing: a present thread (vkDXGI.cpp, PresentPacer) shows the generated frame once the GPU drew it and
// the real one half of the last real frame interval after it, so the render thread does not wait for either.
#include "stdafx.h"
#include "FrameGeneration.h"
#ifdef USE_VK
#include "DlssIntegration.h"
#include "DlssTemporal.h"
#include "DlssD3D11.h" // ComPtr (wrl)
#include "FfxComputeScopeVK.h"
#include "../../../../sdk/FSR3/include/FidelityFX/host/ffx_frameinterpolation.h"
#include "../../../../sdk/FSR3/include/FidelityFX/host/ffx_opticalflow.h"
#include "../../../../sdk/FSR3/include/FidelityFX/host/backends/dx11/ffx_dx11.h"

#include <chrono>
#include <cfloat>
#include <memory>
#include <vector>
#ifdef XR_NGX
#include "vkCore.h"
#include "vkExternal.h"
#include "../../../../sdk/DLSS/include/nvsdk_ngx_vk.h"
#include "../../../../sdk/DLSS/include/nvsdk_ngx_helpers_vk.h"
#include "../../../../sdk/DLSS/include/nvsdk_ngx_helpers_dlssg_vk.h"
#endif

extern u32 ps_r_frame_generation;
extern int ps_r_fg_fsr_scope_continuity;

// vkDXGI.cpp: the next Present shows texture instead of the back buffer; forget the cached source views.
void xrvk_present_source(IDXGISwapChain *swapChain, ID3D11Texture2D *texture);
void xrvk_present_forget_sources();
// The next Present is shown this many seconds after the previous one, by the present thread.
void xrvk_present_after(IDXGISwapChain* swapChain, double delay);

namespace fg
{
    namespace
    {
        using Microsoft::WRL::ComPtr;
        constexpr u32 Fsr = 2; // r_frame_generation value, as in the DX12 build
        // dlss = 2x, dlss3x, dlss4x (ids 1, 3, 4, as in the DX12 build)
        bool IsDlss(u32 value)
        {
            return value == 1 || value == 3 || value == 4;
        }

// Development aid (XR_VK_FG_TIMING): GPU time of the prepare, optical flow and interpolation work, from
// D3D11 timestamp queries (nanoseconds on this renderer, vkQuery.cpp), read a few frames later and logged
// every kLogFrames frames.
class Timing
{
public:
    enum Mark { PrepareBegin, PrepareEnd, FlowBegin, FlowEnd, InterpolationEnd, MarkCount };
    void Stamp(ID3D11Device* device, ID3D11DeviceContext* context, Mark mark)
    {
        static const bool enabled = getenv("XR_VK_FG_TIMING") != nullptr;
        if (!enabled) return;
        auto& q = m_queries[m_slot][mark];
        if (!q)
        {
            D3D11_QUERY_DESC desc{D3D11_QUERY_TIMESTAMP, 0};
            if (FAILED(device->CreateQuery(&desc, &q))) return;
        }
        context->End(q.Get());
        m_written[m_slot] |= 1u << mark;
        if (mark == InterpolationEnd) Next(context);
    }

private:
    static constexpr u32 kSlots = 4, kLogFrames = 300;
    void Next(ID3D11DeviceContext* context)
    {
        m_slot = (m_slot + 1) % kSlots; // the oldest set, written kSlots - 1 frames ago
        if (m_written[m_slot] == (1u << MarkCount) - 1)
        {
            UINT64 t[MarkCount];
            bool ready = true;
            for (u32 i = 0; i < MarkCount && ready; ++i)
                ready = context->GetData(m_queries[m_slot][i].Get(), &t[i], sizeof(t[i]), D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK;
            if (ready)
            {
                m_sum[0] += double(t[PrepareEnd] - t[PrepareBegin]) * 1e-6;
                m_sum[1] += double(t[FlowEnd] - t[FlowBegin]) * 1e-6;
                m_sum[2] += double(t[InterpolationEnd] - t[FlowEnd]) * 1e-6;
                if (++m_frames == kLogFrames)
                {
                    Msg("* [FG] GPU per frame: prepare %.2f ms, optical flow %.2f ms, interpolation %.2f ms", m_sum[0] / m_frames,
                        m_sum[1] / m_frames, m_sum[2] / m_frames);
                    m_sum[0] = m_sum[1] = m_sum[2] = 0;
                    m_frames = 0;
                }
            }
        }
        m_written[m_slot] = 0;
    }
    ComPtr<ID3D11Query> m_queries[kSlots][MarkCount];
    u32 m_written[kSlots] = {};
    u32 m_slot = 0, m_frames = 0;
    double m_sum[3] = {};
};

        class Generator
        {
        public:
            ~Generator()
            {
                Destroy();
            }
            // Records the scene inputs of this frame (depth, motion vectors, camera). False: not generating.
            bool Prepare();
            // Interpolates between the previous and this back buffer and presents it. False: nothing shown.
            bool Present(IDXGISwapChain *swapChain, UINT interval, UINT flags);
            // Copies the back buffer before the 2D HUD is drawn: the source of interpolation, so the HUD is not
            // interpolated (the SDK puts the current HUD over the generated frame).
            void CaptureHudless();
            void Destroy();

        private:
            bool Create(dlss::Size render, dlss::Size display);
            bool Check(FfxErrorCode result, const char *stage);
            bool Texture(const FfxCreateResourceDescription &description, ComPtr<ID3D11Texture2D> &out);
            static FfxResource Resource(ID3D11Texture2D *texture, const wchar_t *name, bool uav = false)
            {
                return ffxGetResourceDX11(texture, GetFfxResourceDescriptionDX11(texture), name,
                                          uav ? FFX_RESOURCE_STATE_UNORDERED_ACCESS : FFX_RESOURCE_STATE_COMPUTE_READ);
            }

            ComPtr<ID3D11Device> m_device;
            ComPtr<ID3D11DeviceContext> m_context;
            ComPtr<ID3D11SamplerState> m_linearClamp;
            std::vector<uint64_t> m_scratch; // the backend wants aligned, zeroed storage
            FfxInterface m_interface{};
            // The SDK contexts are large: off the stack.
            std::unique_ptr<FfxFrameInterpolationContext> m_fi;
            std::unique_ptr<FfxOpticalflowContext> m_of;
            bool m_fiCreated = false, m_ofCreated = false, m_failed = false;
            // FI: dilated depth, dilated motion, reconstructed previous depth. OF: vectors, scene change.
            ComPtr<ID3D11Texture2D> m_dilatedDepth, m_dilatedMotion, m_previousDepth, m_flow, m_sceneChange, m_output;
            ComPtr<ID3D11Texture2D> m_hudless; // the back buffer before the 2D HUD (CaptureHudless)
            bool m_haveHudless = false;
            FfxDimensions2D m_flowSize{};
            dlss::Size m_render, m_display;

            // Why the next interpolation starts over (XR_VK_FG_DEBUG names them).
            enum ResetReason : u8
            {
                ResetNone,
                ResetCreated,    // first frame, resize, vid_restart (Create)
                ResetUnprepared, // a frame was presented without inputs (FG off for it, upscaler off, ...)
                ResetGap,        // an engine frame between this input and the last one was not an input
                ResetPosition,   // camera cut: moved more than 8 m
                ResetDirection,  // camera cut: turned more than ~75 degrees
                ResetFailed,     // Present could not interpolate a prepared frame (back buffer unavailable)
                ResetCount
            };
            // What one call of Present did; the engine presents the real frame after it in every case.
            enum PresentOutcome : u8
            {
                PresentNoInputs,        // not prepared: the real frame alone
                PresentReset,           // the SDK only recorded the frame: the real frame alone
                PresentGenerated,       // a generated frame was submitted before the real one
                PresentGeneratedFailed, // its Present call failed
                PresentFailed           // back buffer, SDK dispatch or exception: the real frame alone
            };
            // Development aid (XR_VK_FG_DEBUG): why FSR frame generation resets, real and generated presents and
            // the frame time given to it, per kLogPresents real presents; the first resets of each period one by one.
            struct Debug
            {
                static constexpr u32 kLogPresents = 300, kResetLines = 8;
                const bool enabled = getenv("XR_VK_FG_DEBUG") != nullptr;
                struct Counters
                {
                    u32 real = 0, generated = 0, generatedFailed = 0, noInputs = 0, recorded = 0, failed = 0;
                    u32 across = 0, lines = 0, deltas = 0;
                    u32 resets[ResetCount] = {};
                    double deltaSum = 0;
                    float deltaMin = FLT_MAX, deltaMax = 0;
                } c; // one period
            };
            void DebugReset(ResetReason reason, u32 gap);
            void DebugPresent(PresentOutcome outcome);

            bool m_prepared = false, m_havePrevious = false, m_reset = true;
            ResetReason m_dropReason = ResetCreated; // why m_havePrevious is false
            u32 m_previousFrame = 0;
            // The last hidden stock scope frame (r__true_pip 0, IsSVPFrame): its game frame and frame time.
            u32 m_hiddenFrame = 0;
            float m_hiddenDelta = 0;
            bool m_haveHidden = false, m_acrossHidden = false;
            uint64_t m_frameId = 0;
            Fvector m_previousPosition{}, m_previousDirection{};
            float m_near = 0, m_far = 0, m_fov = 0, m_delta = 0;
            std::chrono::steady_clock::time_point m_lastPresent{};
            float m_interval = 0; // smoothed real frame interval, seconds
            // r_fg_fsr_scope_continuity: smoothed time per engine frame and the engine frames since the last present
            u32 m_lastPresentFrame = 0, m_presentGap = 1;
            float m_frameInterval = 0;
            Timing m_timing;
            Debug m_debug;
            u32 m_reported = 0;
        };

        Generator generator;

        void Log(const char *stage, unsigned result)
        {
            Msg("! [FG] %s (0x%08X)", stage, result);
        }

        bool Generator::Check(FfxErrorCode result, const char *stage)
        {
            if (result == FFX_OK)
                return true;
            Log(stage, unsigned(result));
            return false;
        }

        bool Generator::Texture(const FfxCreateResourceDescription &description, ComPtr<ID3D11Texture2D> &out)
        {
            const auto &resource = description.resourceDescription;
            D3D11_TEXTURE2D_DESC texture{};
            texture.Width = resource.width;
            texture.Height = resource.height;
            texture.MipLevels = std::max(1u, resource.mipCount);
            texture.ArraySize = 1;
            texture.SampleDesc.Count = 1;
            switch (resource.format)
            {
            case FFX_SURFACE_FORMAT_R32_FLOAT:
                texture.Format = DXGI_FORMAT_R32_FLOAT;
                break;
            case FFX_SURFACE_FORMAT_R16G16_FLOAT:
                texture.Format = DXGI_FORMAT_R16G16_FLOAT;
                break;
            case FFX_SURFACE_FORMAT_R32_UINT:
                texture.Format = DXGI_FORMAT_R32_UINT;
                break;
            case FFX_SURFACE_FORMAT_R16G16_SINT:
                texture.Format = DXGI_FORMAT_R16G16_SINT;
                break;
            default:
                Log("unsupported shared resource format", unsigned(resource.format));
                return false;
            }
            texture.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            const HRESULT hr = m_device->CreateTexture2D(&texture, nullptr, &out);
            if (FAILED(hr))
                Log("shared resource allocation", unsigned(hr));
            return SUCCEEDED(hr);
        }

        bool Generator::Create(dlss::Size render, dlss::Size display)
        try
        {
            Destroy();
            m_device = HW.pDevice;
            m_device->GetImmediateContext(&m_context);
            D3D11_SAMPLER_DESC sampler{};
            sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            sampler.MaxLOD = D3D11_FLOAT32_MAX;
            sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
            sampler.MaxAnisotropy = 1;
            HRESULT hr = m_device->CreateSamplerState(&sampler, &m_linearClamp);
            if (FAILED(hr))
            {
                Log("sampler allocation", unsigned(hr));
                Destroy();
                return false;
            }

            const size_t contexts = FFX_FRAMEINTERPOLATION_CONTEXT_COUNT + FFX_OPTICALFLOW_CONTEXT_COUNT;
            const size_t bytes = ffxGetScratchMemorySizeDX11(contexts);
            m_scratch.assign((bytes + sizeof(uint64_t) - 1) / sizeof(uint64_t), 0);
            if (!Check(ffxGetInterfaceDX11(&m_interface, ffxGetDeviceDX11(m_device.Get()), m_scratch.data(), bytes, contexts),
                       "DX11 interface"))
            {
                Destroy();
                return false;
            }

            FfxComputeScope scope(m_context.Get());
            FfxOpticalflowContextDescription of{};
            of.backendInterface = m_interface;
            of.resolution = {display.width, display.height};
            m_of = std::make_unique<FfxOpticalflowContext>();
            m_ofCreated = true; // Destroy unwinds a partially created context
            if (!Check(ffxOpticalflowContextCreate(m_of.get(), &of), "optical flow context creation"))
            {
                Destroy();
                return false;
            }
            FfxOpticalflowSharedResourceDescriptions flow{};
            if (!Check(ffxOpticalflowGetSharedResourceDescriptions(m_of.get(), &flow), "optical flow resources") ||
                !Texture(flow.opticalFlowVector, m_flow) || !Texture(flow.opticalFlowSCD, m_sceneChange))
            {
                Destroy();
                return false;
            }
            m_flowSize = {flow.opticalFlowVector.resourceDescription.width, flow.opticalFlowVector.resourceDescription.height};

            FfxFrameInterpolationContextDescription fi{};
            fi.backendInterface = m_interface;
            // Render-resolution, non-jittered motion vectors (SSS: current minus previous UV) and standard depth.
            fi.flags = 0;
            fi.maxRenderSize = {render.width, render.height};
            fi.displaySize = {display.width, display.height};
            fi.backBufferFormat = FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
            m_fi = std::make_unique<FfxFrameInterpolationContext>();
            m_fiCreated = true;
            if (!Check(ffxFrameInterpolationContextCreate(m_fi.get(), &fi), "frame interpolation context creation"))
            {
                Destroy();
                return false;
            }
            FfxFrameInterpolationSharedResourceDescriptions shared{};
            if (!Check(ffxFrameInterpolationGetSharedResourceDescriptions(m_fi.get(), &shared), "frame interpolation resources") ||
                !Texture(shared.dilatedDepth, m_dilatedDepth) || !Texture(shared.dilatedMotionVectors, m_dilatedMotion) ||
                !Texture(shared.reconstructedPrevNearestDepth, m_previousDepth))
            {
                Destroy();
                return false;
            }

            D3D11_TEXTURE2D_DESC output{};
            output.Width = display.width;
            output.Height = display.height;
            output.MipLevels = output.ArraySize = output.SampleDesc.Count = 1;
            output.Format = DXGI_FORMAT_R8G8B8A8_UNORM; // the back buffer's (dx10HW.cpp, without HDR10)
            output.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            hr = m_device->CreateTexture2D(&output, nullptr, &m_output);
            if (FAILED(hr))
            {
                Log("output allocation", unsigned(hr));
                Destroy();
                return false;
            }
            m_render = render;
            m_display = display;
            m_havePrevious = false;
            m_dropReason = ResetCreated;
            Msg("* [FG] FSR frame generation ready: render %ux%u, display %ux%u, optical flow %ux%u", render.width, render.height,
                display.width, display.height, m_flowSize.width, m_flowSize.height);
            return true;
        }
        catch (...)
        {
            // The DX11 backend throws on failed allocations; keep that out of the engine.
            Log("creation exception", unsigned(E_FAIL));
            Destroy();
            return false;
        }

        void Generator::Destroy()
        {
            if (m_fiCreated)
                Check(ffxFrameInterpolationContextDestroy(m_fi.get()), "frame interpolation context release");
            if (m_ofCreated)
                Check(ffxOpticalflowContextDestroy(m_of.get()), "optical flow context release");
            m_fiCreated = m_ofCreated = false;
            m_fi.reset();
            m_of.reset();
            m_scratch.clear();
            m_interface = {};
            if (m_output)
                xrvk_present_forget_sources(); // a new output image may reuse the handle
            // ComPtr's operator& releases: reset each one.
            for (ComPtr<ID3D11Texture2D> *t : {std::addressof(m_dilatedDepth), std::addressof(m_dilatedMotion), std::addressof(m_previousDepth),
                                                std::addressof(m_flow), std::addressof(m_sceneChange), std::addressof(m_output)})
                t->Reset();
            m_hudless.Reset();
            m_haveHudless = false;
            m_linearClamp.Reset();
            m_context.Reset();
            m_device.Reset();
            m_render = m_display = {};
            m_prepared = m_havePrevious = false;
        }

        bool Generator::Prepare()
        try
        {
            m_prepared = false;
            auto &svp = Device.m_SecondViewport;
            if (svp.IsSVPFrame())
            {
                // Stock 3D scope (r__true_pip 0): the whole engine frame is the scope view and is not presented
                // (dxRenderDeviceRender.cpp), so the last presented frame stays the last main-view input.
                if (!svp.singleFrame)
                {
                    m_hiddenFrame = Core.dwFrame;
                    m_hiddenDelta = Device.fTimeDelta;
                    m_haveHidden = true;
                }
                return false;
            }
            if (ps_r_frame_generation != Fsr || m_failed || !dlss::Active())
                return false;
            ID3D11Texture2D *depth = dlss::SceneDepthTexture();
            ID3D11Texture2D *motion = RImplementation.Target->rt_ssfx_motion_vectors->pSurface;
            if (!depth || !motion)
                return false;
            const dlss::Size render{dlss::RenderWidth(), dlss::RenderHeight()};
            const dlss::Size display{Device.dwWidth, Device.dwHeight};
            if (!m_fiCreated || render.width != m_render.width || render.height != m_render.height ||
                display.width != m_display.width || display.height != m_display.height)
                if (!Create(render, display))
                {
                    m_failed = true;
                    return false;
                }

            // Camera cuts as in the DX12 path (FrameGeneration.cpp): no interpolation across them.
            const u32 gap = Core.dwFrame - m_previousFrame;
            // r_fg_fsr_scope_continuity: exactly one hidden stock scope frame since the last input, which therefore is
            // still the last presented frame; interpolate across it instead of starting over after every one.
            m_acrossHidden = ps_r_fg_fsr_scope_continuity && gap == 2 && m_haveHidden && m_hiddenFrame == m_previousFrame + 1;
            ResetReason reason = ResetNone;
            if (!m_havePrevious)
                reason = m_dropReason;
            else if (gap != 1 && !m_acrossHidden)
                reason = ResetGap;
            else if (m_previousPosition.distance_to_sqr(Device.vCameraPosition) > 64.f)
                reason = ResetPosition;
            else if (m_previousDirection.dotproduct(Device.vCameraDirection) < .25f)
                reason = ResetDirection;
            m_reset = reason != ResetNone;
            m_near = -Device.mProject._43 / Device.mProject._33;
            m_far = -Device.mProject._43 / (Device.mProject._33 - 1.f);
            m_fov = 2.f * atanf(1.f / Device.mProject._22);
            // The time since the last input: across a hidden scope frame, both frames.
            m_delta = std::max((Device.fTimeDelta + (m_acrossHidden ? m_hiddenDelta : 0.f)) * 1000.f, 0.1f);
            if (m_debug.enabled)
                DebugReset(reason, gap);
            const auto jitter = dlss::RasterJitter();
            const auto scale = dlss::MotionScale(render);

            FfxFrameInterpolationPrepareDescription prepare{};
            prepare.commandList = ffxGetCommandListDX11(m_context.Get());
            prepare.renderSize = {render.width, render.height};
            prepare.jitterOffset = {jitter.x, jitter.y};
            prepare.motionVectorScale = {scale.x, scale.y};
            prepare.frameTimeDelta = m_delta;
            prepare.cameraNear = m_near;
            prepare.cameraFar = m_far;
            prepare.viewSpaceToMetersFactor = 1.f;
            prepare.cameraFovAngleVertical = m_fov;
            prepare.depth = Resource(depth, L"FG depth");
            prepare.motionVectors = Resource(motion, L"FG motion");
            prepare.frameID = ++m_frameId;
            prepare.dilatedDepth = Resource(m_dilatedDepth.Get(), L"FG dilated depth", true);
            prepare.dilatedMotionVectors = Resource(m_dilatedMotion.Get(), L"FG dilated motion", true);
            prepare.reconstructedPrevDepth = Resource(m_previousDepth.Get(), L"FG reconstructed depth", true);
            {
                FfxComputeScope scope(m_context.Get());
m_timing.Stamp(m_device.Get(), m_context.Get(), Timing::PrepareBegin);
                if (!Check(ffxFrameInterpolationPrepare(m_fi.get(), &prepare), "prepare failed; frame generation off"))
                {
                    m_failed = true;
                    return false;
                }
m_timing.Stamp(m_device.Get(), m_context.Get(), Timing::PrepareEnd);
            }
            m_previousFrame = Core.dwFrame;  // game frame: true PiP steps dwFrame twice
            m_previousPosition = Device.vCameraPosition;
            m_previousDirection = Device.vCameraDirection;
            m_prepared = true;
            return true;
        }
        catch (...)
        {
            Log("prepare exception; frame generation off", unsigned(E_FAIL));
            m_failed = true;
            return false;
        }

        const char *const ResetNames[] = {"none", "created (start, resize, vid_restart)", "frame presented without inputs",
                                          "frame gap", "camera cut (position)", "camera cut (direction)",
                                          "previous frame not interpolated (back buffer unavailable)"};
        static_assert(sizeof(ResetNames) / sizeof(ResetNames[0]) == 7, "one name per Generator::ResetReason");

        void Generator::DebugReset(ResetReason reason, u32 gap)
        {
            Debug::Counters &d = m_debug.c;
            d.deltaSum += m_delta;
            d.deltaMin = std::min(d.deltaMin, m_delta);
            d.deltaMax = std::max(d.deltaMax, m_delta);
            ++d.deltas;
            if (reason == ResetNone)
            {
                d.across += m_acrossHidden;
                return;
            }
            ++d.resets[reason];
            if (d.lines++ < Debug::kResetLines)
            {
                auto &svp = Device.m_SecondViewport;
                Msg("* [FG] FSR reset: %s (game frame %u, gap %u, last hidden scope frame %u, scope %s, frameDelay %u, input delta %.2f ms)",
                    ResetNames[reason], Core.dwFrame, m_havePrevious ? gap : 0u, m_haveHidden ? m_hiddenFrame : 0u,
                    !svp.IsSVPActive() ? "off" : svp.singleFrame ? "true PiP" : "stock", unsigned(svp.GetSVPFrameDelay()), m_delta);
            }
        }

        void Generator::DebugPresent(PresentOutcome outcome)
        {
            Debug::Counters &d = m_debug.c;
            ++d.real;
            switch (outcome)
            {
            case PresentNoInputs: ++d.noInputs; break;
            case PresentReset: ++d.recorded; break;
            case PresentGenerated: ++d.generated; break;
            case PresentGeneratedFailed: ++d.generatedFailed; break;
            case PresentFailed: ++d.failed; break;
            }
            if (d.real < Debug::kLogPresents)
                return;
            auto &svp = Device.m_SecondViewport;
            Msg("* [FG] FSR %u real presents: %u after a generated one (%u generated Present calls failed), %u without inputs, "
                "%u only recorded (reset), %u FG failed; resets: created %u, no inputs %u, gap %u, cut position %u, "
                "cut direction %u, failed %u; continued across a hidden scope frame %u; input delta ms avg %.2f min %.2f max %.2f; "
                "scope %s, frameDelay %u; r_fg_fsr_scope_continuity %d",
                d.real, d.generated, d.generatedFailed, d.noInputs, d.recorded, d.failed, d.resets[ResetCreated],
                d.resets[ResetUnprepared], d.resets[ResetGap], d.resets[ResetPosition], d.resets[ResetDirection],
                d.resets[ResetFailed], d.across, d.deltas ? d.deltaSum / d.deltas : 0.0, d.deltas ? d.deltaMin : 0.f, d.deltaMax,
                !svp.IsSVPActive() ? "off" : svp.singleFrame ? "true PiP" : "stock", unsigned(svp.GetSVPFrameDelay()),
                ps_r_fg_fsr_scope_continuity);
            d = Debug::Counters{};
        }

        void Generator::CaptureHudless()

        {

            m_haveHudless = false;

            if (!m_prepared || !HW.m_pSwapChain)

                return;

            ComPtr<ID3D11Texture2D> backBuffer;

            if (FAILED(HW.m_pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(backBuffer.GetAddressOf()))))

                return;

            D3D11_TEXTURE2D_DESC desc{};

            backBuffer->GetDesc(&desc);

            if (desc.Width != m_display.width || desc.Height != m_display.height || desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM)

                return;

            if (!m_hudless)

            {

                desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

                desc.MiscFlags = 0;

                if (FAILED(m_device->CreateTexture2D(&desc, nullptr, &m_hudless)))

                    return;

            }

            m_context->CopyResource(m_hudless.Get(), backBuffer.Get());

            m_haveHudless = true;

        }


        bool Generator::Present(IDXGISwapChain *swapChain, UINT interval, UINT flags)
        try
        {
            // XR_VK_FG_DEBUG: the engine presents the real frame after every call, whatever happens here.
            struct Count
            {
                Generator &g;
                PresentOutcome outcome;
                ~Count()
                {
                    if (g.m_debug.enabled)
                        g.DebugPresent(outcome);
                }
            } count{*this, PresentFailed};
            const auto now = std::chrono::steady_clock::now();
            // Engine frames since the last present: 2 after a hidden stock scope frame.
            const u32 frames = Core.dwFrame - m_lastPresentFrame;
            m_lastPresentFrame = Core.dwFrame;
            m_presentGap = frames >= 1 && frames <= 8 ? frames : 1;
            if (m_lastPresent.time_since_epoch().count())
            {
                const float dt = std::chrono::duration<float>(now - m_lastPresent).count();
                m_interval = m_interval > 0 ? m_interval * .9f + dt * .1f : dt;
                if (frames >= 1 && frames <= 8)
                {
                    const float perFrame = dt / float(frames);
                    m_frameInterval = m_frameInterval > 0 ? m_frameInterval * .9f + perFrame * .1f : perFrame;
                }
            }
            m_lastPresent = now;
            if (!m_prepared)
            {
                if (m_havePrevious)
                    m_dropReason = ResetUnprepared;
                m_havePrevious = false;
                count.outcome = PresentNoInputs;
                return false;
            }
            m_prepared = false;
            ComPtr<ID3D11Texture2D> backBuffer;
            if (FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(backBuffer.GetAddressOf()))))
            {
                // Prepare already took this frame's inputs and camera, but the SDK did not record this frame: the next
                // input must not interpolate against the older history (not even across a hidden scope frame).
                m_havePrevious = false;
                m_dropReason = ResetFailed;
                return false;
            }
            // The first frame after a (re)start or a cut has nothing to interpolate from: the SDK only records it.
            const bool reset = m_reset || !m_havePrevious;
            {
                FfxComputeScope scope(m_context.Get());
m_timing.Stamp(m_device.Get(), m_context.Get(), Timing::FlowBegin);
                FfxOpticalflowDispatchDescription of{};
                of.commandList = ffxGetCommandListDX11(m_context.Get());
                of.color = m_haveHudless ? Resource(m_hudless.Get(), L"FG HUD-less") : Resource(backBuffer.Get(), L"FG back buffer");
                of.opticalFlowVector = Resource(m_flow.Get(), L"FG optical flow", true);
                of.opticalFlowSCD = Resource(m_sceneChange.Get(), L"FG scene change", true);
                of.reset = reset;
                of.backbufferTransferFunction = FFX_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
                of.minMaxLuminance = {0.f, 1.f};
                if (!Check(ffxOpticalflowContextDispatch(m_of.get(), &of), "optical flow failed; frame generation off"))
                {
                    m_failed = true;
                    return false;
                }
m_timing.Stamp(m_device.Get(), m_context.Get(), Timing::FlowEnd);

                FfxFrameInterpolationDispatchDescription fi{};
                fi.commandList = ffxGetCommandListDX11(m_context.Get());
                fi.displaySize = {m_display.width, m_display.height};
                fi.renderSize = {m_render.width, m_render.height};
                fi.currentBackBuffer = Resource(backBuffer.Get(), L"FG back buffer");
                if (m_haveHudless)
                {
                    fi.currentBackBuffer_HUDLess = Resource(m_hudless.Get(), L"FG HUD-less");
                    static bool reported = false;
                    if (!reported)
                        Msg("* [FG] interpolating the scene without the HUD (HUD-less copy before the 2D HUD)");
                    reported = true;
                }
                m_haveHudless = false;
                fi.output = Resource(m_output.Get(), L"FG output", true);
                fi.interpolationRect = {0, 0, int(m_display.width), int(m_display.height)};
                fi.opticalFlowVector = Resource(m_flow.Get(), L"FG optical flow");
                fi.opticalFlowSceneChangeDetection = Resource(m_sceneChange.Get(), L"FG scene change");
                fi.opticalFlowBufferSize = m_flowSize;
                fi.opticalFlowScale = {1.f / float(m_display.width), 1.f / float(m_display.height)};
                fi.opticalFlowBlockSize = 8;
                fi.cameraNear = m_near;
                fi.cameraFar = m_far;
                fi.cameraFovAngleVertical = m_fov;
                fi.viewSpaceToMetersFactor = 1.f;
                fi.frameTimeDelta = m_delta;
                fi.reset = reset;
                fi.backBufferTransferFunction = FFX_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
                fi.minMaxLuminance[0] = 0.f;
                fi.minMaxLuminance[1] = 1.f;
                fi.frameID = m_frameId;
                fi.dilatedDepth = Resource(m_dilatedDepth.Get(), L"FG dilated depth");
                fi.dilatedMotionVectors = Resource(m_dilatedMotion.Get(), L"FG dilated motion");
                fi.reconstructedPrevDepth = Resource(m_previousDepth.Get(), L"FG reconstructed depth");
                // The passes' only sampler, s_LinearClamp, is at s0 (Fsr3ShadersVK.cpp checks every permutation).
                ID3D11SamplerState *samplers[] = {m_linearClamp.Get()};
                m_context->CSSetSamplers(0, 1, samplers);
                if (!Check(ffxFrameInterpolationDispatch(m_fi.get(), &fi), "interpolation failed; frame generation off"))
                {
                    m_failed = true;
                    return false;
                }
m_timing.Stamp(m_device.Get(), m_context.Get(), Timing::InterpolationEnd);
            }
            const bool show = m_havePrevious && !reset;
            m_havePrevious = true;
            if (!show)
            {
                count.outcome = PresentReset;
                return false;
            }
            if (m_reported++ == 0)
                Msg("* [FG] first generated frame presented (engine frame %u)", Device.dwFrame);
            xrvk_present_source(swapChain, m_output.Get());
            xrvk_present_after(swapChain, 0);
            count.outcome = SUCCEEDED(swapChain->Present(interval, flags)) ? PresentGenerated : PresentGeneratedFailed;
            // Development aid: show only generated frames (the engine's Present repeats this one), so a
            // screenshot (XR_VK_SCREENSHOT) is sure to catch one.
            static const bool generatedOnly = getenv("XR_VK_FG_GENERATED_ONLY") != nullptr;
            if (generatedOnly)
                xrvk_present_source(swapChain, m_output.Get());
            // The real frame follows half a real frame interval later: the present thread (vkDXGI.cpp, PresentPacer)
            // waits for that, not the render thread. Capped, so one long frame does not hold the next one back.
            // XR_VK_FG_HOLD: another fraction of the interval (pacing experiments).
            static const float hold = getenv("XR_VK_FG_HOLD") ? float(atof(getenv("XR_VK_FG_HOLD"))) : .5f;
            // Also with vsync: FIFO with several swapchain images does not block each present, so without the hold
            // the generated and the real frame went out back to back (vk pacing p10 0.04 ms, p50 13 ms at 144 Hz).
            // The hold runs on the present thread and does not slow the render thread.
            // r_fg_fsr_scope_continuity: the interval of this present (engine frames since the last one times the time
            // per frame), as frameDelay 3 and more alternate one and two frames between presents.
            const float realInterval = ps_r_fg_fsr_scope_continuity && m_frameInterval > 0 ? m_frameInterval * float(m_presentGap) : m_interval;
            xrvk_present_after(swapChain, std::min(realInterval * hold, .05f));
            return true;
        }
        catch (...)
        {
            Log("dispatch exception; frame generation off", unsigned(E_FAIL));
            m_failed = true;
            return false;
        }
#ifdef XR_NGX
        // DLSS frame generation (r_frame_generation dlss / dlss3x / dlss4x): NVIDIA NGX's DLSS-G feature for Vulkan
        // (libnvidia-ngx-dlssg.so beside the binary, RTX 40 or newer; 3x/4x need what NGX reports as the most
        // generated frames). Same inputs as the FSR generator and the DX12 path (FrameGeneration.cpp, Streamline
        // constants); the generated frames go out through the same present pacing, evenly between real frames.
        class DlssGenerator
        {
        public:
            ~DlssGenerator()
            {
                Destroy();
            }
            bool Prepare();
            void CaptureHudless();
            bool Present(IDXGISwapChain *swapChain, UINT interval, UINT flags);
            void Destroy();
            // The most frames DLSS-G generates per real frame here, 0: unavailable. Probed once.
            unsigned FramesMax();

        private:
            bool Acquire();
            bool Create(VkFormat format, dlss::Size render, dlss::Size display);
            bool Check(NVSDK_NGX_Result result, const char *stage)
            {
                if (NVSDK_NGX_SUCCEED(result))
                    return true;
                const wchar_t *text = GetNGXResultAsString(result);
                Msg("! [FG] DLSS frame generation: %s: %ls (0x%08X)", stage, text ? text : L"unknown", unsigned(result));
                return false;
            }

            NVSDK_NGX_Parameter *m_caps = nullptr, *m_params = nullptr;
            NVSDK_NGX_Handle *m_feature = nullptr;
            bool m_acquired = false, m_failed = false, m_prepared = false, m_havePrevious = false, m_haveHudless = false;
            int m_framesMax = -1;
            ComPtr<ID3D11Texture2D> m_outputs[3], m_hudless;
            ID3D11Texture2D *m_depth = nullptr, *m_motion = nullptr;
            dlss::Size m_render, m_display;
            VkFormat m_format = VK_FORMAT_UNDEFINED;
            NVSDK_NGX_DLSSG_Opt_Eval_Params m_eval{};
            Fmatrix m_previousTransform{};
            Fvector m_previousPosition{}, m_previousDirection{};
            float m_previousFov = 0;
            u32 m_previousFrame = 0, m_reported = 0;
            std::chrono::steady_clock::time_point m_lastPresent{};
            float m_interval = 0;
        };

        DlssGenerator dlssGenerator;

        void NgxFgLog(const char *stage, unsigned result)
        {
            Msg("! [FG] DLSS frame generation: %s (0x%08X)", stage, result);
        }

        // A view of the whole image for one evaluation, destroyed once the GPU finished the frame.
        bool NgxResource(ID3D11Texture2D *texture, bool readWrite, NVSDK_NGX_Resource_VK &out)
        {
            xrvk::ExternalImage img;
            if (!texture || !xrvk::external_image(texture, img))
                return false;
            xrvk::Core *c = xrvk::core();
            VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vi.image = img.image;
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = img.format;
            vi.subresourceRange = {img.aspect, 0, 1, 0, 1};
            VkImageView view = VK_NULL_HANDLE;
            if (vkCreateImageView(c->device, &vi, nullptr, &view) != VK_SUCCESS)
                return false;
            c->defer([view]() { vkDestroyImageView(xrvk::core()->device, view, nullptr); });
            out = NVSDK_NGX_Create_ImageView_Resource_VK(view, img.image, vi.subresourceRange, img.format, img.width, img.height, readWrite);
            return true;
        }

        bool DlssGenerator::Acquire()
        {
            if (m_acquired)
                return true;
            string_path folder;
            FS.update_path(folder, "$app_data_root$", "");
            wchar_t cache[MAX_PATH] = {};
            if (!MultiByteToWideChar(CP_ACP, 0, folder, -1, cache, MAX_PATH))
                return false;
            m_caps = dlss::ngxvk::Acquire(cache, NgxFgLog);
            m_acquired = m_caps != nullptr;
            return m_acquired;
        }

        unsigned DlssGenerator::FramesMax()
        {
            if (m_framesMax >= 0)
                return unsigned(m_framesMax);
            m_framesMax = 0;
            if (HW.Caps.id_vendor != 0x10DE || !Acquire())
                return 0;
            int available = 0;
            if (NVSDK_NGX_SUCCEED(m_caps->Get(NVSDK_NGX_Parameter_FrameGeneration_Available, &available)) && available)
            {
                unsigned max = 0;
                // Absent from older runtimes: 2x only.
                if (NVSDK_NGX_FAILED(m_caps->Get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &max)) || !max)
                    max = 1;
                m_framesMax = int(std::min(max, 3u));
            }
            Msg("[FG] DLSS frame generation probe: %s (most generated frames %d)", m_framesMax ? "available" : "unavailable", m_framesMax);
            // Keep NGX loaded only while DLSS-G is selected.
            if (!IsDlss(ps_r_frame_generation))
                Destroy();
            return unsigned(m_framesMax);
        }

        bool DlssGenerator::Create(VkFormat format, dlss::Size render, dlss::Size display)
        {
            if (m_feature)
            {
                xrvk::core()->wait_idle(); // frames in flight may still use it
                Check(NVSDK_NGX_VULKAN_ReleaseFeature(m_feature), "feature release");
                m_feature = nullptr;
            }
            if (!m_params && !Check(NVSDK_NGX_VULKAN_AllocateParameters(&m_params), "parameter allocation"))
                return false;
            NVSDK_NGX_DLSSG_Create_Params create{};
            create.Width = display.width;
            create.Height = display.height;
            create.NativeBackbufferFormat = unsigned(format);
            create.RenderWidth = render.width;
            create.RenderHeight = render.height;
            create.DynamicResolutionScaling = false;
            NVSDK_NGX_Result result = NVSDK_NGX_Result_Fail;
            ComPtr<ID3D11DeviceContext> context;
            HW.pDevice->GetImmediateContext(&context);
            xrvk::record_external(context.Get(), nullptr, 0, [&](VkCommandBuffer cb) {
                result = NGX_VK_CREATE_DLSSG(cb, 1, 1, &m_feature, m_params, &create);
            });
            if (!Check(result, "feature creation"))
            {
                m_feature = nullptr;
                return false;
            }
            xrvk_present_forget_sources();
            for (ComPtr<ID3D11Texture2D> &out : m_outputs)
            {
                D3D11_TEXTURE2D_DESC desc{};
                desc.Width = display.width;
                desc.Height = display.height;
                desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
                desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; // the back buffer's (dx10HW.cpp, without HDR10)
                desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
                out.Reset();
                if (FAILED(HW.pDevice->CreateTexture2D(&desc, nullptr, &out)))
                {
                    NgxFgLog("output allocation", unsigned(E_OUTOFMEMORY));
                    return false;
                }
            }
            m_format = format;
            m_render = render;
            m_display = display;
            m_havePrevious = false;
            Msg("* [FG] DLSS frame generation ready: render %ux%u, display %ux%u, up to %d generated frames", render.width, render.height,
                display.width, display.height, m_framesMax);
            return true;
        }

        void DlssGenerator::Destroy()
        {
            if (m_feature || m_params)
                xrvk::core()->wait_idle();
            if (m_feature)
                Check(NVSDK_NGX_VULKAN_ReleaseFeature(m_feature), "feature release");
            if (m_params)
                Check(NVSDK_NGX_VULKAN_DestroyParameters(m_params), "parameter release");
            m_feature = nullptr;
            m_params = nullptr;
            if (m_acquired)
                dlss::ngxvk::Release();
            m_acquired = false;
            m_caps = nullptr;
            if (m_outputs[0])
                xrvk_present_forget_sources();
            for (ComPtr<ID3D11Texture2D> &out : m_outputs)
                out.Reset();
            m_hudless.Reset();
            m_haveHudless = m_prepared = m_havePrevious = false;
            m_render = m_display = {};
            m_format = VK_FORMAT_UNDEFINED;
        }

        bool DlssGenerator::Prepare()
        {
            m_prepared = false;
            if (!IsDlss(ps_r_frame_generation) || m_failed || !dlss::Active() || Device.m_SecondViewport.IsSVPFrame())
                return false;
            m_depth = dlss::SceneDepthTexture();
            m_motion = RImplementation.Target->rt_ssfx_motion_vectors->pSurface;
            if (!m_depth || !m_motion || !FramesMax())
                return false;
            // Camera cuts and matrices as in the DX12 path (FrameGeneration.cpp CaptureScene).
            const u32 maxGap = Device.m_SecondViewport.IsSVPActive() ? Device.m_SecondViewport.GetSVPFrameDelay() : 1;
            const bool cut = !m_havePrevious || Device.dwFrame <= m_previousFrame || Device.dwFrame - m_previousFrame > maxGap ||
                             m_previousPosition.distance_to_sqr(Device.vCameraPosition) > 64.f ||
                             m_previousDirection.dotproduct(Device.vCameraDirection) < .25f || _abs(m_previousFov - Device.fFOV) > 10.f;
            Fmatrix inverseProjection, inverseCurrent, clipToPrevious, previousToClip;
            D3DXMatrixInverse((D3DXMATRIX *)&inverseProjection, nullptr, (D3DXMATRIX *)&Device.mProject);
            D3DXMatrixInverse((D3DXMATRIX *)&inverseCurrent, nullptr, (D3DXMATRIX *)&Device.mFullTransform);
            clipToPrevious.mul(cut ? Device.mFullTransform : m_previousTransform, inverseCurrent);
            D3DXMatrixInverse((D3DXMATRIX *)&previousToClip, nullptr, (D3DXMATRIX *)&clipToPrevious);
            static_assert(sizeof(Fmatrix) == sizeof(m_eval.cameraViewToClip), "Fmatrix layout");
            static const Fmatrix identity = Fidentity;
            NVSDK_NGX_DLSSG_Opt_Eval_Params &e = m_eval;
            e = NVSDK_NGX_DLSSG_Opt_Eval_Params{};
            memcpy(e.cameraViewToClip, &Device.mProject, sizeof(Fmatrix));
            memcpy(e.clipToCameraView, &inverseProjection, sizeof(Fmatrix));
            memcpy(e.clipToLensClip, &identity, sizeof(Fmatrix));
            memcpy(e.clipToPrevClip, &clipToPrevious, sizeof(Fmatrix));
            memcpy(e.prevClipToClip, &previousToClip, sizeof(Fmatrix));
            const auto jitter = dlss::RasterJitter();
            e.jitterOffset[0] = jitter.x;
            e.jitterOffset[1] = jitter.y;
            // SSS stores current UV minus previous UV
            e.mvecScale[0] = e.mvecScale[1] = -1.f;
            const Fvector *vectors[] = {&Device.vCameraPosition, &Device.vCameraTop, &Device.vCameraRight, &Device.vCameraDirection};
            float *targets[] = {e.cameraPos, e.cameraUp, e.cameraRight, e.cameraFwd};
            for (int i = 0; i < 4; ++i)
            {
                targets[i][0] = vectors[i]->x;
                targets[i][1] = vectors[i]->y;
                targets[i][2] = vectors[i]->z;
            }
            e.cameraNear = -Device.mProject._43 / Device.mProject._33;
            e.cameraFar = -Device.mProject._43 / (Device.mProject._33 - 1.f);
            e.cameraFOV = 2.f * atanf(1.f / Device.mProject._22);
            e.cameraAspectRatio = Device.mProject._22 / Device.mProject._11;
            e.depthInverted = false;
            e.cameraMotionIncluded = true;
            e.reset = cut;
            e.motionVectorsInvalidValue = FLT_MAX; // Streamline's default: no vector is marked invalid
            const dlss::Size render{dlss::RenderWidth(), dlss::RenderHeight()};
            e.mvecsSubrectSize = e.depthSubrectSize = {render.width, render.height};
            e.hudLessSubrectSize = e.backbufferSubrectSize = {Device.dwWidth, Device.dwHeight};
            m_previousFrame = Device.dwFrame;
            m_previousTransform = Device.mFullTransform;
            m_previousPosition = Device.vCameraPosition;
            m_previousDirection = Device.vCameraDirection;
            m_previousFov = Device.fFOV;
            m_prepared = true;
            return true;
        }

        void DlssGenerator::CaptureHudless()
        {
            m_haveHudless = false;
            if (!m_prepared || !HW.m_pSwapChain)
                return;
            ComPtr<ID3D11Texture2D> backBuffer;
            if (FAILED(HW.m_pSwapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(backBuffer.GetAddressOf()))))
                return;
            D3D11_TEXTURE2D_DESC desc{};
            backBuffer->GetDesc(&desc);
            if (desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM)
                return;
            if (m_hudless)
            {
                D3D11_TEXTURE2D_DESC have{};
                m_hudless->GetDesc(&have);
                if (have.Width != desc.Width || have.Height != desc.Height)
                    m_hudless.Reset();
            }
            if (!m_hudless)
            {
                desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                desc.MiscFlags = 0;
                if (FAILED(HW.pDevice->CreateTexture2D(&desc, nullptr, &m_hudless)))
                    return;
            }
            ComPtr<ID3D11DeviceContext> context;
            HW.pDevice->GetImmediateContext(&context);
            context->CopyResource(m_hudless.Get(), backBuffer.Get());
            m_haveHudless = true;
        }

        bool DlssGenerator::Present(IDXGISwapChain *swapChain, UINT interval, UINT flags)
        {
            const auto now = std::chrono::steady_clock::now();
            if (m_lastPresent.time_since_epoch().count())
            {
                const float dt = std::chrono::duration<float>(now - m_lastPresent).count();
                m_interval = m_interval > 0 ? m_interval * .9f + dt * .1f : dt;
            }
            m_lastPresent = now;
            if (!m_prepared)
            {
                m_havePrevious = false;
                return false;
            }
            m_prepared = false;
            ComPtr<ID3D11Texture2D> backBuffer;
            if (FAILED(swapChain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void **>(backBuffer.GetAddressOf()))))
                return false;
            xrvk::ExternalImage bb;
            if (!xrvk::external_image(backBuffer.Get(), bb))
                return false;
            const dlss::Size render{dlss::RenderWidth(), dlss::RenderHeight()};
            const dlss::Size display{bb.width, bb.height};
            if (!m_feature || bb.format != m_format || display.width != m_display.width || display.height != m_display.height ||
                render.width != m_render.width || render.height != m_render.height)
                if (!Create(bb.format, render, display))
                {
                    m_failed = true;
                    Msg("! [FG] DLSS frame generation off for this session");
                    return false;
                }
            const unsigned frames = std::min(ps_r_frame_generation == 1 ? 1u : ps_r_frame_generation - 1u, FramesMax());
            NVSDK_NGX_Resource_VK color{}, depth{}, motion{}, hudless{}, outputs[3]{};
            const bool hud = m_haveHudless && NgxResource(m_hudless.Get(), false, hudless);
            m_haveHudless = false;
            if (!NgxResource(backBuffer.Get(), false, color) || !NgxResource(m_depth, false, depth) || !NgxResource(m_motion, false, motion))
                return false;
            for (unsigned i = 0; i < frames; ++i)
                if (!NgxResource(m_outputs[i].Get(), true, outputs[i]))
                    return false;
            const bool reset = m_eval.reset || !m_havePrevious;
            m_eval.reset = reset;
            m_eval.multiFrameCount = frames;
            ComPtr<ID3D11DeviceContext> context;
            HW.pDevice->GetImmediateContext(&context);
            for (unsigned i = 0; i < frames; ++i)
            {
                NVSDK_NGX_VK_DLSSG_Eval_Params eval{};
                eval.pBackbuffer = &color;
                eval.pDepth = &depth;
                eval.pMVecs = &motion;
                eval.pHudless = hud ? &hudless : nullptr;
                eval.pOutputInterpFrame = &outputs[i];
                m_eval.multiFrameIndex = i + 1;
                ID3D11Resource *used[] = {backBuffer.Get(), m_depth, m_motion, m_outputs[i].Get(), hud ? m_hudless.Get() : nullptr};
                NVSDK_NGX_Result result = NVSDK_NGX_Result_Fail;
                xrvk::record_external(context.Get(), used, hud ? 5 : 4, [&](VkCommandBuffer cb) {
                    result = NGX_VK_EVALUATE_DLSSG(cb, m_feature, m_params, &eval, &m_eval);
                });
                if (!Check(result, "evaluation failed; frame generation off"))
                {
                    m_failed = true;
                    return false;
                }
            }
            const bool show = m_havePrevious && !reset;
            m_havePrevious = true;
            if (!show)
                return false;
            if (m_reported++ == 0)
                Msg("* [FG] first DLSS generated frame presented (engine frame %u, %u per real frame)", Device.dwFrame, frames);
            // Evenly between real frames: the generated ones a share of the real interval apart, the real one after
            // the last (the present thread waits, vkDXGI.cpp PresentPacer), with vsync too (see the FSR generator).
            const float step = std::min(m_interval / float(frames + 1), .05f);
            for (unsigned i = 0; i < frames; ++i)
            {
                xrvk_present_source(swapChain, m_outputs[i].Get());
                xrvk_present_after(swapChain, i ? step : 0.f);
                swapChain->Present(interval, flags);
            }
            xrvk_present_after(swapChain, step);
            return true;
        }
#endif
    } // namespace

    void BeginSimulation()
    {
    }
    void EndSimulation()
    {
    }
    void BeginRender()
    {
    }
    void EndPresent()
    {
    }
    void CaptureScene()
    {
#ifdef XR_NGX
        if (IsDlss(ps_r_frame_generation))
        {
            dlssGenerator.Prepare();
            return;
        }
#endif
        generator.Prepare();
    }
    void CaptureHudless(ID3D11Texture2D *)
    {
#ifdef XR_NGX
        if (IsDlss(ps_r_frame_generation))
        {
            dlssGenerator.CaptureHudless();
            return;
        }
#endif
        generator.CaptureHudless();
    }
    const char *RuntimeVersions()
    {
        return "FidelityFX frame interpolation 1.1.0, optical flow 1.1.1 (Vulkan, DX11 backend); DLSS-G: NGX 310.4.0 for Vulkan";
    }
    void Reset()
    {
        generator.Destroy();
#ifdef XR_NGX
        dlssGenerator.Destroy();
#endif
    }
    unsigned DlssFramesMax()
    {
#ifdef XR_NGX
        return dlssGenerator.FramesMax();
#else
        return 0;
#endif
    }
    bool ReflexLimitsFrames()
    {
        return false;
    }
    float FrameLimitScale()
    {
        return 1.f;
    }
    bool PresentGenerated(IDXGISwapChain *swapChain, unsigned interval, unsigned flags)
    {
#ifdef XR_NGX
        if (IsDlss(ps_r_frame_generation))
            return dlssGenerator.Present(swapChain, interval, flags);
#endif
        return generator.Present(swapChain, interval, flags);
    }
} // namespace fg
#endif
