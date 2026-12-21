#pragma once
#include "DlssTemporal.h"
#include "../../xrRender/RenderDimensions.h"

namespace dlss
{
// Shared temporal scene integration (historical DLSS name). The selected backend
// is latched at target creation; console/UI changes only apply on vid_restart.
void InitializeTargets();
void ReleaseTargets();
void ShutdownDevice();
void BeginScene();
void EndScene(bool invalidateHistory = false);
// The in-frame scope view (r__true_pip) between BeginScene and the main view: no jitter, no history,
// spatial output, as the stock alternate-frame scope gets from BeginScene.
// XR_PIP_SCALE (scaled true PiP): width/height > 0 render the scope view at that reduced size until
// EndSecondView. RenderWidth()/RenderHeight() (and so RenderScreenWidth() and screen_res while in the scene)
// report it, the viewport follows it and SceneDepth() returns depth, a depth buffer of that size.
void BeginSecondView(unsigned width = 0, unsigned height = 0, ID3DDepthStencilView* depth = nullptr);
void EndSecondView();
// True between BeginSecondView and EndSecondView when the scope view renders at a reduced size.
bool SecondViewScaled();
// XR_PIP_SCALE, read once: 0.5..1, 1 when unset or invalid (full size, the stock behaviour).
float PipScale();
bool Active();
bool Configured();
// SSS 24's ssfx_upscaling_setup.x: 0 none, 1 FSR, 2 DLSS (while Active()).
unsigned UpscalerKind();
// DLSS takes linear HDR input (r_dlss_hdr_input)
bool HdrInput();
unsigned RenderWidth();
unsigned RenderHeight();
Offset RasterJitter();
Offset PreviousRasterJitter();
ID3DDepthStencilView* SceneDepth();
ID3D11Texture2D* SceneDepthTexture();
ID3D11Texture2D* Output();
bool Evaluate(ID3D11Texture2D* color, ID3D11Texture2D* motion);

// Video-menu guards. Ids match the r_upscaler / r_frame_generation tokens.
// The first DLSS query probes NGX once per device; call on the render thread.
bool UpscalerSupported(unsigned id);
bool FrameGenerationSupported(unsigned id);
// "dlss=1 fsr3=1 fsr_dx12=3.1.5 fg_dlss=1 fg_fsr=3.1.6" (fg_dlss: 0/1/restart).
void SupportSummary(char* text, unsigned size);
}
