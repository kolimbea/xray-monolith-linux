// Riflescope optics applied to the scope view (r__true_pip) after it is rendered and before the lens shaders of the
// main view sample it: depth of field, the light the eye gets through the exit pupil, the exit pupil's shadow and
// the eye relief ring when the eye leaves the axis, smear in fast turns, parallax, glare and heat shimmer. Compute
// passes of their own, so no game or mod shader changes.
#pragma once
#include <cstdint>

struct ID3D11Resource;
struct ID3D11DeviceContext;

namespace xrvk
{
    struct ScopeOptics
    {
        float light = 1.f; // brightness factor, linear light
        // depth of field (needs depth)
        bool dof = false;
        float inv_focus = 0.f;    // 1 / focus distance, 1/m (diopters)
        float defocus_gain = 0.f; // magnification squared: object space diopters to eye space diopters
        float coc_scale = 0.f;    // blur disc diameter in scope view pixels per eye space diopter
        float max_radius = 0.f;   // pixels
        float step = 1.f;         // spiral step of the gather, pixels
        // exit pupil shadow and eye relief ring, in lens radii of the scope view's inscribed disc (its uv circle)
        bool shadow = false;
        float shadow_x = 0.f, shadow_y = 0.f; // centre of the light the eye gets
        float penumbra = 0.1f;
        float ring = 2.f; // radius of the field the eye sees; >= 1 + penumbra: no ring
        // smear: the image moves this many pixels (x, y) while the eye takes it in; 0 = none
        float smear_x = 0.f, smear_y = 0.f;
        // parallax (needs depth): pixels of shift per diopter between the parallax distance and the pixel's distance
        bool parallax = false;
        float parallax_x = 0.f, parallax_y = 0.f, inv_parallax = 0.f;
        // heat shimmer (needs depth): amplitude in pixels at long range; time in seconds
        float mirage = 0.f, time = 0.f;
        // glare from the sun near or in the field (needs depth for its occlusion)
        bool glare = false;
        float sun_u = 0.f, sun_v = 0.f; // the sun in the view's uv, may be outside 0..1
        float veil = 0.f, halo = 0.f;   // linear light added over the whole field and around the sun
        float glare_r = 1.f, glare_g = 1.f, glare_b = 1.f;
    };
    // view: the scope view (8-bit RGBA/BGRA); depth: its G-buffer position target (view space z in .z), any size,
    // single sampled; nullptr turns off what needs it. false (logged once) when the pass cannot run.
    bool scope_optics(ID3D11DeviceContext *context, ID3D11Resource *view, ID3D11Resource *depth, const ScopeOptics &params);
} // namespace xrvk
