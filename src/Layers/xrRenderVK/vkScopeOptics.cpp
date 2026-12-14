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
struct Consts { float4 a; float4 b; uint4 c; uint4 d; };
[[vk::push_constant]] Consts pc;
// a: 1/focus, defocus gain, coc scale, max radius   b: light, step, depth texels per view pixel (x, y)
// c: bgra, width, height, dof   d: depth width, height, tiles width, height

float view_depth(int2 p)
{
    int2 q = min(int2((float2(p) + 0.5) * pc.b.zw), int2(pc.d.xy) - 1);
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

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= pc.c.y || id.y >= pc.c.z)
        return;
    float4 c = src.Load(int3(id.xy, 0));
    float3 col = to_linear(c.rgb);
    if (pc.c.w != 0)
    {
        int2 t = int2(id.xy) / 8;
        float max_r = 0.0;
        for (int y = -1; y <= 1; ++y)
            for (int x = -1; x <= 1; ++x)
                max_r = max(max_r, tiles[clamp(t + int2(x, y), int2(0, 0), int2(pc.d.zw) - 1)]);
        if (max_r > 0.5)
        {
            const int2 last = int2(pc.c.yz) - 1;
            float zc = view_depth(int2(id.xy));
            float rc = coc_radius(zc);
            float3 acc = col;
            float total = 1.0;
            float radius = pc.b.y;
            float angle = 0.0;
            [loop] for (int i = 0; i < 512 && radius < max_r; ++i)
            {
                int2 p = clamp(int2(float2(id.xy) + 0.5 + float2(cos(angle), sin(angle)) * radius), int2(0, 0), last);
                float zs = view_depth(p);
                float rs = coc_radius(zs);
                if (zs > zc)
                    rs = min(rs, rc * 2.0);
                float m = smoothstep(radius - 0.5, radius + 0.5, rs);
                acc += lerp(acc / total, to_linear(src.Load(int3(p, 0)).rgb), m);
                total += 1.0;
                radius += pc.b.y / radius;
                angle += 2.39996323; // golden angle
            }
            col = acc / total;
        }
    }
    c.rgb = pow(max(col * pc.b.x, 0.0), 1.0 / 2.2);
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
            const VkPushConstantRange pr{VK_SHADER_STAGE_COMPUTE_BIT, 0, 64};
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
        const bool dof = params.dof && depth && external_image(depth, pos) && pos.width && pos.height;
        Core &c = *core();
        ensure_target(g.out, VK_FORMAT_R8G8B8A8_UNORM, img.width, img.height, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        const uint32_t tw = (img.width + 7) / 8, th = (img.height + 7) / 8;
        ensure_target(g.tile, VK_FORMAT_R32_SFLOAT, tw, th, VK_IMAGE_USAGE_STORAGE_BIT);

        const VkImageView src = source_view(img);
        // the shader declares the position texture even when the blur is off: bind the view itself there
        const VkImageView pos_view = dof ? source_view(pos) : src;
        if (!src || !pos_view)
            return false;

        struct
        {
            float a[4], b[4];
            uint32_t c[4], d[4];
        } pc{{params.inv_focus, params.defocus_gain, params.coc_scale, params.max_radius},
             {params.light, params.step > 0.25f ? params.step : 0.25f, dof ? float(pos.width) / img.width : 0.f, dof ? float(pos.height) / img.height : 0.f},
             {bgra ? 1u : 0u, img.width, img.height, dof ? 1u : 0u},
             {dof ? pos.width : 1u, dof ? pos.height : 1u, tw, th}};

        ID3D11Resource *const textures[2] = {view, depth};
        record_external(context, textures, dof ? 2u : 1u, [&](VkCommandBuffer cb) {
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
