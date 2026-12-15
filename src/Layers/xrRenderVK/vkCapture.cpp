// Frame capture for shader debugging (mod shaders on this backend: SSS, Atmospherics...).
//
// XR_VK_CAPTURE=nan  : on captured frames every color target is read back after each rendering scope
//                      and checked for NaN/Inf; findings are logged with the target's name and the engine's
//                      render phase (PIX_EVENT names), so the first scope that produced them names the pass.
// XR_VK_CAPTURE=dump : the same, and every target of every scope is also written as PNG (plus index.txt) into
//                      XR_VK_CAPTURE_DIR (default "rtdump" in the working folder): where the picture breaks.
// XR_VK_CAPTURE_FRAME=<n> first captured present (default 600), XR_VK_CAPTURE_EVERY=<k> then every k-th
// (default 600 for nan, 0 = once for dump), XR_VK_CAPTURE_COUNT=<c> at most c frames (default: no limit
// for nan, 1 for dump). A captured frame waits for the GPU after each scope: it takes seconds, the others
// cost nothing. Multisampled targets and depth are not read.
#include "vkObjects.h"
#include "vkFormat.h"

#include <cmath>
#include <cstring>
#include <fstream>
#include <string>
#include <sys/stat.h>
#include <vector>

#include <vk_mem_alloc.h>

#include "../../Common/linux/dds_codec.h"

namespace xrvk
{
    namespace
    {
        struct Config
        {
            int mode = 0; // 0 off, 1 nan, 2 dump
            uint64_t first = 600, every = 600, count = ~0ull;
            std::string dir = "rtdump";
            Config()
            {
                const char *m = getenv("XR_VK_CAPTURE");
                if (!m)
                    return;
                mode = !strcmp(m, "nan") ? 1 : !strcmp(m, "dump") ? 2 : 0;
                if (!mode)
                {
                    log("! vk capture: XR_VK_CAPTURE=%s unknown (nan|dump)", m);
                    return;
                }
                if (mode == 2)
                    every = 0, count = 1;
                if (const char *v = getenv("XR_VK_CAPTURE_FRAME"))
                    first = strtoull(v, nullptr, 10);
                if (const char *v = getenv("XR_VK_CAPTURE_EVERY"))
                    every = strtoull(v, nullptr, 10);
                if (const char *v = getenv("XR_VK_CAPTURE_COUNT"))
                    count = strtoull(v, nullptr, 10);
                if (const char *v = getenv("XR_VK_CAPTURE_DIR"))
                    dir = v;
                log("* vk capture: %s from present %llu every %llu, at most %llu frames", m, (unsigned long long)first,
                    (unsigned long long)every, (unsigned long long)count);
            }
        };
        const Config &config()
        {
            static const Config c;
            return c;
        }

        struct Pending
        {
            VkBuffer buffer = VK_NULL_HANDLE;
            VmaAllocation alloc = nullptr;
            const void *ptr = nullptr;
            uint32_t w = 0, h = 0, bpp = 0;
            VkFormat format = VK_FORMAT_UNDEFINED; // of the view the scope rendered with
            std::string target, phase;
            uint32_t scope = 0, slot = 0, draws = 0;
        };

        struct State
        {
            uint64_t presents = 0, captured = 0;
            bool active = false; // the current frame is captured
            uint32_t scope = 0;  // rendering scopes of the captured frame
            uint32_t bad_scopes = 0, read = 0;
            std::vector<std::string> phase;
            std::vector<Pending> pending;
            std::ofstream index;
        };
        State &state()
        {
            static State s;
            return s;
        }

        float half_to_float(uint16_t h)
        {
            const uint32_t s = uint32_t(h >> 15) << 31, e = (h >> 10) & 31, m = h & 1023;
            uint32_t f;
            if (e == 31)
                f = s | 0x7f800000u | (m << 13); // Inf / NaN
            else if (e == 0)
            {
                const float v = std::ldexp(float(m), -24);
                return s ? -v : v;
            }
            else
                f = s | ((e + 112) << 23) | (m << 13);
            float r;
            memcpy(&r, &f, 4);
            return r;
        }

        // unsigned 11/10-bit floats of B10G11R11 (5-bit exponent, no sign)
        float small_float(uint32_t v, int mbits)
        {
            const uint32_t e = v >> mbits, m = v & ((1u << mbits) - 1);
            if (e == 31)
                return m ? NAN : INFINITY;
            if (e == 0)
                return std::ldexp(float(m), -14 - mbits);
            return std::ldexp(1.f + float(m) / float(1u << mbits), int(e) - 15);
        }

        // decodes one texel to RGBA; false if the format is not handled
        bool decode(VkFormat f, const uint8_t *p, float out[4])
        {
            out[0] = out[1] = out[2] = 0;
            out[3] = 1;
            auto h = [&](int i) { uint16_t v; memcpy(&v, p + 2 * i, 2); return half_to_float(v); };
            auto fl = [&](int i) { float v; memcpy(&v, p + 4 * i, 4); return v; };
            auto u16 = [&](int i) { uint16_t v; memcpy(&v, p + 2 * i, 2); return v / 65535.f; };
            switch (f)
            {
            case VK_FORMAT_R8G8B8A8_UNORM:
            case VK_FORMAT_R8G8B8A8_SRGB:
                for (int i = 0; i < 4; ++i)
                    out[i] = p[i] / 255.f;
                return true;
            case VK_FORMAT_B8G8R8A8_UNORM:
            case VK_FORMAT_B8G8R8A8_SRGB:
                out[0] = p[2] / 255.f, out[1] = p[1] / 255.f, out[2] = p[0] / 255.f, out[3] = p[3] / 255.f;
                return true;
            case VK_FORMAT_R8_UNORM:
                out[0] = p[0] / 255.f;
                return true;
            case VK_FORMAT_R8G8_UNORM:
                out[0] = p[0] / 255.f, out[1] = p[1] / 255.f;
                return true;
            case VK_FORMAT_R16G16B16A16_SFLOAT:
                for (int i = 0; i < 4; ++i)
                    out[i] = h(i);
                return true;
            case VK_FORMAT_R16G16_SFLOAT:
                out[0] = h(0), out[1] = h(1);
                return true;
            case VK_FORMAT_R16_SFLOAT:
                out[0] = h(0);
                return true;
            case VK_FORMAT_R32G32B32A32_SFLOAT:
                for (int i = 0; i < 4; ++i)
                    out[i] = fl(i);
                return true;
            case VK_FORMAT_R32G32_SFLOAT:
                out[0] = fl(0), out[1] = fl(1);
                return true;
            case VK_FORMAT_R32_SFLOAT:
                out[0] = fl(0);
                return true;
            case VK_FORMAT_R16G16B16A16_UNORM:
                for (int i = 0; i < 4; ++i)
                    out[i] = u16(i);
                return true;
            case VK_FORMAT_R16G16_UNORM:
                out[0] = u16(0), out[1] = u16(1);
                return true;
            case VK_FORMAT_R16_UNORM:
                out[0] = u16(0);
                return true;
            case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
            {
                uint32_t v;
                memcpy(&v, p, 4);
                out[0] = small_float(v & 2047, 6), out[1] = small_float((v >> 11) & 2047, 6), out[2] = small_float(v >> 22, 5);
                return true;
            }
            case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
            {
                uint32_t v;
                memcpy(&v, p, 4);
                out[0] = (v & 1023) / 1023.f, out[1] = ((v >> 10) & 1023) / 1023.f, out[2] = ((v >> 20) & 1023) / 1023.f;
                out[3] = (v >> 30) / 3.f;
                return true;
            }
            default:
                return false;
            }
        }

        void full_barrier(VkCommandBuffer cb)
        {
            VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            mb.srcStageMask = mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
            mb.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            d.memoryBarrierCount = 1;
            d.pMemoryBarriers = &mb;
            vkCmdPipelineBarrier2(cb, &d);
        }

        std::string file_safe(const std::string &s)
        {
            std::string r;
            for (char ch : s)
                r += (isalnum(uint8_t(ch)) || ch == '-' || ch == '_') ? ch : '_';
            return r.substr(0, 60);
        }

        void analyse(State &st, Pending &p)
        {
            const Config &cfg = config();
            uint64_t nan = 0, inf = 0;
            int first_x = -1, first_y = -1;
            float lo = INFINITY, hi = -INFINITY;
            const bool dump = cfg.mode == 2;
            std::vector<uint8_t> rgba(dump ? size_t(p.w) * p.h * 4 : 0);
            const uint8_t *src = static_cast<const uint8_t *>(p.ptr);
            float t[4];
            if (!decode(p.format, src, t))
            {
                if (st.index.is_open())
                    st.index << p.scope << "\t" << p.phase << "\t" << p.target << "\tformat " << int(p.format) << " not decoded\n";
                return;
            }
            for (uint32_t y = 0; y < p.h; ++y)
                for (uint32_t x = 0; x < p.w; ++x)
                {
                    decode(p.format, src + (size_t(y) * p.w + x) * p.bpp, t);
                    bool bad = false;
                    for (int i = 0; i < 4; ++i)
                    {
                        if (std::isnan(t[i]))
                            ++nan, bad = true;
                        else if (std::isinf(t[i]))
                            ++inf, bad = true;
                        else if (i < 3)
                            lo = std::min(lo, t[i]), hi = std::max(hi, t[i]);
                    }
                    if (bad && first_x < 0)
                        first_x = int(x), first_y = int(y);
                    if (dump)
                    {
                        uint8_t *o = &rgba[(size_t(y) * p.w + x) * 4];
                        if (bad) // magenta marks NaN / Inf in the picture
                            o[0] = 255, o[1] = 0, o[2] = 255;
                        else
                            for (int i = 0; i < 3; ++i)
                                o[i] = uint8_t(std::min(std::max(t[i], 0.f), 1.f) * 255.f + .5f);
                        o[3] = 255;
                    }
                }
            if (nan || inf)
            {
                ++st.bad_scopes;
                log("! vk capture: frame %llu scope %u [%s] target '%s' (slot %u, format %d, %ux%u, %u draws): %llu NaN, %llu Inf, first at %d,%d",
                    (unsigned long long)st.presents, p.scope, p.phase.c_str(), p.target.c_str(), p.slot, int(p.format), p.w, p.h, p.draws,
                    (unsigned long long)nan, (unsigned long long)inf, first_x, first_y);
            }
            if (!dump)
                return;
            char name[256];
            snprintf(name, sizeof name, "%04u_%s_%s_%u.png", p.scope, file_safe(p.phase).c_str(), file_safe(p.target).c_str(), p.slot);
            const std::vector<uint8_t> png = xr_dds::write_png(rgba.data(), p.w, p.h);
            std::ofstream out(cfg.dir + "/" + name, std::ios::binary);
            out.write(reinterpret_cast<const char *>(png.data()), std::streamsize(png.size()));
            if (st.index.is_open())
                st.index << name << "\t" << p.phase << "\t" << p.target << "\tformat " << int(p.format) << "\t" << p.w << "x" << p.h << "\tdraws "
                         << p.draws << "\tmin " << lo << "\tmax " << hi << "\tnan " << nan << "\tinf " << inf << "\n";
        }
    } // namespace

    bool capture_listening()
    {
        return config().mode != 0;
    }

    void capture_begin_event(const wchar_t *name)
    {
        std::string s;
        for (; name && *name; ++name)
            s += char(*name < 128 ? *name : '?');
        state().phase.push_back(std::move(s));
    }

    void capture_end_event()
    {
        State &st = state();
        if (!st.phase.empty())
            st.phase.pop_back();
    }

    void Context::capture_scope_begin()
    {
        State &st = state();
        if (!st.active)
            return;
        scope_phase.clear();
        for (const std::string &s : st.phase)
            scope_phase += (scope_phase.empty() ? "" : "/") + s;
    }

    void Context::capture_scope_end(VkCommandBuffer cb, uint32_t draws)
    {
        State &st = state();
        if (!st.active)
            return;
        ++st.scope;
        const std::string &phase = scope_phase;
        bool barrier = false;
        for (uint32_t i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
        {
            const RenderTargetView *r = current_rtv[i];
            if (!r || !r->v.img || r->v.img->samples > 1)
                continue;
            const Image *img = r->v.img;
            uint32_t bw = 1;
            const uint32_t bpp = block_size(img->format, bw);
            Pending p;
            p.w = r->v.extent.width, p.h = r->v.extent.height, p.bpp = bpp;
            p.format = r->v.format;
            p.target = img->name.empty() ? "unnamed" : img->name;
            p.phase = phase.empty() ? "-" : phase;
            p.scope = st.scope, p.slot = i, p.draws = draws;
            Core &c = *core();
            VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
            bi.size = VkDeviceSize(p.w) * p.h * bpp;
            bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            VmaAllocationCreateInfo ai{};
            ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
            ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
            VmaAllocationInfo info{};
            if (vmaCreateBuffer(c.vma, &bi, &ai, &p.buffer, &p.alloc, &info) != VK_SUCCESS)
            {
                log("! vk capture: no memory for a %ux%u read-back, scope %u skipped", p.w, p.h, p.scope);
                continue;
            }
            p.ptr = info.pMappedData;
            if (!barrier)
            {
                full_barrier(cb);
                barrier = true;
            }
            VkBufferImageCopy rg{};
            rg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, r->v.range.baseMipLevel, r->v.range.baseArrayLayer, 1};
            rg.imageExtent = {p.w, p.h, 1};
            vkCmdCopyImageToBuffer(cb, img->image, VK_IMAGE_LAYOUT_GENERAL, p.buffer, 1, &rg);
            st.pending.push_back(std::move(p));
        }
        if (barrier)
            full_barrier(cb);
    }

    bool Context::capture_pending() const
    {
        return !state().pending.empty();
    }

    void Context::capture_process()
    {
        State &st = state();
        if (st.pending.empty())
            return;
        Core &c = *core();
        c.flush();
        c.wait_idle();
        for (Pending &p : st.pending)
        {
            analyse(st, p);
            ++st.read;
            vmaDestroyBuffer(c.vma, p.buffer, p.alloc);
        }
        st.pending.clear();
    }

    void Context::capture_present()
    {
        const Config &cfg = config();
        if (!cfg.mode)
            return;
        State &st = state();
        outside_rendering();
        capture_process();
        if (st.active)
        {
            log("* vk capture: frame %llu: %u scopes, %u targets read, %u with NaN/Inf%s%s", (unsigned long long)st.presents, st.scope,
                st.read, st.bad_scopes, cfg.mode == 2 ? ", PNGs in " : "", cfg.mode == 2 ? cfg.dir.c_str() : "");
            st.index.close();
            ++st.captured;
        }
        ++st.presents;
        st.active = st.captured < cfg.count && st.presents >= cfg.first &&
                    (cfg.every ? (st.presents - cfg.first) % cfg.every == 0 : st.presents == cfg.first);
        st.scope = st.bad_scopes = st.read = 0;
        if (st.active && cfg.mode == 2)
        {
            mkdir(cfg.dir.c_str(), 0755);
            st.index.open(cfg.dir + "/index.txt", std::ios::app);
            st.index << "# frame " << st.presents << "\n";
        }
    }
} // namespace xrvk
