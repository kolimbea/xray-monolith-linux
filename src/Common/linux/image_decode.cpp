#include "image_decode.h"

#include <algorithm>
#include <csetjmp>
#include <cstdlib>
#include <cstdio>
#include <cstring>

#include <jpeglib.h>
#include <zlib.h>

namespace xr_image
{
    namespace
    {
        uint16_t le16(const uint8_t *p)
        {
            return uint16_t(p[0] | (p[1] << 8));
        }
        uint32_t le32(const uint8_t *p)
        {
            return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
        }
        uint32_t be32(const uint8_t *p)
        {
            return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
        }

        // Larger images are refused: no texture of the game comes close, and it bounds allocations from
        // corrupt headers.
        constexpr uint32_t kMaxSide = 16384;

        bool valid_size(uint32_t w, uint32_t h)
        {
            return w && h && w <= kMaxSide && h <= kMaxSide;
        }

        // ---- BMP: 8-bit palettized, 24-bit, 32-bit (BI_RGB or BI_BITFIELDS) ------------------------------
        bool decode_bmp(const uint8_t *p, size_t size, uint32_t &w, uint32_t &h, std::vector<uint8_t> &out, std::string &err)
        {
            if (size < 54 || le32(p + 14) < 40)
            {
                err = "unsupported BMP header";
                return false;
            }
            const uint32_t offset = le32(p + 10), header = le32(p + 14);
            const int32_t sw = int32_t(le32(p + 18)), sh = int32_t(le32(p + 22));
            const uint16_t bpp = le16(p + 28);
            const uint32_t compression = le32(p + 30);
            const bool top_down = sh < 0;
            w = uint32_t(sw);
            h = uint32_t(top_down ? -int64_t(sh) : sh);
            if (sw <= 0 || !valid_size(w, h) || (bpp != 8 && bpp != 24 && bpp != 32) ||
                !(compression == 0 || (compression == 3 && bpp == 32)))
            {
                err = "unsupported BMP format";
                return false;
            }
            const size_t stride = (size_t(w) * bpp / 8 + 3) & ~size_t(3);
            if (offset > size || stride * h > size - offset)
            {
                err = "truncated BMP";
                return false;
            }
            // BI_BITFIELDS masks follow a 40-byte header, or sit inside a V4/V5 header at the same place
            uint32_t mask[4] = {0x00ff0000, 0x0000ff00, 0x000000ff, 0};
            if (compression == 3 && size >= 14 + 40 + 12)
            {
                for (int i = 0; i < 3; ++i)
                    mask[i] = le32(p + 54 + i * 4);
                if (header >= 56 && size >= 14 + 56)
                    mask[3] = le32(p + 66);
            }
            const uint8_t *palette = p + 14 + header;
            const uint32_t colours = le32(p + 46) ? le32(p + 46) : 256;
            if (bpp == 8 && (palette + size_t(colours) * 4 > p + size || colours > 256))
            {
                err = "truncated BMP palette";
                return false;
            }
            auto channel = [](uint32_t v, uint32_t m) -> uint8_t
            {
                if (!m)
                    return 255;
                int shift = 0;
                while (!((m >> shift) & 1))
                    ++shift;
                const uint32_t max = m >> shift;
                return uint8_t(((v & m) >> shift) * 255 / max);
            };
            out.resize(size_t(w) * h * 4);
            for (uint32_t y = 0; y < h; ++y)
            {
                const uint8_t *row = p + offset + stride * (top_down ? y : h - 1 - y);
                uint8_t *d = out.data() + size_t(y) * w * 4;
                for (uint32_t x = 0; x < w; ++x, d += 4)
                    if (bpp == 8)
                    {
                        const uint8_t *c = palette + size_t(std::min<uint32_t>(row[x], colours - 1)) * 4;
                        d[0] = c[2], d[1] = c[1], d[2] = c[0], d[3] = 255;
                    }
                    else if (bpp == 24)
                        d[0] = row[x * 3 + 2], d[1] = row[x * 3 + 1], d[2] = row[x * 3], d[3] = 255;
                    else
                    {
                        const uint32_t v = le32(row + x * 4);
                        d[0] = channel(v, mask[0]), d[1] = channel(v, mask[1]), d[2] = channel(v, mask[2]);
                        d[3] = channel(v, mask[3]); // no alpha mask: opaque, as WIC reads BI_RGB
                    }
            }
            return true;
        }

        // ---- PNG: all colour types, bit depths 1-16, not interlaced -------------------------------------
        bool decode_png(const uint8_t *p, size_t size, uint32_t &w, uint32_t &h, std::vector<uint8_t> &out, std::string &err)
        {
            size_t pos = 8;
            uint8_t depth = 0, type = 0, interlace = 0;
            std::vector<uint8_t> idat, palette, trns;
            bool header = false;
            while (pos + 12 <= size)
            {
                const uint32_t len = be32(p + pos);
                const uint8_t *tag = p + pos + 4, *data = p + pos + 8;
                if (len > size - pos - 12)
                {
                    err = "truncated PNG chunk";
                    return false;
                }
                if (!memcmp(tag, "IHDR", 4) && len >= 13)
                {
                    w = be32(data);
                    h = be32(data + 4);
                    depth = data[8];
                    type = data[9];
                    interlace = data[12];
                    header = true;
                }
                else if (!memcmp(tag, "PLTE", 4))
                    palette.assign(data, data + len);
                else if (!memcmp(tag, "tRNS", 4))
                    trns.assign(data, data + len);
                else if (!memcmp(tag, "IDAT", 4))
                    idat.insert(idat.end(), data, data + len);
                else if (!memcmp(tag, "IEND", 4))
                    break;
                pos += 12 + size_t(len);
            }
            static const uint8_t channels_of[7] = {1, 0, 3, 1, 2, 0, 4};
            if (!header || !valid_size(w, h) || type > 6 || !channels_of[type] || interlace != 0 ||
                (depth != 1 && depth != 2 && depth != 4 && depth != 8 && depth != 16) || (type == 3 && palette.empty()))
            {
                err = interlace ? "interlaced PNG is not supported" : "unsupported PNG format";
                return false;
            }
            const uint32_t channels = channels_of[type], bits = channels * depth;
            const size_t stride = (size_t(w) * bits + 7) / 8, bpp = std::max<size_t>(1, bits / 8);
            std::vector<uint8_t> raw((stride + 1) * h);
            z_stream z{};
            z.next_in = idat.data();
            z.avail_in = uInt(idat.size());
            z.next_out = raw.data();
            z.avail_out = uInt(raw.size());
            if (inflateInit(&z) != Z_OK)
            {
                err = "zlib init failed";
                return false;
            }
            const int zr = inflate(&z, Z_FINISH);
            const size_t produced = raw.size() - z.avail_out;
            inflateEnd(&z);
            if ((zr != Z_STREAM_END && zr != Z_BUF_ERROR) || produced < raw.size())
            {
                err = "corrupt PNG data";
                return false;
            }
            // undo the per-row filters in place
            std::vector<uint8_t> prior(stride, 0);
            for (uint32_t y = 0; y < h; ++y)
            {
                uint8_t *row = raw.data() + y * (stride + 1);
                const uint8_t filter = row[0];
                uint8_t *cur = row + 1;
                for (size_t i = 0; i < stride; ++i)
                {
                    const int a = i >= bpp ? cur[i - bpp] : 0, b = prior[i], c = i >= bpp ? prior[i - bpp] : 0;
                    int add = 0;
                    switch (filter)
                    {
                    case 0:
                        break;
                    case 1:
                        add = a;
                        break;
                    case 2:
                        add = b;
                        break;
                    case 3:
                        add = (a + b) / 2;
                        break;
                    case 4: {
                        const int pp = a + b - c, pa = std::abs(pp - a), pb = std::abs(pp - b), pc = std::abs(pp - c);
                        add = pa <= pb && pa <= pc ? a : pb <= pc ? b
                                                                  : c;
                        break;
                    }
                    default:
                        err = "bad PNG filter";
                        return false;
                    }
                    cur[i] = uint8_t(cur[i] + add);
                }
                std::copy(cur, cur + stride, prior.begin());
            }
            // a sample of channel `c` at pixel x, scaled to 8 bits (the palette index stays unscaled)
            auto sample = [&](const uint8_t *row, uint32_t x, uint32_t c, bool scale) -> uint32_t
            {
                if (depth == 16)
                    return row[(size_t(x) * channels + c) * 2]; // high byte
                if (depth == 8)
                    return row[size_t(x) * channels + c];
                const size_t bit = size_t(x) * depth;
                const uint32_t v = (row[bit / 8] >> (8 - depth - bit % 8)) & ((1u << depth) - 1);
                return scale ? v * 255 / ((1u << depth) - 1) : v;
            };
            // tRNS for grey/RGB: the one colour that is transparent, in the file's bit depth
            auto raw16 = [&](size_t i)
            {
                return uint32_t(trns[i * 2] << 8 | trns[i * 2 + 1]);
            };
            out.resize(size_t(w) * h * 4);
            for (uint32_t y = 0; y < h; ++y)
            {
                const uint8_t *row = raw.data() + y * (stride + 1) + 1;
                uint8_t *d = out.data() + size_t(y) * w * 4;
                for (uint32_t x = 0; x < w; ++x, d += 4)
                {
                    switch (type)
                    {
                    case 0: { // grey
                        const uint32_t g = sample(row, x, 0, true);
                        d[0] = d[1] = d[2] = uint8_t(g);
                        d[3] = 255;
                        if (trns.size() >= 2 && depth <= 8 && sample(row, x, 0, false) == raw16(0))
                            d[3] = 0;
                        break;
                    }
                    case 2: // RGB
                        d[0] = uint8_t(sample(row, x, 0, true)), d[1] = uint8_t(sample(row, x, 1, true));
                        d[2] = uint8_t(sample(row, x, 2, true)), d[3] = 255;
                        if (trns.size() >= 6 && depth == 8 && d[0] == raw16(0) && d[1] == raw16(1) && d[2] == raw16(2))
                            d[3] = 0;
                        break;
                    case 3: { // palette
                        const uint32_t i = sample(row, x, 0, false);
                        if (size_t(i) * 3 + 2 < palette.size())
                            d[0] = palette[i * 3], d[1] = palette[i * 3 + 1], d[2] = palette[i * 3 + 2];
                        else
                            d[0] = d[1] = d[2] = 0;
                        d[3] = i < trns.size() ? trns[i] : 255;
                        break;
                    }
                    case 4: // grey + alpha
                        d[0] = d[1] = d[2] = uint8_t(sample(row, x, 0, true));
                        d[3] = uint8_t(sample(row, x, 1, true));
                        break;
                    case 6: // RGBA
                        for (uint32_t c = 0; c < 4; ++c)
                            d[c] = uint8_t(sample(row, x, c, true));
                        break;
                    }
                }
            }
            return true;
        }

        // ---- JPEG: libjpeg, grey or YCbCr to RGB --------------------------------------------------------
        struct JpegError
        {
            jpeg_error_mgr base;
            jmp_buf jump;
            char message[JMSG_LENGTH_MAX];
        };

        void jpeg_fail(j_common_ptr info)
        {
            auto *e = reinterpret_cast<JpegError *>(info->err);
            info->err->format_message(info, e->message);
            longjmp(e->jump, 1);
        }

        bool decode_jpeg(const uint8_t *p, size_t size, uint32_t &w, uint32_t &h, std::vector<uint8_t> &out, std::string &err)
        {
            jpeg_decompress_struct info{};
            JpegError e{};
            info.err = jpeg_std_error(&e.base);
            e.base.error_exit = jpeg_fail;
            std::vector<uint8_t> row;
            if (setjmp(e.jump))
            {
                jpeg_destroy_decompress(&info);
                err = std::string("JPEG: ") + e.message;
                return false;
            }
            jpeg_create_decompress(&info);
            jpeg_mem_src(&info, p, static_cast<unsigned long>(size));
            jpeg_read_header(&info, TRUE);
            info.out_color_space = JCS_RGB; // libjpeg expands grey; CMYK fails with a message
            jpeg_start_decompress(&info);
            w = info.output_width;
            h = info.output_height;
            if (!valid_size(w, h) || info.output_components != 3)
            {
                jpeg_destroy_decompress(&info);
                err = "unsupported JPEG";
                return false;
            }
            out.resize(size_t(w) * h * 4);
            row.resize(size_t(w) * 3);
            while (info.output_scanline < h)
            {
                const uint32_t y = info.output_scanline;
                JSAMPROW rows[1] = {row.data()};
                jpeg_read_scanlines(&info, rows, 1);
                uint8_t *d = out.data() + size_t(y) * w * 4;
                for (uint32_t x = 0; x < w; ++x)
                    d[x * 4] = row[x * 3], d[x * 4 + 1] = row[x * 3 + 1], d[x * 4 + 2] = row[x * 3 + 2], d[x * 4 + 3] = 255;
            }
            jpeg_finish_decompress(&info);
            jpeg_destroy_decompress(&info);
            return true;
        }
    } // namespace

    FileKind detect(const void *data, size_t size)
    {
        const auto *p = static_cast<const uint8_t *>(data);
        if (!p || size < 4 || !memcmp(p, "DDS ", 4))
            return FileKind::Unknown;
        if (size >= 3 && p[0] == 0xff && p[1] == 0xd8 && p[2] == 0xff)
            return FileKind::Jpeg;
        if (size >= 8 && !memcmp(p, "\x89PNG\r\n\x1a\n", 8))
            return FileKind::Png;
        if (size >= 54 && p[0] == 'B' && p[1] == 'M')
            return FileKind::Bmp;
        return FileKind::Unknown;
    }

    bool decode_rgba8(const void *data, size_t size, uint32_t &width, uint32_t &height, std::vector<uint8_t> &rgba,
                      std::string &error)
    {
        const auto *p = static_cast<const uint8_t *>(data);
        switch (detect(data, size))
        {
        case FileKind::Jpeg:
            return decode_jpeg(p, size, width, height, rgba, error);
        case FileKind::Png:
            return decode_png(p, size, width, height, rgba, error);
        case FileKind::Bmp:
            return decode_bmp(p, size, width, height, rgba, error);
        case FileKind::Unknown:
            break;
        }
        error = "not a JPEG, PNG or BMP image";
        return false;
    }
} // namespace xr_image
