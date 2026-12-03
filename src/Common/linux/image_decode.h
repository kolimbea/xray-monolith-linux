// Decoding of the image files D3DX11 accepts besides DDS (JPEG, PNG, BMP) for the Linux D3DX
// replacement (d3dx11_tex_linux.cpp). On Windows D3DX reads them through WIC whatever the file is named,
// and mods rely on that (a PNG named .dds, JPEG textures); here the content decides, not the extension.
// D3DX11's TIFF, GIF and WMP are not handled; D3DX11 has no TGA.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace xr_image
{
    enum class FileKind
    {
        Unknown,
        Jpeg,
        Png,
        Bmp,
    };

    // The format of an image file from its content; DDS and unknown data give Unknown.
    FileKind detect(const void *data, size_t size);

    // Decodes a JPEG/PNG/BMP file to tightly packed RGBA8 rows, top row first. On failure returns false
    // and sets `error`.
    bool decode_rgba8(const void *data, size_t size, uint32_t &width, uint32_t &height, std::vector<uint8_t> &rgba,
                      std::string &error);
} // namespace xr_image
