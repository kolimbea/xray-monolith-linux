#pragma once
// DLSS of the Vulkan renderer (USE_VK): NVIDIA NGX for Vulkan (libnvsdk_ngx 310.4, linked when
// build/deps/ngx-310.4.0 exists: XR_NGX) on the images behind this renderer's D3D11 textures. The interface
// is the NGX D3D11 backend's (DlssD3D11.h), used by DlssIntegration.cpp, so the class keeps its name.
// Without XR_NGX, or on a device without the NGX extensions (xrvk::Core::ngx), Initialize fails with a
// logged reason, dlss::UpscalerSupported() reports DLSS as unsupported and the video menu does not offer it.
#include "DlssTemporal.h"
#include <wrl/client.h>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;
struct NVSDK_NGX_Parameter;
struct NVSDK_NGX_Handle;

namespace dlss
{
    // One NGX instance per Vulkan device, shared by DLSS (D3D11Backend) and DLSS frame generation
    // (FrameGenerationVK.cpp): the first Acquire initializes NGX, the last Release shuts it down.
    // Acquire returns NGX's capability parameters (owned here), null with a logged reason.
    namespace ngxvk
    {
        NVSDK_NGX_Parameter *Acquire(const wchar_t *cachePath, void (*log)(const char *stage, unsigned result));
        void Release();
    }

    class D3D11Backend
    {
    public:
        using Log = void (*)(const char *stage, unsigned result);

        struct Frame
        {
            ID3D11Texture2D *color = nullptr;
            ID3D11Texture2D *depth = nullptr;  // Normalized hardware depth, NOT view-space Z.
            ID3D11Texture2D *motion = nullptr; // SSS 23 non-jittered UV displacement.
            ID3D11Texture2D *reactive = nullptr; // optional, FSR 3: 0..1, how little of the history to keep
            Offset jitter;
            float deltaMilliseconds = 0;
            std::uint64_t frame = 0;
            bool cameraCut = false;
        };

        D3D11Backend() = default;
        ~D3D11Backend();
        D3D11Backend(const D3D11Backend &) = delete;
        D3D11Backend &operator=(const D3D11Backend &) = delete;

        bool Initialize(ID3D11Device *device, const wchar_t *cachePath, Log log);
        bool OptimalSize(Quality quality, Size display, Size &render);
        bool Create(Quality quality, Size render, Size display, bool hdr, Preset preset = Preset::Default);
        void ReleaseFeature();
        void Shutdown();
        bool Evaluate(const Frame &frame);
        void ResetHistory()
        {
            m_history.Invalidate();
        }
        bool Ready() const
        {
            return m_feature != nullptr && !m_failed;
        }
        bool Initialized() const
        {
            return m_initialized && m_parameters != nullptr;
        }
        ID3D11Texture2D *Output() const
        {
            return m_output.Get();
        }

    private:
        bool Check(unsigned result, const char *stage);
        bool Validate(const Frame &frame) const;
        Microsoft::WRL::ComPtr<ID3D11Device> m_device;
        Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> m_output;
        NVSDK_NGX_Parameter *m_parameters = nullptr;
        NVSDK_NGX_Handle *m_feature = nullptr;
        Log m_log = nullptr;
        Size m_render, m_display;
        History m_history;
        bool m_initialized = false, m_failed = false;
    };
}
