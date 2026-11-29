#include "stdafx.h"
#include "DlssD3D11.h"

namespace dlss
{
    bool D3D11Backend::Initialize(ID3D11Device *, const wchar_t *, Log log)
    {
        if (log)
            log("NVIDIA NGX is not implemented for the Vulkan renderer", 0);
        return false;
    }
}
