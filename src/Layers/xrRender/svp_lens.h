#pragma once
// r__true_pip: how many scope-view pixels one pixel of the main view's lens shows (lenses draw the whole scope view
// in a small disc), noted while the main view draws its HUD; 0 = unknown. The next scope pass shades coarser
// when it is high (r__true_pip_vrs).
struct svp_lens_info
{
	float minify = 0.f;
	u32 frame = 0; // Device.dwFrame when noted
};
extern svp_lens_info g_svp_lens;
