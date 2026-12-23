#pragma once
// Variable rate shading for soft full-screen passes (gpu-experiments). r__vrs is a mask of the passes below;
// a set bit draws that pass with 2x2 fragments when the GPU has VK_KHR_fragment_shading_rate. With XR_VK_AB
// only variant B uses it, so one run compares both.
#include "vkCore.h"
#include <cstdlib>
#include "ab_select.h"

extern int ps_r__vrs;

enum VrsPass : int
{
	kVrsAO = 1,
	kVrsIL = 2,
	kVrsVolumetric = 4,
	kVrsFog = 8,
	kVrsVolumetricBlur = 16,
	kVrsBloom = 32,
	kVrsSSR = 64,
	kVrsSSS = 128,
	kVrsTurn = 256, // the geometry itself, only while the view turns too fast to see detail (not in the menu's switch)
};

struct vrs_scope
{
	bool on = false;
	uint32_t prev = 1; // a coarser rate already set (the r__true_pip scope pass) is kept
	explicit vrs_scope(int pass)
	{
		xrvk::Core* c = xrvk::core();
		on = c->vrs && (ps_r__vrs & pass) && !xrvk::ab_old_path("vrs");
		if (on)
		{
			prev = c->shading_rate;
			c->shading_rate = prev > 2 ? prev : 2;
		}
	}
	// before a draw that writes the scene colour itself (a composite): 2x2 there coarsens every texture
	void end()
	{
		if (on)
			xrvk::core()->shading_rate = prev;
		on = false;
	}
	~vrs_scope() { end(); }
	vrs_scope(const vrs_scope&) = delete;
	vrs_scope& operator=(const vrs_scope&) = delete;
};
