#include "stdafx.h"
#include "UpscalerBackendsVK.h"

namespace dlss
{
    bool D3D11Backend::Initialize(ID3D11Device *, const wchar_t *, Log log)
    {
        if (log)
            log("NVIDIA NGX is not implemented for the Vulkan renderer", 0);
        return false;
    }
}

namespace fsr3
{
    // Same ratios as ffxFsr3UpscalerGetRenderResolutionFromQualityMode (quality 1..4) plus the
    // Ultra Quality mode of Fsr3D3D11.cpp, so the render size matches the D3D11 path.
    bool D3D11Backend::OptimalSize(unsigned quality, dlss::Size display, dlss::Size &render)
    {
        static constexpr float ratios[] = {1.0f, 1.5f, 1.7f, 2.0f, 3.0f, dlss::UltraQualityRatio};
        render = {};
        if (quality > 5 || !display.Valid())
            return false;
        render = dlss::ScaledRender(display, ratios[quality]);
        return render.width <= display.width && render.height <= display.height;
    }

    bool D3D11Backend::Create(ID3D11Device *, dlss::Size, dlss::Size, bool, Log log)
    {
        if (log)
            log("FidelityFX FSR 3 is not implemented for the Vulkan renderer", 0);
        return false;
    }
}
