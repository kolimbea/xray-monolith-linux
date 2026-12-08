#pragma once
#include <cstdint>

// On-screen performance overlay (console r_overlay): the renderer and the game fill it, xrEngine draws it.
// Kept free of xrCore types so the Vulkan layer can include it without the rest of xrCore.
struct xr_overlay_stats
{
	float frame_ms = 0, p99_ms = 0, gpu_ms = 0;
	uint32_t vram_used_mb = 0, vram_budget_mb = 0, lua_mb = 0;
	uint32_t ab_b = 0; // XR_VK_AB variant of the current statistics window (renderer experiments)
};
