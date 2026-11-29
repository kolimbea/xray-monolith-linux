#pragma once
// Microsoft CRT pieces the FidelityFX SDK (sdk/FSR3) uses, for the Linux build of its DX11 backend
// and upscaler component. Force-included into the ffx_fsr3 target only (CMakeLists.txt).
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <cwchar>

template <typename T, std::size_t N>
constexpr std::size_t _countof(T (&)[N])
{
    return N;
}

template <std::size_t N>
inline int wcscpy_s(wchar_t (&dst)[N], const wchar_t *src)
{
    if (!src || std::wcslen(src) >= N)
    {
        if (N)
            dst[0] = L'\0';
        return 34; // ERANGE, as the CRT reports a truncation
    }
    std::wcscpy(dst, src);
    return 0;
}
