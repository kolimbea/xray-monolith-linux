#pragma once
// Commands of a library that records Vulkan itself (NVIDIA NGX for DLSS) inside the D3D11 layer's frame.
#include <vulkan/vulkan.h>
#include <cstdint>
#include <functional>

struct ID3D11Resource;
struct ID3D11DeviceContext;

namespace xrvk
{
    struct ExternalImage
    {
        VkImage image = VK_NULL_HANDLE;
        VkFormat format = VK_FORMAT_UNDEFINED;
        VkImageAspectFlags aspect = 0; // depth only for depth-stencil images (what a sampled view reads)
        uint32_t width = 0, height = 0;
    };
    // The Vulkan image of a 2D texture of the layer; false for buffers, staging textures and arrays.
    bool external_image(ID3D11Resource *texture, ExternalImage &out);

    // Runs record(cb) on the frame's command buffer with the context lock held, outside any rendering scope
    // and between full barriers, with the given textures in the GENERAL layout (the layout every engine image
    // is used in). Afterwards the context binds its whole state again: the library leaves its own pipeline,
    // descriptors and dynamic state behind.
    void record_external(ID3D11DeviceContext *context, ID3D11Resource *const *textures, uint32_t count,
                         const std::function<void(VkCommandBuffer)> &record);
    // A region of subresource 0 of one texture into subresource 0 of another (CopySubresourceRegion's arguments).
    struct ImageRegionCopy
    {
        ID3D11Resource *dst = nullptr;
        uint32_t dst_x = 0, dst_y = 0;
        ID3D11Resource *src = nullptr;
        uint32_t src_x = 0, src_y = 0, width = 0, height = 0;
    };
    // Records the copies on the frame's command buffer with one end of the rendering scope and one transfer barrier
    // pair for all of them, where a CopySubresourceRegion each costs both every time. No barrier separates the copies:
    // no copy may read or write another one's destination region. Copies between formats of different texel sizes and
    // copies naming a buffer or a staging texture are dropped.
    void copy_image_regions(ID3D11DeviceContext *context, const ImageRegionCopy *copies, uint32_t count);
    // Device memory of a texture's image (its allocation, alignment included); 0 for buffers and staging textures.
    uint64_t image_memory_bytes(ID3D11Resource *texture);
} // namespace xrvk
