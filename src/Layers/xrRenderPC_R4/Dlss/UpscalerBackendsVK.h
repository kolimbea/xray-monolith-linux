#pragma once
// Vulkan renderer (USE_VK) stand-in for the NGX D3D11 DLSS backend, included by DlssD3D11.h. The
// interface is the one DlssIntegration.cpp and Fsr3D3D11.h use, so the class keeps the D3D11 name.
// NGX for Vulkan is not integrated yet: Initialize fails with a logged reason, so
// dlss::UpscalerSupported() reports DLSS as unsupported and the video menu does not offer it.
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
            ID3D11Texture2D *depth = nullptr;  // Normalized hardware depth, NOT view-space Z.
            ID3D11Texture2D *motion = nullptr; // SSS 23 non-jittered UV displacement.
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
