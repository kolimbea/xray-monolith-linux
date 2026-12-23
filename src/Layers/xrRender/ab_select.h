#pragma once
// In-run A/B (XR_VK_AB): statistics windows alternate between variant A, where a hooked feature takes its old path,
// and variant B, where it runs as configured. XR_VK_AB_ONLY=<name>[,<name>...] limits variant A to the named features,
// so a single feature can be compared while all others run as configured in both windows. Without it every hooked
// feature takes its old path in A windows, as before. Names: bones_bulk, cb_dedup, grass_cull, grass_near, light_cache,
// near_first, pip_copies, pip_grass, pip_scale, scope_scissor, sun_cull, vrs.
#include <cstdlib>
#include <cstring>
#if defined(USE_VK)
#include "../xrRenderVK/vkCore.h"
#endif

namespace xrvk
{
inline bool ab_named(const char* feature)
{
	static const char* const only = getenv("XR_VK_AB_ONLY");
	if (!only || !*only)
		return true;
	const size_t n = strlen(feature);
	for (const char* p = strstr(only, feature); p; p = strstr(p + 1, feature))
		if ((p == only || p[-1] == ',') && (p[n] == '\0' || p[n] == ','))
			return true;
	return false;
}

// true while an A/B run is in a variant A window for this feature: take the old path
inline bool ab_old_path(const char* feature)
{
#if defined(USE_VK)
	static const bool ab = getenv("XR_VK_AB") != nullptr;
	return ab && !core()->ab_b && ab_named(feature);
#else
	(void)feature;
	return false;
#endif
}
}
