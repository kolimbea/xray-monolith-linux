FSR 3.1.2 upscaler / community D3D11 backend
==========================================
Vendored from the locally tested OGSR dependency:
3rd_party/Src/FidelityFX-SDK/FidelityFX-SDK (OGSR checkout 8adb7cf1650120987d84fcc8be7e73ad8a6f9945).
The SDK directory is an extracted dependency, not a Git submodule; the OGSR
revision identifies the consuming integration, NOT an upstream SDK commit.
The API header identifies the upscaler as 3.1.2; the old top-level SDK readme
is stale. This is not AMD's officially supported DX12/Vulkan backend.

Preserved AMD MIT license and third-party notices. Source headers, DX11 backend,
FSR3 upscaler component and precompiled DXBC permutation headers are included.
No downloads, external OGSR paths or shader compiler are needed to build.
fsr3_dx11.props compiles only the upscaler/backend. upscaler_blobs.cpp selects
only FSR3 upscaling, excluding frame generation, optical flow and FSR1/2.

Monolith corrections to the imported backend:
- Explicit mmsystem.h include for MAKEFOURCC (standalone compilation).
- Replace invalid persistent constant-buffer mapping with per-dispatch
  WRITE_DISCARD upload/unmap, copying all constant ranges before binding.
- Remove the corresponding persistent Unmap from destruction.
- Preserve failed HRESULTs at the wrapper exception boundary, restore context
  state with RAII, and permit cleanup of partial backend creation.
The wrapper also supplies the point/linear clamp samplers that the community
backend leaves unimplemented, and isolates compute calls in a D3D11 context state.

Linux port (Vulkan renderer, USE_VK), on top of the corrections above:
- ffx_dx11.cpp: no ID3D11DeviceContext1 (the Direct3D 11.0 constant-buffer path), SPIR-V blobs are
  used as given (no DXBC barrier patch), no debug names or system error messages, fixed SM 6.0
  capabilities without 16-bit types, ASCII binding names without std::wstring_convert.
- ffx_fsr3upscaler_callbacks_hlsl.h: the two images used with atomics carry an explicit r32ui format
  under FFX_XRVK_SPIRV (SPIR-V image atomics need one; the other UAVs are compiled without a format).
- The shader blobs and binding tables come from src/Layers/xrRenderPC_R4/Dlss/Fsr3ShadersVK.cpp.

Frame generation (experiment, branch gpu-experiments):
- src/components/frameinterpolation, src/components/opticalflow: host code of FidelityFX SDK v1.1.1
  (be99c36, MIT), the versions of the vendored GPU headers (FI 1.1.0, OF 1.1.1). Ported to this
  interface: constant buffers are copied into the job (no fpStageConstantBufferDataFunc), job bindings
  use the parallel name/mip arrays, no job labels, discard jobs, version handshake or memory usage
  query, resource descriptions in this order (initDataSize, initData, name, id); fabsf for a float abs.
- src/backends/dx11/shaders/{frameinterpolation,opticalflow}: the SDK v1.1.1 DX12 pass entry points,
  compiled by Dlss/Fsr3ShadersVK.cpp like the upscaler's.
- gpu/{frameinterpolation,opticalflow}/*_callbacks_hlsl.h: the images used with atomics carry an
  explicit r32ui format under FFX_XRVK_SPIRV, as in the upscaler.
