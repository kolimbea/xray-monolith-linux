// Riflescope optics applied to the scope view (r__true_pip) after it is rendered and before the lens shaders of the
// main view sample it: depth of field of the objective focused at one distance, and the light the eye gets through
// the exit pupil. Compute passes of their own, so no game or mod shader changes.
#pragma once
#include <cstdint>

struct ID3D11Resource;
struct ID3D11DeviceContext;

namespace xrvk
{
    struct ScopeOptics
    {
        float light = 1.f;       // brightness factor, linear light
        bool dof = false;        // blur by depth; the fields below are used only then
        float inv_focus = 0.f;   // 1 / focus distance, 1/m (diopters)
        float defocus_gain = 0.f; // magnification squared: object space diopters to eye space diopters
        float coc_scale = 0.f;   // blur disc diameter in scope view pixels per eye space diopter
        float max_radius = 0.f;  // pixels
        float step = 1.f;        // spiral step of the gather, pixels
    };
    // view: the scope view (8-bit RGBA/BGRA); depth: its G-buffer position target (view space z in .z), any size,
    // single sampled; nullptr when dof is off. false (logged once) when the pass cannot run.
    bool scope_optics(ID3D11DeviceContext *context, ID3D11Resource *view, ID3D11Resource *depth, const ScopeOptics &params);
} // namespace xrvk
