#pragma once
// The Vulkan renderer has no device context states. The FidelityFX effects (FSR 3 upscaler, frame
// generation) only use the compute stage, so keep the engine's compute bindings (its state caches assume
// them) and put them back afterwards.
#include <d3d11.h>

class FfxComputeScope
{
public:
    explicit FfxComputeScope(ID3D11DeviceContext* context) : m_context(context)
    {
        m_context->CSGetShader(&m_shader, nullptr, nullptr);
        m_context->CSGetShaderResources(0, SrvCount, m_srv);
        m_context->CSGetUnorderedAccessViews(0, UavCount, m_uav);
        m_context->CSGetConstantBuffers(0, CbCount, m_cb);
        m_context->CSGetSamplers(0, SamplerCount, m_sampler);
    }
    ~FfxComputeScope()
    {
        m_context->CSSetShader(m_shader, nullptr, 0);
        m_context->CSSetShaderResources(0, SrvCount, m_srv);
        m_context->CSSetUnorderedAccessViews(0, UavCount, m_uav, nullptr);
        m_context->CSSetConstantBuffers(0, CbCount, m_cb);
        m_context->CSSetSamplers(0, SamplerCount, m_sampler);
        Release(m_shader);
        for (auto* p : m_srv) Release(p);
        for (auto* p : m_uav) Release(p);
        for (auto* p : m_cb) Release(p);
        for (auto* p : m_sampler) Release(p);
    }
    FfxComputeScope(const FfxComputeScope&) = delete;
    FfxComputeScope& operator=(const FfxComputeScope&) = delete;
private:
    // The effects' passes bind fewer resources than this (see their *_BIND_* registers).
    static constexpr UINT SrvCount = 32, UavCount = D3D11_PS_CS_UAV_REGISTER_COUNT, CbCount = 4, SamplerCount = 4;
    template <class T> static void Release(T* p) { if (p) p->Release(); }
    ID3D11DeviceContext* m_context;
    ID3D11ComputeShader* m_shader = nullptr;
    ID3D11ShaderResourceView* m_srv[SrvCount] = {};
    ID3D11UnorderedAccessView* m_uav[UavCount] = {};
    ID3D11Buffer* m_cb[CbCount] = {};
    ID3D11SamplerState* m_sampler[SamplerCount] = {};
};
