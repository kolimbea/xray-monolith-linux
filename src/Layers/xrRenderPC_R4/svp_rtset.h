#pragma once

// Scope (second viewport) render targets for the single-frame PiP pass.
// Every screen-sized named target gets a twin "<name>$svp" scaled to the scope size. Swap() exchanges
// the storage of each pair (CRT::swap_storage), so every shader and every ref_rt that names the stock
// target renders into the scope copy until Swap() is called again. Shadow maps, luminance and the
// scope output itself (rtSVP) are shared. Idea from TheLostInPlace's xray-monolith-pip (TargetSVP).
class SvpRtSet
{
public:
    // (Re)builds the twins for a main render size of main_w x main_h, scaled by scale (0..1].
    // Returns false if no target could be twinned.
    bool Build(const void* owner, u32 main_w, u32 main_h, float scale);
    void Destroy();
    void Swap();
    bool Swapped() const
    {
        return swapped;
    }
    bool Built() const
    {
        return !pairs.empty();
    }
    bool Matches(const void* owner, u32 main_w, u32 main_h, float scale) const
    {
        return Built() && owner == built_owner && main_w == built_w && main_h == built_h && scale == built_scale;
    }
    u32 Width() const
    {
        return width;
    }
    u32 Height() const
    {
        return height;
    }
    // XR_PIP_SCALE: a depth buffer of the scope size (scale < 1 only; at full size the scope pass keeps the
    // scene's own). "$user$dlss_scene_depth" is aliased to it by Swap() like the colour targets.
    ID3DDepthStencilView* Depth() const
    {
        return depth ? depth->pZRT : nullptr;
    }

private:
    struct Pair
    {
        ref_rt stock;
        ref_rt twin;
    };
    // textures pointed at a stock target's surface with surface_set (t_scene_final and the like) get a
    // partner texture holding the twin's surface; Swap() exchanges them with surface_swap, which moves
    // pointers only (a surface_set per swap built a new view every frame and ran out of memory)
    struct Alias
    {
        ref_texture texture;
        ref_texture partner;
    };

    xr_vector<Pair> pairs;
    xr_vector<Alias> aliases;
    ref_rt depth;
    bool swapped = false;
    u32 built_w = 0, built_h = 0;
    float built_scale = 0.f;
    const void* built_owner = nullptr;
    u32 width = 0, height = 0;
};
