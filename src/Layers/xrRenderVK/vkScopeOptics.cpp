#include "vkScopeOptics.h"

#include "vkCore.h"
#include "vkDxc.h"
#include "vkExternal.h"

#include <cstring>
#include <string>
#include <vector>

namespace xrvk
{
    namespace
    {
        // tiles: the largest blur radius of each 8x8 block (bounds the gather). main: the gather (a spiral of taps,
        // after Dennis Gustafsson's single pass bokeh: a tap counts when its own blur disc reaches the pixel, and a
        // farther tap may not blur over a sharper nearer pixel), in linear light, then the brightness; writes a copy
        // (storage, RGBA8; swapped when the view is BGRA so the raw copy back keeps the channels) that replaces the view.
        const char *const kHlsl = R"hlsl(
[[vk::binding(0)]] Texture2D<float4> src;
[[vk::binding(1)]] Texture2D<float4> position;
[[vk::binding(2)]] [[vk::image_format("rgba8")]] RWTexture2D<float4> dst;
[[vk::binding(3)]] [[vk::image_format("r32f")]] RWTexture2D<float> tiles;
struct Consts { float4 a; float4 b; uint4 c; uint4 d; float4 e; float4 f; float4 g; float4 h; };
[[vk::push_constant]] Consts pc;
// a: 1/focus, defocus gain, coc scale, max radius   b: light, step, depth texels per view pixel (x, y)
// c: bgra, width, height, flags   d: depth size, tiles size (16:16), time, mirage (float bits)
// e: shadow centre (x, y), penumbra, ring   f: smear (x, y), parallax per diopter (x, y)
// g: sun uv, veil, halo   h: glare colour, 1/parallax distance
#define F_DOF 1u
#define F_SMEAR 2u
#define F_PARALLAX 4u
#define F_GLARE 8u
#define F_MIRAGE 16u
#define F_SHADOW 32u
#define F_DEPTH 64u

int2 depth_size() { return int2(pc.d.x & 0xffffu, pc.d.x >> 16); }
int2 tile_size() { return int2(pc.d.y & 0xffffu, pc.d.y >> 16); }
int2 last_pixel() { return int2(pc.c.yz) - 1; }

float view_depth(int2 p)
{
    int2 q = min(int2((float2(p) + 0.5) * pc.b.zw), depth_size() - 1);
    float z = position.Load(int3(q, 0)).z;
    return z > 0.05 ? z : 1e6; // the sky leaves the position target empty
}

float coc_radius(float z)
{
    float defocus = pc.a.y * abs(1.0 / z - pc.a.x); // diopters at the eye
    return min(0.5 * pc.a.z * defocus, pc.a.w);
}

groupshared float gs[64];

[numthreads(8, 8, 1)]
void tilemax(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex, uint3 g : SV_GroupID)
{
    float r = 0.0;
    if (id.x < pc.c.y && id.y < pc.c.z)
        r = coc_radius(view_depth(int2(id.xy)));
    gs[gi] = r;
    GroupMemoryBarrierWithGroupSync();
    for (uint s = 32; s > 0; s >>= 1)
    {
        if (gi < s)
            gs[gi] = max(gs[gi], gs[gi + s]);
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0)
        tiles[g.xy] = gs[0];
}

float3 to_linear(float3 c) { return pow(max(c, 0.0), 2.2); }
float3 fetch(float2 p) { return to_linear(src.Load(int3(clamp(int2(p), int2(0, 0), last_pixel()), 0)).rgb); }

// p between pixels (displacement): the nearest pixel made the image jump by whole pixels while the eye moved
float3 fetch_linear(float2 p)
{
    float2 q = p - 0.5;
    float2 f = frac(q);
    float2 i = floor(q) + 0.5;
    return lerp(lerp(fetch(i), fetch(i + float2(1.0, 0.0)), f.x), lerp(fetch(i + float2(0.0, 1.0)), fetch(i + float2(1.0, 1.0)), f.x), f.y);
}

// where the image of this pixel comes from: parallax moves near and far against the reticle when the eye is off
// the axis; heat shimmer boils the far field
float2 displacement(float2 p, float z)
{
    float2 s = float2(0.0, 0.0);
    if (pc.c.w & F_PARALLAX)
        s += pc.f.zw * (pc.h.w - 1.0 / z);
    if (pc.c.w & F_MIRAGE)
    {
        float t = asfloat(pc.d.z);
        float amp = asfloat(pc.d.w) * saturate((z - 60.0) / 400.0);
        float2 q = p / float(pc.c.z);
        s.y += amp * (sin(q.y * 95.0 + t * 7.1 + 2.0 * sin(q.x * 23.0 + t * 1.7)) + 0.5 * sin(q.y * 173.0 - t * 11.3 + q.x * 41.0));
        s.x += 0.3 * amp * sin(q.y * 61.0 + t * 5.3);
    }
    return s;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= pc.c.y || id.y >= pc.c.z)
        return;
    const uint flags = pc.c.w;
    float4 c = src.Load(int3(id.xy, 0));
    float zc = (flags & F_DEPTH) ? view_depth(int2(id.xy)) : 1e6;
    float2 base = float2(id.xy) + 0.5 + displacement(float2(id.xy), zc);
    float3 col = (flags & (F_PARALLAX | F_MIRAGE)) ? fetch_linear(base) : fetch(base);

    float smear = length(pc.f.xy);
    if ((flags & F_SMEAR) && smear > 1.5)
    {
        // the image runs across the retina while the eye takes it in
        int n = min(int(smear) + 1, 32);
        float3 acc = float3(0.0, 0.0, 0.0);
        for (int i = 0; i < n; ++i)
            acc += fetch(base + pc.f.xy * ((i + 0.5) / n - 0.5));
        col = acc / n;
    }
    else if (flags & F_DOF)
    {
        int2 t = int2(id.xy) / 8;
        float max_r = 0.0;
        for (int y = -1; y <= 1; ++y)
            for (int x = -1; x <= 1; ++x)
                max_r = max(max_r, tiles[clamp(t + int2(x, y), int2(0, 0), tile_size() - 1)]);
        if (max_r > 0.5)
        {
            float rc = coc_radius(zc);
            float3 acc = col;
            float total = 1.0;
            float radius = pc.b.y;
            float angle = 0.0;
            [loop] for (int i = 0; i < 512 && radius < max_r; ++i)
            {
                float2 p = base + float2(cos(angle), sin(angle)) * radius;
                float zs = view_depth(clamp(int2(p), int2(0, 0), last_pixel()));
                float rs = coc_radius(zs);
                if (zs > zc)
                    rs = min(rs, rc * 2.0);
                float m = smoothstep(radius - 0.5, radius + 0.5, rs);
                acc += lerp(acc / total, fetch(p), m);
                total += 1.0;
                radius += pc.b.y / radius;
                angle += 2.39996323; // golden angle
            }
            col = acc / total;
        }
    }

    float2 uv = (float2(id.xy) + 0.5) / float2(pc.c.yz);
    if (flags & F_GLARE)
    {
        // the sun is hidden when the scene stands before it at the field's edge nearest to it
        float2 sp = clamp(pc.g.xy, 0.01, 0.99);
        float open = 0.0;
        for (int k = -2; k <= 2; ++k)
            open += view_depth(int2((sp + float2(k * 0.01, 0.0)) * float2(pc.c.yz))) > 1e5 ? 0.2 : 0.0;
        float2 d = (uv - pc.g.xy) * float2(float(pc.c.y) / pc.c.z, 1.0);
        col += pc.h.rgb * open * (pc.g.z + pc.g.w * exp(-length(d) * 6.0));
    }
    col *= pc.b.x;
    if (flags & F_SHADOW)
    {
        // the eye sees the exit pupil's light where it overlaps its own pupil: a disc as large as the field moved
        // with the eye, and only a field as large as the eye relief allows
        float2 p = (uv - 0.5) * 2.0;
        float lit = 1.0 - smoothstep(1.0 - pc.e.z, 1.0 + pc.e.z, length(p - pc.e.xy));
        lit *= 1.0 - smoothstep(pc.e.w - pc.e.z, pc.e.w + pc.e.z, length(p));
        col *= lit;
    }
    c.rgb = pow(max(col, 0.0), 1.0 / 2.2);
    dst[id.xy] = pc.c.x != 0 ? c.bgra : c;
}
)hlsl";

        struct Target
        {
            VkImage image = VK_NULL_HANDLE;
            VmaAllocation alloc = nullptr;
            VkImageView view = VK_NULL_HANDLE;
            uint32_t w = 0, h = 0;
            bool fresh = true;
        };

        struct Pass
        {
            int state = 0; // 0 not tried, 1 ready, -1 failed
            VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
            VkPipelineLayout layout = VK_NULL_HANDLE;
            VkPipeline tiles = VK_NULL_HANDLE, main = VK_NULL_HANDLE;
            Target out, tile;
        } g;

        bool make_pipeline(const std::string &source, const char *entry, VkPipeline &pipeline)
        {
            Core &c = *core();
            std::string errors;
            std::vector<uint32_t> spirv;
            if (!dxc::compile(source, {"-spirv", "-fspv-target-env=vulkan1.3", "-HV", "2018", "-T", "cs_6_0", "-E", entry, "-O3"}, spirv, errors))
            {
                log("! vk: scope optics: shader %s: %s", entry, errors.c_str());
                return false;
            }
            VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            sm.codeSize = spirv.size() * sizeof(uint32_t);
            sm.pCode = spirv.data();
            VkShaderModule module;
            XRVK_CHECK(vkCreateShaderModule(c.device, &sm, nullptr, &module));
            VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            ci.stage.module = module;
            ci.stage.pName = entry;
            ci.layout = g.layout;
            const VkResult r = vkCreateComputePipelines(c.device, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline);
            vkDestroyShaderModule(c.device, module, nullptr);
            XRVK_CHECK(r);
            return true;
        }

        bool init()
        {
            Core &c = *core();
            VkDescriptorSetLayoutBinding b[4] = {{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                                 {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                                 {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                                 {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
            VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            dl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
            dl.bindingCount = 4;
            dl.pBindings = b;
            XRVK_CHECK(vkCreateDescriptorSetLayout(c.device, &dl, nullptr, &g.set_layout));
            const VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 128};
            VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            pl.setLayoutCount = 1;
            pl.pSetLayouts = &g.set_layout;
            pl.pushConstantRangeCount = 1;
            pl.pPushConstantRanges = &pr;
            XRVK_CHECK(vkCreatePipelineLayout(c.device, &pl, nullptr, &g.layout));

            std::string pre, errors;
            if (!dxc::preprocess(kHlsl, {}, [](const std::string &, std::string &) { return false; }, pre, errors))
            {
                log("! vk: scope optics: shader: %s", errors.c_str());
                return false;
            }
            if (!make_pipeline(pre, "tilemax", g.tiles) || !make_pipeline(pre, "main", g.main))
                return false;
            log("* vk: scope optics pass ready");
            return true;
        }

        void ensure_target(Target &t, VkFormat format, uint32_t w, uint32_t h, VkImageUsageFlags usage)
        {
            if (t.image && t.w == w && t.h == h)
                return;
            Core &c = *core();
            if (t.image)
            {
                // frames in flight may still use it
                c.defer([image = t.image, alloc = t.alloc, view = t.view]() {
                    vkDestroyImageView(core()->device, view, nullptr);
                    vmaDestroyImage(core()->vma, image, alloc);
                });
                t.image = VK_NULL_HANDLE;
            }
            VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            ii.imageType = VK_IMAGE_TYPE_2D;
            ii.format = format;
            ii.extent = {w, h, 1};
            ii.mipLevels = ii.arrayLayers = 1;
            ii.samples = VK_SAMPLE_COUNT_1_BIT;
            ii.tiling = VK_IMAGE_TILING_OPTIMAL;
            ii.usage = usage;
            VmaAllocationCreateInfo ai{};
            ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            XRVK_CHECK(vmaCreateImage(c.vma, &ii, &ai, &t.image, &t.alloc, nullptr));
            VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vi.image = t.image;
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = format;
            vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            XRVK_CHECK(vkCreateImageView(c.device, &vi, nullptr, &t.view));
            t.w = w;
            t.h = h;
            t.fresh = true;
        }

        void to_general(VkCommandBuffer cb, Target &t)
        {
            VkImageMemoryBarrier2 ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            ib.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            ib.srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            ib.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            ib.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            ib.oldLayout = t.fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL;
            ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib.image = t.image;
            ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            d.imageMemoryBarrierCount = 1;
            d.pImageMemoryBarriers = &ib;
            vkCmdPipelineBarrier2(cb, &d);
            t.fresh = false;
        }

        void memory_barrier(VkCommandBuffer cb, VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access)
        {
            VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
            mb.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            mb.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            mb.dstStageMask = dst_stage;
            mb.dstAccessMask = dst_access;
            VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            d.memoryBarrierCount = 1;
            d.pMemoryBarriers = &mb;
            vkCmdPipelineBarrier2(cb, &d);
        }

        VkImageView source_view(const ExternalImage &img)
        {
            Core &c = *core();
            VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            vi.image = img.image;
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = img.format;
            vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkImageView v = VK_NULL_HANDLE;
            if (vkCreateImageView(c.device, &vi, nullptr, &v) != VK_SUCCESS)
                return VK_NULL_HANDLE;
            c.defer([v]() { vkDestroyImageView(core()->device, v, nullptr); });
            return v;
        }
    } // namespace

    bool scope_optics(ID3D11DeviceContext *context, ID3D11Resource *view, ID3D11Resource *depth, const ScopeOptics &params)
    {
        static bool s_logged_format = false;
        if (g.state == 0)
            g.state = init() ? 1 : -1;
        if (g.state < 0)
            return false;
        ExternalImage img, pos;
        if (!external_image(view, img))
            return false;
        const bool bgra = img.format == VK_FORMAT_B8G8R8A8_UNORM;
        if (!bgra && img.format != VK_FORMAT_R8G8B8A8_UNORM)
        {
            if (!s_logged_format)
                log("! vk: scope optics: scope view format %d is not 8-bit RGBA/BGRA, pass off", int(img.format));
            s_logged_format = true;
            return false;
        }
        const bool has_depth = depth && external_image(depth, pos) && pos.width && pos.height && pos.width < 65536 && pos.height < 65536;
        const bool dof = params.dof && has_depth;
        uint32_t flags = 0;
        if (dof)
            flags |= 1u;
        if (params.smear_x != 0.f || params.smear_y != 0.f)
            flags |= 2u;
        if (params.parallax && has_depth)
            flags |= 4u;
        if (params.glare && has_depth && (params.veil > 0.f || params.halo > 0.f))
            flags |= 8u;
        if (params.mirage > 0.f && has_depth)
            flags |= 16u;
        if (params.shadow)
            flags |= 32u;
        if (has_depth && (flags & (1u | 4u | 8u | 16u)))
            flags |= 64u;
        const bool use_depth = (flags & 64u) != 0;
        Core &c = *core();
        ensure_target(g.out, VK_FORMAT_R8G8B8A8_UNORM, img.width, img.height, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        const uint32_t tw = (img.width + 7) / 8, th = (img.height + 7) / 8;
        ensure_target(g.tile, VK_FORMAT_R32_SFLOAT, tw, th, VK_IMAGE_USAGE_STORAGE_BIT);

        const VkImageView src = source_view(img);
        // the shader declares the position texture even when nothing reads it: bind the view itself there
        const VkImageView pos_view = use_depth ? source_view(pos) : src;
        if (!src || !pos_view)
            return false;

        auto bits = [](float f) {
            uint32_t u;
            std::memcpy(&u, &f, 4);
            return u;
        };
        const uint32_t dw = use_depth ? pos.width : 1u, dh = use_depth ? pos.height : 1u;
        struct
        {
            float a[4], b[4];
            uint32_t c[4], d[4];
            float e[4], f[4], g[4], h[4];
        } pc{{params.inv_focus, params.defocus_gain, params.coc_scale, params.max_radius},
             {params.light, params.step > 0.25f ? params.step : 0.25f, use_depth ? float(pos.width) / img.width : 0.f, use_depth ? float(pos.height) / img.height : 0.f},
             {bgra ? 1u : 0u, img.width, img.height, flags},
             {dw | (dh << 16), tw | (th << 16), bits(params.time), bits(params.mirage)},
             {params.shadow_x, params.shadow_y, params.penumbra, params.ring},
             {params.smear_x, params.smear_y, params.parallax_x, params.parallax_y},
             {params.sun_u, params.sun_v, params.veil, params.halo},
             {params.glare_r, params.glare_g, params.glare_b, params.inv_parallax}};
        static_assert(sizeof(pc) == 128, "push constant block");

        ID3D11Resource *const textures[2] = {view, depth};
        record_external(context, textures, use_depth ? 2u : 1u, [&](VkCommandBuffer cb) {
            to_general(cb, g.out);
            to_general(cb, g.tile);

            VkDescriptorImageInfo in{VK_NULL_HANDLE, src, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo in_pos{VK_NULL_HANDLE, pos_view, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo out{VK_NULL_HANDLE, g.out.view, VK_IMAGE_LAYOUT_GENERAL};
            VkDescriptorImageInfo tiles{VK_NULL_HANDLE, g.tile.view, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet w[4] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET},
                                         {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
            const VkDescriptorImageInfo *infos[4] = {&in, &in_pos, &out, &tiles};
            for (uint32_t i = 0; i < 4; ++i)
            {
                w[i].dstBinding = i;
                w[i].descriptorCount = 1;
                w[i].descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                w[i].pImageInfo = infos[i];
            }
            c.ext.push_descriptor_set(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.layout, 0, 4, w);
            vkCmdPushConstants(cb, g.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            if (dof)
            {
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.tiles);
                vkCmdDispatch(cb, tw, th, 1);
                memory_barrier(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
            }
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.main);
            vkCmdDispatch(cb, tw, th, 1);

            // the copy overwrites what the dispatch read
            memory_barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkImageCopy copy{};
            copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.extent = {img.width, img.height, 1};
            vkCmdCopyImage(cb, g.out.image, VK_IMAGE_LAYOUT_GENERAL, img.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        });
        return true;
    }
} // namespace xrvk
