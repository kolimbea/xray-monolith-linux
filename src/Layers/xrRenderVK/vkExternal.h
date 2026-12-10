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
} // namespace xrvk
