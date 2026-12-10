#include "stdafx.h"
#include "DlssD3D11.h"

#ifndef XR_NGX
namespace dlss
{
    namespace ngxvk
    {
        NVSDK_NGX_Parameter *Acquire(const wchar_t *, void (*log)(const char *, unsigned))
        {
            if (log)
                log("NVIDIA NGX is not linked into this build (build/deps/ngx-310.4.0 missing)", 0);
            return nullptr;
        }
        void Release() {}
    }
    D3D11Backend::~D3D11Backend() = default;
    bool D3D11Backend::Initialize(ID3D11Device *, const wchar_t *, Log log)
    {
        if (log)
            log("NVIDIA NGX is not linked into this build (build/deps/ngx-310.4.0 missing)", 0);
        return false;
    }
    bool D3D11Backend::OptimalSize(Quality, Size, Size &render)
    {
        render = {};
        return false;
    }
    bool D3D11Backend::Create(Quality, Size, Size, bool, Preset)
    {
        return false;
    }
    void D3D11Backend::ReleaseFeature() {}
    void D3D11Backend::Shutdown() {}
    bool D3D11Backend::Evaluate(const Frame &)
    {
        return false;
    }
}
#else
#include "UpscalerDiagnostics.h"
#include "vkCore.h"
#include "vkExternal.h"
#include "../../../../sdk/DLSS/include/nvsdk_ngx_vk.h"
#include "../../../../sdk/DLSS/include/nvsdk_ngx_helpers.h"
#include "../../../../sdk/DLSS/include/nvsdk_ngx_helpers_vk.h"
#include <unistd.h>
#include <cwchar>
#include <string>

namespace dlss
{
    using Microsoft::WRL::ComPtr;

    namespace
    {
        NVSDK_NGX_PerfQuality_Value NgxQuality(Quality quality)
        {
            switch (quality)
            {
            case Quality::Quality:
            case Quality::UltraQuality:
                return NVSDK_NGX_PerfQuality_Value_MaxQuality;
            case Quality::Balanced:
                return NVSDK_NGX_PerfQuality_Value_Balanced;
            case Quality::Performance:
                return NVSDK_NGX_PerfQuality_Value_MaxPerf;
            case Quality::UltraPerformance:
                return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
            default:
                return NVSDK_NGX_PerfQuality_Value_DLAA;
            }
        }

        // NGX looks for the DLSS runtime (libnvidia-ngx-dlss.so.*) in these folders before the driver's:
        // the game binary's folder, where the release puts it.
        std::wstring ExecutableFolder()
        {
            char path[4096];
            const ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
            if (n <= 0)
                return {};
            path[n] = 0;
            if (char *slash = strrchr(path, '/'))
                *slash = 0;
            std::wstring wide(strlen(path) + 1, L'\0');
            const size_t len = mbstowcs(wide.data(), path, wide.size());
            if (len == size_t(-1))
                return {};
            wide.resize(len);
            return wide;
        }

        // NGX's log lines go to the game log only (any thread; Msg locks). XR_NGX_LOG=2: verbose.
        void NgxLog(const char *message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature)
        {
            Msg("- [NGX] %s", message);
        }

        // A view of the whole image for one evaluation; destroyed once the GPU finished the frame.
        bool MakeResource(ID3D11Texture2D *texture, bool readWrite, NVSDK_NGX_Resource_VK &out)
        {
            xrvk::ExternalImage img;
            if (!xrvk::external_image(texture, img))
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
            out = NVSDK_NGX_Create_ImageView_Resource_VK(view, img.image, vi.subresourceRange, img.format, img.width,
                                                         img.height, readWrite);
            return true;
        }
    }

    namespace ngxvk
    {
        namespace
        {
            int references = 0;
            NVSDK_NGX_Parameter *capabilities = nullptr;

            bool Ok(NVSDK_NGX_Result result, const char *stage, void (*log)(const char *, unsigned))
            {
                if (NVSDK_NGX_SUCCEED(result))
                    return true;
                if (log)
                {
                    char message[512];
                    const wchar_t *description = GetNGXResultAsString(result);
                    std::snprintf(message, sizeof(message), "%s: %ls", stage, description ? description : L"Unknown NGX error");
                    log(message, unsigned(result));
                }
                return false;
            }
        }

        NVSDK_NGX_Parameter *Acquire(const wchar_t *cachePath, void (*log)(const char *, unsigned))
        {
            if (references)
            {
                ++references;
                return capabilities;
            }
            xrvk::Core *c = xrvk::core();
            if (!cachePath || !*cachePath || !c)
            {
                if (log)
                    log("NGX initialization requires a device and a valid cache path", unsigned(E_INVALIDARG));
                return nullptr;
            }
            if (!c->ngx)
            {
                if (log)
                    log("The Vulkan device lacks the extensions NVIDIA NGX needs (VK_NVX_binary_import, "
                        "VK_NVX_image_view_handle, buffer device address): not an NVIDIA driver, or XR_VK_NO_NGX is set",
                        0);
                return nullptr;
            }
            const std::wstring folder = ExecutableFolder();
            const wchar_t *paths[] = {folder.c_str()};
            NVSDK_NGX_FeatureCommonInfo info = {};
            info.PathListInfo.Path = paths;
            info.PathListInfo.Length = folder.empty() ? 0 : 1;
            const char *verbose = getenv("XR_NGX_LOG");
            info.LoggingInfo.LoggingCallback = NgxLog;
            info.LoggingInfo.MinimumLoggingLevel =
                verbose && *verbose == '2' ? NVSDK_NGX_LOGGING_LEVEL_VERBOSE : NVSDK_NGX_LOGGING_LEVEL_ON;
            info.LoggingInfo.DisableOtherLoggingSinks = true; // no nvngx*.log files in the user's appdata
            // the engine's paths use Windows separators; NGX writes its logs there
            std::wstring cache(cachePath);
            for (wchar_t &ch : cache)
                if (ch == L'\\')
                    ch = L'/';
            // Stable project identifier for this integration (the D3D11 backend's), not a borrowed NVIDIA app ID.
            if (!Ok(NVSDK_NGX_VULKAN_Init_with_ProjectID("6f27fb13-3c63-4b18-8f66-503897a6aabe", NVSDK_NGX_ENGINE_TYPE_CUSTOM,
                                                         "xray-monolith", cache.c_str(), c->instance, c->phys, c->device,
                                                         vkGetInstanceProcAddr, vkGetDeviceProcAddr, &info),
                    "NGX Vulkan initialization", log))
                return nullptr;
            if (!Ok(NVSDK_NGX_VULKAN_GetCapabilityParameters(&capabilities), "NGX capabilities", log))
            {
                capabilities = nullptr;
                Ok(NVSDK_NGX_VULKAN_Shutdown1(c->device), "NGX shutdown", log);
                return nullptr;
            }
            references = 1;
            return capabilities;
        }

        void Release()
        {
            if (!references || --references)
                return;
            if (capabilities)
                Ok(NVSDK_NGX_VULKAN_DestroyParameters(capabilities), "NGX parameter release", nullptr);
            capabilities = nullptr;
            Ok(NVSDK_NGX_VULKAN_Shutdown1(xrvk::core()->device), "NGX shutdown", nullptr);
        }
    }

    D3D11Backend::~D3D11Backend()
    {
        Shutdown();
    }

    bool D3D11Backend::Check(unsigned result, const char *stage)
    {
        if (NVSDK_NGX_SUCCEED(static_cast<NVSDK_NGX_Result>(result)))
            return true;
        if (m_log)
        {
            char message[512];
            const wchar_t *description = GetNGXResultAsString(static_cast<NVSDK_NGX_Result>(result));
            std::snprintf(message, sizeof(message), "%s: %ls", stage, description ? description : L"Unknown NGX error");
            m_log(message, result);
        }
        return false;
    }

    bool D3D11Backend::Initialize(ID3D11Device *device, const wchar_t *cachePath, Log log)
    {
        if (m_initialized && m_device.Get() == device)
            return m_parameters != nullptr;
        Shutdown();
        m_log = log;
        xrvk::Core *c = xrvk::core();
        if (!device || !cachePath || !*cachePath || !c)
        {
            if (m_log)
                m_log("DLSS initialization requires a device and a valid cache path", unsigned(E_INVALIDARG));
            return false;
        }
        m_device = device;
        device->GetImmediateContext(&m_context);
        m_parameters = ngxvk::Acquire(cachePath, m_log);
        if (!m_parameters)
        {
            Shutdown();
            return false;
        }
        m_initialized = true;
        int available = 0;
        if (!Check(m_parameters->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &available), "DLSS availability") ||
            !available)
        {
            if (m_log)
                m_log("DLSS is unavailable on this GPU/driver/runtime (RTX GPU and libnvidia-ngx-dlss.so beside the "
                      "game binary needed)",
                      0);
            Shutdown();
            return false;
        }
        return true;
    }

    bool D3D11Backend::OptimalSize(Quality quality, Size display, Size &render)
    {
        render = {};
        if (!m_parameters || quality == Quality::Off || quality > Quality::UltraQuality || !display.Valid())
        {
            if (m_log)
                m_log("DLSS optimal dimensions: missing capabilities, invalid quality or display size", unsigned(E_INVALIDARG));
            return false;
        }
        if (quality == Quality::DLAA)
        {
            render = display;
            return true;
        }
        Size optimal, minimum, maximum;
        float sharpness;
        if (!Check(NGX_DLSS_GET_OPTIMAL_SETTINGS(m_parameters, display.width, display.height, NgxQuality(quality),
                                                 &optimal.width, &optimal.height, &maximum.width, &maximum.height,
                                                 &minimum.width, &minimum.height, &sharpness),
                   "DLSS optimal dimensions"))
            return false;
        if (!optimal.Valid() || optimal.width > display.width || optimal.height > display.height)
        {
            if (m_log)
                m_log("NGX returned invalid DLSS render dimensions", unsigned(E_INVALIDARG));
            return false;
        }
        render = optimal;
        // Ultra Quality uses the MaxQuality feature at a larger render size, kept inside the dynamic range NGX
        // reports for that mode.
        if (quality == Quality::UltraQuality && minimum.Valid() && maximum.Valid())
        {
            const Size wanted = ScaledRender(display, UltraQualityRatio);
            render = {std::clamp(wanted.width, minimum.width, std::min(maximum.width, display.width)),
                      std::clamp(wanted.height, minimum.height, std::min(maximum.height, display.height))};
        }
        return true;
    }

    bool D3D11Backend::Create(Quality quality, Size render, Size display, bool hdr, Preset preset)
    {
        ReleaseFeature();
        if (!m_parameters || !ValidPreset(preset) || quality == Quality::Off || quality > Quality::UltraQuality ||
            !render.Valid() || !display.Valid() || render.width > display.width || render.height > display.height)
        {
            if (m_log)
                m_log("DLSS feature creation: invalid capabilities, quality, preset or dimensions", unsigned(E_INVALIDARG));
            return false;
        }

        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = display.width;
        desc.Height = display.height;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        const HRESULT hr = m_device->CreateTexture2D(&desc, nullptr, &m_output);
        if (FAILED(hr))
        {
            if (m_log)
                m_log("DLSS output allocation", hr);
            ReleaseFeature();
            return false;
        }

        // Parameters survive vid_restart; always overwrite every quality hint so choosing Default cannot inherit
        // the previous feature's explicit preset.
        for (const auto *hint :
             {NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality,
              NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance,
              NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance,
              NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality})
            m_parameters->Set(hint, static_cast<unsigned>(preset));

        NVSDK_NGX_DLSS_Create_Params create = {};
        create.Feature.InWidth = render.width;
        create.Feature.InHeight = render.height;
        create.Feature.InTargetWidth = display.width;
        create.Feature.InTargetHeight = display.height;
        create.Feature.InPerfQualityValue = NgxQuality(quality);
        create.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes;
        if (hdr)
            create.InFeatureCreateFlags |= NVSDK_NGX_DLSS_Feature_Flags_IsHDR | NVSDK_NGX_DLSS_Feature_Flags_AutoExposure;

        // the feature records its set-up commands: they go into the frame like an evaluation
        NVSDK_NGX_Result result = NVSDK_NGX_Result_Fail;
        ID3D11Resource *output = m_output.Get();
        xrvk::record_external(m_context.Get(), &output, 1, [&](VkCommandBuffer cb) {
            result = NGX_VULKAN_CREATE_DLSS_EXT1(xrvk::core()->device, cb, 1, 1, &m_feature, m_parameters, &create);
        });
        if (!Check(result, "DLSS feature creation"))
        {
            ReleaseFeature();
            return false;
        }
        m_render = render;
        m_display = display;
        return true;
    }

    bool D3D11Backend::Validate(const Frame &frame) const
    {
        if (!frame.color || !frame.depth || !frame.motion || !m_output || frame.color == m_output.Get() ||
            !std::isfinite(frame.jitter.x) || !std::isfinite(frame.jitter.y) || !std::isfinite(frame.deltaMilliseconds) ||
            frame.deltaMilliseconds < 0)
            return false;
        for (auto *input : {frame.color, frame.depth, frame.motion})
        {
            D3D11_TEXTURE2D_DESC desc;
            input->GetDesc(&desc);
            if (desc.Width != m_render.width || desc.Height != m_render.height || desc.SampleDesc.Count != 1 ||
                desc.ArraySize != 1 || !(desc.BindFlags & D3D11_BIND_SHADER_RESOURCE))
                return false;
        }
        D3D11_TEXTURE2D_DESC depth, motion;
        frame.depth->GetDesc(&depth);
        frame.motion->GetDesc(&motion);
        if (depth.Format != DXGI_FORMAT_R32_FLOAT && depth.Format != DXGI_FORMAT_R32_TYPELESS &&
            depth.Format != DXGI_FORMAT_R24G8_TYPELESS && depth.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS &&
            depth.Format != DXGI_FORMAT_R32G8X24_TYPELESS)
            return false;
        return motion.Format == DXGI_FORMAT_R16G16_FLOAT || motion.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
               motion.Format == DXGI_FORMAT_R32G32_FLOAT;
    }

    bool D3D11Backend::Evaluate(const Frame &frame)
    {
        if (!Ready())
            return false;
        NVSDK_NGX_Resource_VK color{}, depth{}, motion{}, output{};
        if (!Validate(frame) || !MakeResource(frame.color, false, color) || !MakeResource(frame.depth, false, depth) ||
            !MakeResource(frame.motion, false, motion) || !MakeResource(m_output.Get(), true, output))
        {
            LogEvaluationInputs(frame, m_render, m_output.Get(), m_log);
            if (m_log)
                m_log("Invalid DLSS input resources; disabling until render-target reset", unsigned(E_INVALIDARG));
            m_failed = true;
            m_history.Invalidate();
            return false;
        }
        NVSDK_NGX_VK_DLSS_Eval_Params eval = {};
        eval.Feature.pInColor = &color;
        eval.Feature.pInOutput = &output;
        eval.pInDepth = &depth;
        eval.pInMotionVectors = &motion;
        eval.InJitterOffsetX = frame.jitter.x;
        eval.InJitterOffsetY = frame.jitter.y;
        const Offset motionScale = MotionScale(m_render);
        eval.InMVScaleX = motionScale.x;
        eval.InMVScaleY = motionScale.y;
        eval.InRenderSubrectDimensions = {m_render.width, m_render.height};
        eval.InReset = m_history.Begin(frame.frame, frame.cameraCut);
        eval.InFrameTimeDeltaInMsec = frame.deltaMilliseconds;
        eval.InPreExposure = eval.InExposureScale = 1.0f;

        NVSDK_NGX_Result result = NVSDK_NGX_Result_Fail;
        ID3D11Resource *textures[] = {frame.color, frame.depth, frame.motion, m_output.Get()};
        xrvk::record_external(m_context.Get(), textures, 4, [&](VkCommandBuffer cb) {
            result = NGX_VULKAN_EVALUATE_DLSS_EXT(cb, m_feature, m_parameters, &eval);
        });
        if (NVSDK_NGX_FAILED(result))
        {
            LogEvaluationInputs(frame, m_render, m_output.Get(), m_log, unsigned(result));
            Check(result, "DLSS evaluation failed; disabling until render-target reset");
            m_failed = true;
            m_history.Invalidate();
            return false;
        }
        m_history.Commit(frame.frame);
        return true;
    }

    void D3D11Backend::ReleaseFeature()
    {
        if (m_feature)
        {
            // the feature's resources may still be in use by frames in flight
            xrvk::core()->wait_idle();
            Check(NVSDK_NGX_VULKAN_ReleaseFeature(m_feature), "DLSS feature release");
        }
        m_feature = nullptr;
        m_output.Reset();
        m_render = m_display = {};
        m_history.Invalidate();
        m_failed = false;
    }

    void D3D11Backend::Shutdown()
    {
        ReleaseFeature();
        m_parameters = nullptr; // NGX's, released with it
        if (m_initialized)
            ngxvk::Release();
        m_initialized = false;
        m_context.Reset();
        m_device.Reset();
    }
}
#endif
