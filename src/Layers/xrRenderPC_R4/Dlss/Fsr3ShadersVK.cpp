// FidelityFX shader permutations for the Vulkan renderer (FSR 3 upscaler, frame interpolation and
// optical flow). The vendored DX11 backend asks ffxGetPermutationBlobByIndex for a compute shader per
// pass and option set. The SDK ships those as DXBC, which the Vulkan renderer cannot run, so this
// provider compiles the embedded HLSL (generated fsr3_hlsl_sources.h) with D3DCompile (DXC, SPIR-V)
// instead. For the upscaler the SDK's permutation headers still name the resources each pass binds;
// frame interpolation and optical flow ship no such headers here, so their tables are read from the
// SPIR-V's reflection whole. Slots always come from the reflection, because the renderer's D3DCompile
// numbers each register class densely (xrRenderVK/vkShader.cpp compact_bindings), unlike FXC, which
// keeps the HLSL registers.
#include "stdafx.h"

#include <FidelityFX/host/ffx_fsr3upscaler.h>
#include <FidelityFX/host/ffx_util.h>
#include "fsr3upscaler/ffx_fsr3upscaler_private.h"
#include "ffx_shader_blobs.h"
#include "blob_accessors/ffx_fsr3upscaler_shaderblobs.h"
#include <FidelityFX/host/ffx_frameinterpolation.h>
#include <FidelityFX/host/ffx_opticalflow.h>
#include "frameinterpolation/ffx_frameinterpolation_private.h"
#include "fsr3_hlsl_sources.h"

#include <map>
#include <new>
#include <mutex>
#include <string>
#include <vector>

namespace xrvk
{
    bool half_precision(); // xrRenderVK/vkCore.cpp
}

namespace
{
    const char *FrameInterpolationSource(uint32_t pass)
    {
        switch (pass)
        {
        case FFX_FRAMEINTERPOLATION_PASS_RECONSTRUCT_AND_DILATE:
            return "ffx_frameinterpolation_reconstruct_and_dilate_pass.hlsl";
        case FFX_FRAMEINTERPOLATION_PASS_SETUP:
            return "ffx_frameinterpolation_setup_pass.hlsl";
        case FFX_FRAMEINTERPOLATION_PASS_RECONSTRUCT_PREV_DEPTH:
            return "ffx_frameinterpolation_reconstruct_previous_depth_pass.hlsl";
        case FFX_FRAMEINTERPOLATION_PASS_GAME_MOTION_VECTOR_FIELD:
            return "ffx_frameinterpolation_game_motion_vector_field_pass.hlsl";
        case FFX_FRAMEINTERPOLATION_PASS_OPTICAL_FLOW_VECTOR_FIELD:
            return "ffx_frameinterpolation_optical_flow_vector_field_pass.hlsl";
        case FFX_FRAMEINTERPOLATION_PASS_DISOCCLUSION_MASK:
            return "ffx_frameinterpolation_disocclusion_mask_pass.hlsl";
        case FFX_FRAMEINTERPOLATION_PASS_INTERPOLATION:
            return "ffx_frameinterpolation_pass.hlsl";
        case FFX_FRAMEINTERPOLATION_PASS_INPAINTING_PYRAMID:
            return "ffx_frameinterpolation_compute_inpainting_pyramid_pass.hlsl";
        case FFX_FRAMEINTERPOLATION_PASS_INPAINTING:
            return "ffx_frameinterpolation_inpainting_pass.hlsl";
        case FFX_FRAMEINTERPOLATION_PASS_GAME_VECTOR_FIELD_INPAINTING_PYRAMID:
            return "ffx_frameinterpolation_compute_game_vector_field_inpainting_pyramid_pass.hlsl";
        case FFX_FRAMEINTERPOLATION_PASS_DEBUG_VIEW:
            return "ffx_frameinterpolation_debug_view_pass.hlsl";
        default:
            return nullptr;
        }
    }

    const char *OpticalFlowSource(uint32_t pass)
    {
        switch (pass)
        {
        case FFX_OPTICALFLOW_PASS_PREPARE_LUMA:
            return "ffx_opticalflow_prepare_luma_pass.hlsl";
        case FFX_OPTICALFLOW_PASS_GENERATE_OPTICAL_FLOW_INPUT_PYRAMID:
            return "ffx_opticalflow_compute_luminance_pyramid_pass.hlsl";
        case FFX_OPTICALFLOW_PASS_GENERATE_SCD_HISTOGRAM:
            return "ffx_opticalflow_generate_scd_histogram_pass.hlsl";
        case FFX_OPTICALFLOW_PASS_COMPUTE_SCD_DIVERGENCE:
            return "ffx_opticalflow_compute_scd_divergence_pass.hlsl";
        case FFX_OPTICALFLOW_PASS_COMPUTE_OPTICAL_FLOW_ADVANCED_V5:
            return "ffx_opticalflow_compute_optical_flow_advanced_pass_v5.hlsl";
        case FFX_OPTICALFLOW_PASS_FILTER_OPTICAL_FLOW_V5:
            return "ffx_opticalflow_filter_optical_flow_pass_v5.hlsl";
        case FFX_OPTICALFLOW_PASS_SCALE_OPTICAL_FLOW_ADVANCED_V5:
            return "ffx_opticalflow_scale_optical_flow_advanced_pass_v5.hlsl";
        default:
            return nullptr;
        }
    }

    const char *UpscalerSource(FfxFsr3UpscalerPass pass)
    {
        switch (pass)
        {
        case FFX_FSR3UPSCALER_PASS_PREPARE_INPUTS:
            return "ffx_fsr3upscaler_prepare_inputs_pass.hlsl";
        case FFX_FSR3UPSCALER_PASS_LUMA_PYRAMID:
            return "ffx_fsr3upscaler_luma_pyramid_pass.hlsl";
        case FFX_FSR3UPSCALER_PASS_SHADING_CHANGE_PYRAMID:
            return "ffx_fsr3upscaler_shading_change_pyramid_pass.hlsl";
        case FFX_FSR3UPSCALER_PASS_SHADING_CHANGE:
            return "ffx_fsr3upscaler_shading_change_pass.hlsl";
        case FFX_FSR3UPSCALER_PASS_PREPARE_REACTIVITY:
            return "ffx_fsr3upscaler_prepare_reactivity_pass.hlsl";
        case FFX_FSR3UPSCALER_PASS_LUMA_INSTABILITY:
            return "ffx_fsr3upscaler_luma_instability_pass.hlsl";
        case FFX_FSR3UPSCALER_PASS_ACCUMULATE:
        case FFX_FSR3UPSCALER_PASS_ACCUMULATE_SHARPEN:
            return "ffx_fsr3upscaler_accumulate_pass.hlsl";
        case FFX_FSR3UPSCALER_PASS_RCAS:
            return "ffx_fsr3upscaler_rcas_pass.hlsl";
        case FFX_FSR3UPSCALER_PASS_DEBUG_VIEW:
            return "ffx_fsr3upscaler_debug_view_pass.hlsl";
        case FFX_FSR3UPSCALER_PASS_GENERATE_REACTIVE:
            return "ffx_fsr3upscaler_autogen_reactive_pass.hlsl";
        default:
            return nullptr;
        }
    }

    const char *FindSource(const char *name)
    {
        // Includes are looked up by file name: the FSR 3 GPU headers have unique names, and DXC hands
        // the includer paths relative to the including file.
        const char *base = strrchr(name, '/');
        base = base ? base + 1 : name;
        for (const auto &file : kFsr3HlslSources)
            if (!strcmp(file.name, base))
                return file.text;
        return nullptr;
    }

    class EmbeddedInclude final : public ID3DInclude
    {
    public:
        HRESULT Open(D3D_INCLUDE_TYPE, LPCSTR name, LPCVOID, LPCVOID *data, UINT *bytes) override
        {
            string_path path;
            xr_strcpy(path, name);
            for (char *c = path; *c; ++c)
                if (*c == '\\')
                    *c = '/';
            const char *text = FindSource(path);
            if (!text)
                return E_FAIL;
            *data = text;
            *bytes = UINT(strlen(text));
            return S_OK;
        }
        HRESULT Close(LPCVOID) override
        {
            return S_OK;
        }
    };

    const char *PassSource(FfxEffect effect, uint32_t pass)
    {
        switch (effect)
        {
        case FFX_EFFECT_FSR3UPSCALER:
            return UpscalerSource(static_cast<FfxFsr3UpscalerPass>(pass));
        case FFX_EFFECT_FRAMEINTERPOLATION:
            return FrameInterpolationSource(pass);
        case FFX_EFFECT_OPTICALFLOW:
            return OpticalFlowSource(pass);
        default:
            return nullptr;
        }
    }

    // Defines of the SDK's FSR 3 shader build (src/backends/dx11/CMakeShadersFSR3Upscaler.txt), except
    // the shader model: SM 6.0 also selects GroupMemoryBarrierWithGroupSync for FFX_GROUP_MEMORY_BARRIER,
    // which the DX11 backend otherwise patches into the DXBC. No wave64 variants.
    std::vector<std::pair<std::string, std::string>> Defines(FfxEffect effect, uint32_t options)
    {
        auto flag = [options](uint32_t bit)
        {
            return std::string(FFX_CONTAINS_FLAG(options, bit) ? "1" : "0");
        };
        // Frame interpolation and optical flow: the defines of the SDK's DX11 shader build
        // (src/backends/dx11/CMakeShaders*.txt), with the same shader model as the upscaler.
        if (effect == FFX_EFFECT_FRAMEINTERPOLATION)
            return {
                {"FFX_GPU", "1"},
                {"FFX_HLSL", "1"},
                {"FFX_HLSL_SM", "60"},
                {"FFX_SPD_NO_WAVE_OPERATIONS", "1"},
                {"FFX_XRVK_SPIRV", "1"}, // explicit format of the images used with atomics (callbacks_hlsl.h)
                {"FFX_FRAMEINTERPOLATION_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF", "0"},
                {"FFX_FRAMEINTERPOLATION_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF", "0"},
                {"FFX_FRAMEINTERPOLATION_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF", "1"},
                {"FFX_FRAMEINTERPOLATION_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF", "0"},
                {"FFX_FRAMEINTERPOLATION_OPTION_UPSAMPLE_USE_LANCZOS_TYPE", "2"},
                {"FFX_FRAMEINTERPOLATION_OPTION_LOW_RES_MOTION_VECTORS", flag(FRAMEINTERPOLATION_SHADER_PERMUTATION_LOW_RES_MOTION_VECTORS)},
                {"FFX_FRAMEINTERPOLATION_OPTION_JITTER_MOTION_VECTORS", flag(FRAMEINTERPOLATION_SHADER_PERMUTATION_JITTER_MOTION_VECTORS)},
                {"FFX_FRAMEINTERPOLATION_OPTION_INVERTED_DEPTH", flag(FRAMEINTERPOLATION_SHADER_PERMUTATION_DEPTH_INVERTED)},
            };
        if (effect == FFX_EFFECT_OPTICALFLOW)
            return {
                {"FFX_GPU", "1"},
                {"FFX_HLSL", "1"},
                {"FFX_HLSL_SM", "60"},
                {"FFX_SPD_NO_WAVE_OPERATIONS", "1"},
                {"FFX_XRVK_SPIRV", "1"},
                {"FFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT", "0"},
            };
        const bool half = FFX_CONTAINS_FLAG(options, FSR3UPSCALER_SHADER_PERMUTATION_ALLOW_FP16);
        return {
            {"FFX_GPU", "1"},
            {"FFX_HLSL", "1"},
            {"FFX_HLSL_SM", half ? "62" : "60"},
            {"FFX_HALF", half ? "1" : "0"},
            {"FFX_SPD_NO_WAVE_OPERATIONS", "1"},
            {"FFX_XRVK_SPIRV", "1"}, // explicit format of the SPD atomic counter (callbacks_hlsl.h)
            {"FFX_FSR3UPSCALER_OPTION_UPSAMPLE_SAMPLERS_USE_DATA_HALF", "0"},
            {"FFX_FSR3UPSCALER_OPTION_ACCUMULATE_SAMPLERS_USE_DATA_HALF", "0"},
            {"FFX_FSR3UPSCALER_OPTION_REPROJECT_SAMPLERS_USE_DATA_HALF", "1"},
            {"FFX_FSR3UPSCALER_OPTION_POSTPROCESSLOCKSTATUS_SAMPLERS_USE_DATA_HALF", "0"},
            {"FFX_FSR3UPSCALER_OPTION_UPSAMPLE_USE_LANCZOS_TYPE", "2"},
            {"FFX_FSR3UPSCALER_OPTION_REPROJECT_USE_LANCZOS_TYPE", flag(FSR3UPSCALER_SHADER_PERMUTATION_USE_LANCZOS_TYPE)},
            {"FFX_FSR3UPSCALER_OPTION_HDR_COLOR_INPUT", flag(FSR3UPSCALER_SHADER_PERMUTATION_HDR_COLOR_INPUT)},
            {"FFX_FSR3UPSCALER_OPTION_LOW_RESOLUTION_MOTION_VECTORS", flag(FSR3UPSCALER_SHADER_PERMUTATION_LOW_RES_MOTION_VECTORS)},
            {"FFX_FSR3UPSCALER_OPTION_JITTERED_MOTION_VECTORS", flag(FSR3UPSCALER_SHADER_PERMUTATION_JITTER_MOTION_VECTORS)},
            {"FFX_FSR3UPSCALER_OPTION_INVERTED_DEPTH", flag(FSR3UPSCALER_SHADER_PERMUTATION_DEPTH_INVERTED)},
            {"FFX_FSR3UPSCALER_OPTION_APPLY_SHARPENING", flag(FSR3UPSCALER_SHADER_PERMUTATION_ENABLE_SHARPENING)},
        };
    }

    // One binding table of an FfxShaderBlob (constant buffers, SRV textures, ...).
    struct Table
    {
        std::vector<const char *> names;
        std::vector<uint32_t> slots, counts;
    };
    enum TableKind
    {
        Cbv,
        SrvTexture,
        UavTexture,
        SrvBuffer,
        UavBuffer,
        Sampler,
        TableCount
    };
    // SPIR-V and its tables per (pass, options), kept for the process lifetime: the backend copies the
    // bytes and tables when it creates a pipeline, and contexts are recreated on every resolution or
    // quality change.
    struct Permutation
    {
        ID3DBlob *code = nullptr;
        Table tables[TableCount];
        std::vector<std::string> ownedNames; // the tables' names when they come from the reflection
    };
    std::mutex cacheLock;
    std::map<std::tuple<uint32_t, uint32_t, uint32_t>, Permutation> cache;

    // XR_FSR3_HALF: 1 16-bit arithmetic where the SDK uses it (not in RCAS), 2 not in the accumulation either, which
    // AMD's FSR 2 kept at 32 bits on NVIDIA cards
    bool HalfPrecision(FfxFsr3UpscalerPass pass)
    {
        static const int mode = getenv("XR_FSR3_HALF") ? atoi(getenv("XR_FSR3_HALF")) : 0;
        if (!mode || !xrvk::half_precision() || pass == FFX_FSR3UPSCALER_PASS_RCAS)
            return false;
        return mode != 2 || (pass != FFX_FSR3UPSCALER_PASS_ACCUMULATE && pass != FFX_FSR3UPSCALER_PASS_ACCUMULATE_SHARPEN);
    }

    ID3DBlob *Compile(FfxEffect effect, uint32_t pass, uint32_t options)
    {
        const char *file = PassSource(effect, pass);
        const char *text = file ? FindSource(file) : nullptr;
        if (!text)
        {
            Msg("! [FSR3] no shader source for effect %u pass %u", unsigned(effect), unsigned(pass));
            return nullptr;
        }
        const auto defines = Defines(effect, options);
        std::vector<D3D_SHADER_MACRO> macros;
        for (const auto &[name, value] : defines)
            macros.push_back({name.c_str(), value.c_str()});
        macros.push_back({nullptr, nullptr});

        const bool half = effect == FFX_EFFECT_FSR3UPSCALER && FFX_CONTAINS_FLAG(options, FSR3UPSCALER_SHADER_PERMUTATION_ALLOW_FP16);
        EmbeddedInclude include;
        ID3DBlob *code = nullptr, *errors = nullptr;
        const HRESULT hr = D3DCompile(text, strlen(text), file, macros.data(), &include, "CS", half ? "cs_6_2" : "cs_5_0",
                                      D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
        if (FAILED(hr))
            Msg("! [FSR3] %s (options 0x%02X) failed to compile:\n%s", file, options,
                errors ? static_cast<const char *>(errors->GetBufferPointer()) : "no diagnostics");
        if (errors)
            errors->Release();
        return SUCCEEDED(hr) ? code : nullptr;
    }

    // Keeps the resources of one SDK table that the SPIR-V still declares, at the SPIR-V's slots. One the
    // DXC build optimized away is dropped: binding it would hit another resource's slot.
    void Remap(Table &out, ID3D11ShaderReflection *reflection, const char **names, const uint32_t *counts, uint32_t n)
    {
        for (uint32_t i = 0; i < n; ++i)
        {
            D3D11_SHADER_INPUT_BIND_DESC desc{};
            if (FAILED(reflection->GetResourceBindingDescByName(names[i], &desc)))
                continue;
            out.names.push_back(names[i]);
            out.slots.push_back(desc.BindPoint);
            out.counts.push_back(counts[i]);
        }
    }

    // Every resource the SPIR-V declares, sorted into the SDK's tables by kind (one element each).
    void Enumerate(Permutation &p, ID3D11ShaderReflection *reflection)
    {
        D3D11_SHADER_DESC shader{};
        reflection->GetDesc(&shader);
        // The tables keep c_str() pointers into it: no reallocation here, and moving the vector into the
        // cache keeps its buffer.
        p.ownedNames.reserve(shader.BoundResources);
        for (UINT i = 0; i < shader.BoundResources; ++i)
        {
            D3D11_SHADER_INPUT_BIND_DESC desc{};
            if (FAILED(reflection->GetResourceBindingDesc(i, &desc)))
                continue;
            const bool buffer = desc.Dimension == D3D_SRV_DIMENSION_BUFFER || desc.Dimension == D3D_SRV_DIMENSION_BUFFEREX;
            TableKind kind;
            switch (desc.Type)
            {
            case D3D_SIT_CBUFFER:
                kind = Cbv;
                break;
            case D3D_SIT_SAMPLER:
                kind = Sampler;
                break;
            case D3D_SIT_TEXTURE:
                kind = buffer ? SrvBuffer : SrvTexture;
                break;
            case D3D_SIT_STRUCTURED:
            case D3D_SIT_BYTEADDRESS:
                kind = SrvBuffer;
                break;
            case D3D_SIT_UAV_RWTYPED:
                kind = buffer ? UavBuffer : UavTexture;
                break;
            default: // RW structured, byte address, append/consume
                kind = UavBuffer;
                break;
            }
            p.ownedNames.emplace_back(desc.Name);
            Table &t = p.tables[kind];
            t.names.push_back(p.ownedNames.back().c_str());
            t.slots.push_back(desc.BindPoint);
            t.counts.push_back(desc.BindCount ? desc.BindCount : 1);
        }
    }

    // sdk: the SDK's permutation tables (upscaler), or null to take the reflection's.
    const Permutation *Get(FfxEffect effect, uint32_t pass, uint32_t options, const FfxShaderBlob *sdk)
    {
        std::lock_guard lock(cacheLock);
        const auto key = std::make_tuple(uint32_t(effect), pass, options);
        if (auto it = cache.find(key); it != cache.end())
            return &it->second;
        Permutation p;
        p.code = Compile(effect, pass, options);
        if (!p.code)
            return nullptr;
        ID3D11ShaderReflection *reflection = nullptr;
        if (FAILED(D3DReflect(p.code->GetBufferPointer(), p.code->GetBufferSize(), __uuidof(ID3D11ShaderReflection),
                              reinterpret_cast<void **>(&reflection))))
        {
            Msg("! [FSR3] cannot reflect the SPIR-V of %s", PassSource(effect, pass));
            p.code->Release();
            return nullptr;
        }
        if (sdk)
        {
            Remap(p.tables[Cbv], reflection, sdk->boundConstantBufferNames, sdk->boundConstantBufferCounts, sdk->cbvCount);
            Remap(p.tables[SrvTexture], reflection, sdk->boundSRVTextureNames, sdk->boundSRVTextureCounts, sdk->srvTextureCount);
            Remap(p.tables[UavTexture], reflection, sdk->boundUAVTextureNames, sdk->boundUAVTextureCounts, sdk->uavTextureCount);
            Remap(p.tables[SrvBuffer], reflection, sdk->boundSRVBufferNames, sdk->boundSRVBufferCounts, sdk->srvBufferCount);
            Remap(p.tables[UavBuffer], reflection, sdk->boundUAVBufferNames, sdk->boundUAVBufferCounts, sdk->uavBufferCount);
            Remap(p.tables[Sampler], reflection, sdk->boundSamplerNames, sdk->boundSamplerCounts, sdk->samplerCount);
        }
        else
            Enumerate(p, reflection);
        reflection->Release();
        // The DX11 backend binds no samplers; Fsr3D3D11.cpp binds the linear clamp sampler at s0 (the only
        // one the FSR 3 passes use: s_PointClamp is declared but optimized away). Refuse anything else.
        const Table &samplers = p.tables[Sampler];
        for (size_t i = 0; i < samplers.names.size(); ++i)
            if (strcmp(samplers.names[i], "s_LinearClamp") || samplers.slots[i] != 0)
            {
                Msg("! [FSR3] %s binds sampler %s at s%u; only s_LinearClamp at s0 is supported", PassSource(effect, pass),
                    samplers.names[i], samplers.slots[i]);
                p.code->Release();
                return nullptr;
            }
        return &cache.emplace(key, std::move(p)).first->second;
    }
}

FfxErrorCode ffxGetPermutationBlobByIndex(FfxEffect effect, FfxPass pass, FfxBindStage, uint32_t options,
                                          FfxShaderBlob *blob)
{
    if (!blob)
        return FFX_ERROR_INVALID_ARGUMENT;
    // The 32-bit wave32 permutation names the resources; 16-bit types change only the arithmetic.
    const FfxShaderBlob *sdk = nullptr;
    switch (effect)
    {
    case FFX_EFFECT_FSR3UPSCALER:
    {
        options &= ~uint32_t(FSR3UPSCALER_SHADER_PERMUTATION_FORCE_WAVE64 | FSR3UPSCALER_SHADER_PERMUTATION_ALLOW_FP16);
        const FfxErrorCode result =
            fsr3UpscalerGetPermutationBlobByIndex(static_cast<FfxFsr3UpscalerPass>(pass), options, blob);
        if (result != FFX_OK)
            return result;
        sdk = blob;
        if (HalfPrecision(static_cast<FfxFsr3UpscalerPass>(pass)))
            options |= FSR3UPSCALER_SHADER_PERMUTATION_ALLOW_FP16;
        break;
    }
    case FFX_EFFECT_FRAMEINTERPOLATION:
        options &= ~uint32_t(FRAMEINTERPOLATION_SHADER_PERMUTATION_FORCE_WAVE64 | FRAMEINTERPOLATION_SHADER_PERMUTATION_ALLOW_FP16);
        new (blob) FfxShaderBlob{}; // const members: no assignment
        break;
    case FFX_EFFECT_OPTICALFLOW:
        options = 0; // its only options are wave64 and FP16
        new (blob) FfxShaderBlob{}; // const members: no assignment
        break;
    default:
        return FFX_ERROR_INVALID_ARGUMENT;
    }
    const Permutation *p = Get(effect, pass, options, sdk);
    if (!p)
        return FFX_ERROR_BACKEND_API_ERROR;
    const Table *t = p->tables;
    auto count = [](const Table &table) { return uint32_t(table.names.size()); };
    // FfxShaderBlob has const members: rebuild it around the SPIR-V and its tables.
    const FfxShaderBlob b = *blob;
    blob->~FfxShaderBlob();
    new (blob) FfxShaderBlob{static_cast<const uint8_t *>(p->code->GetBufferPointer()), uint32_t(p->code->GetBufferSize()),
                             count(t[Cbv]), count(t[SrvTexture]), count(t[UavTexture]), count(t[SrvBuffer]),
                             count(t[UavBuffer]), count(t[Sampler]), b.rtAccelStructCount,
                             const_cast<const char **>(t[Cbv].names.data()), t[Cbv].slots.data(), t[Cbv].counts.data(),
                             const_cast<const char **>(t[SrvTexture].names.data()), t[SrvTexture].slots.data(), t[SrvTexture].counts.data(),
                             const_cast<const char **>(t[UavTexture].names.data()), t[UavTexture].slots.data(), t[UavTexture].counts.data(),
                             const_cast<const char **>(t[SrvBuffer].names.data()), t[SrvBuffer].slots.data(), t[SrvBuffer].counts.data(),
                             const_cast<const char **>(t[UavBuffer].names.data()), t[UavBuffer].slots.data(), t[UavBuffer].counts.data(),
                             const_cast<const char **>(t[Sampler].names.data()), t[Sampler].slots.data(), t[Sampler].counts.data(),
                             b.boundRTAccelerationStructureNames, b.boundRTAccelerationStructures,
                             b.boundRTAccelerationStructureCounts};
    return FFX_OK;
}

FfxErrorCode ffxIsWave64(FfxEffect effect, uint32_t, bool &wave64)
{
    wave64 = false;
    return effect == FFX_EFFECT_FSR3UPSCALER || effect == FFX_EFFECT_FRAMEINTERPOLATION || effect == FFX_EFFECT_OPTICALFLOW
               ? FFX_OK
               : FFX_ERROR_INVALID_ARGUMENT;
}
