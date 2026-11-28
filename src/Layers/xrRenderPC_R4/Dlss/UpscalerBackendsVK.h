#pragma once
// Vulkan renderer (USE_VK) stand-ins for the D3D11 upscaler backends (DlssD3D11.h, Fsr3D3D11.h).
// The public interface is the one DlssIntegration.cpp drives, so the names stay those of the D3D11
// classes. Neither backend exists for Vulkan yet: creation fails with a logged reason and
// dlss::UpscalerSupported() reports both as unsupported, so the video menu does not offer them.
#include "DlssTemporal.h"

struct ID3D11Device;
struct ID3D11Texture2D;

namespace dlss
{
    class D3D11Backend
    {
    public:
        using Log = void (*)(const char *stage, unsigned result);

        struct Frame
        {
            ID3D11Texture2D *color = nullptr;
            ID3D11Texture2D *depth = nullptr;
            ID3D11Texture2D *motion = nullptr;
            Offset jitter;
            float deltaMilliseconds = 0;
            std::uint64_t frame = 0;
            bool cameraCut = false;
        };

        bool Initialize(ID3D11Device *device, const wchar_t *cachePath, Log log);
        bool OptimalSize(Quality, Size, Size &render)
        {
            render = {};
            return false;
        }
        bool Create(Quality, Size, Size, bool, Preset = Preset::Default)
        {
            return false;
        }
        void ReleaseFeature()
        {
        }
        void Shutdown()
        {
        }
        bool Evaluate(const Frame &)
        {
            return false;
        }
        void ResetHistory()
        {
        }
        bool Ready() const
        {
            return false;
        }
        bool Initialized() const
        {
            return false;
        }
        ID3D11Texture2D *Output() const
        {
            return nullptr;
        }
    };
}

namespace fsr3
{
    class D3D11Backend
    {
    public:
        using Log = dlss::D3D11Backend::Log;
        struct Frame : dlss::D3D11Backend::Frame
        {
            float cameraNear = 0.1f, cameraFar = 1000.0f, verticalFov = 1.0f;
        };

        static bool OptimalSize(unsigned quality, dlss::Size display, dlss::Size &render);
        bool Create(ID3D11Device *device, dlss::Size render, dlss::Size display, bool hdr, Log log);
        void Destroy()
        {
        }
        bool Evaluate(const Frame &)
        {
            return false;
        }
        void ResetHistory()
        {
        }
        bool Ready() const
        {
            return false;
        }
        ID3D11Texture2D *Output() const
        {
            return nullptr;
        }
    };
}
