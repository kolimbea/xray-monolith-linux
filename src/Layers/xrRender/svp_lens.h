#pragma once
// r__true_pip: how many scope-view pixels one pixel of the main view's lens shows (lenses draw the whole scope view
// in a small disc), noted while the main view draws its HUD; 0 = unknown. The next scope pass shades coarser
// when it is high (r__true_pip_vrs).
struct svp_lens_info
{
	float minify = 0.f;
	u32 frame = 0; // Device.dwFrame when noted
	// The largest lens: the screen heights its scope view spans over its own height on screen (the magnification
	// it takes away, r__scope_true_mag), its centre from the screen centre in its radii (x right, y down) and its
	// radius in screen heights. 0 = unknown.
	float minify_v = 0.f;
	float centre_x = 0.f, centre_y = 0.f;
	float radius = 0.f;
};
extern svp_lens_info g_svp_lens;
