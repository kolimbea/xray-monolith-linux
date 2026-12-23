#include "stdafx.h"

#if defined(USE_DX11)

#include "r4_gpu_grass_cull.h"
#include "vkCore.h"
#include "Dlss/FfxComputeScopeVK.h"
#include "../xrRenderDX10/StateManager/dx10ShaderResourceStateCache.h"

#include <cstdlib>
#include <cstring>
#include "../xrRender/ab_select.h"

namespace
{
// ---- engine-owned shaders (never in gamedata) -------------------------------------------------------------
// Every resource a shader declares is used by it and the registers of each class are dense from 0: the Vulkan
// renderer's D3DCompile renumbers each class densely over the resources the SPIR-V keeps.

// One group per bucket walks its records in chunks of 64 and compacts the visible ones in order (group scan),
// so the culled buffer keeps the CPU order. Writes the bucket's DrawIndexedInstancedIndirect arguments.
const char kCullHlsl[] = R"hlsl(
struct InstanceData
{
    float3 hpb;
    float scale;
    float3 pos;
    float hemi;
    float4 exdata;
};
struct Bucket
{
    uint srcBase;
    uint srcCount;
    uint indexCount;
    uint startIndex;
    int baseVertex;
    float radiusK;
    uint pad0;
    uint pad1;
};
cbuffer GrassCull : register(b0)
{
    float4 planes[6];           // xyz inward unit normal, w: dot(n, p) + w >= 0 inside
    row_major float4x4 prevView; // view matrix of the Hi-Z frame
    float4 hiz;                 // width, height, max mip, enabled
    float4 proj;                // |P11|, |P22| of the Hi-Z frame, near cut, depth bias
    uint4 counts;               // buckets, planes, chunks of the largest bucket, unused
};
StructuredBuffer<InstanceData> src : register(t0);
StructuredBuffer<Bucket> buckets : register(t1);
Texture2D<float> hizTex : register(t2);
RWStructuredBuffer<InstanceData> dst : register(u0);
RWByteAddressBuffer args : register(u1);
RWByteAddressBuffer stats : register(u2);

groupshared uint g_scan[64];
groupshared uint g_base;
groupshared uint g_frustum;
groupshared uint g_hiz;

// conservative: true only when the whole sphere lies behind the farthest depth of every Hi-Z texel it covers
bool occluded(float3 c, float r)
{
    float4 v = mul(float4(c, 1.0), prevView);
    float zNear = v.z - r;
    if (zNear <= proj.z)
        return false;
    float zFar = v.z + r;
    float xMin = v.x - r, xMax = v.x + r, yMin = v.y - r, yMax = v.y + r;
    float nx0 = proj.x * (xMin < 0.0 ? xMin / zNear : xMin / zFar);
    float nx1 = proj.x * (xMax > 0.0 ? xMax / zNear : xMax / zFar);
    float ny0 = proj.y * (yMin < 0.0 ? yMin / zNear : yMin / zFar);
    float ny1 = proj.y * (yMax > 0.0 ? yMax / zNear : yMax / zFar);
    float2 inv = 1.0 / max(hiz.xy, float2(1.0, 1.0));
    float2 uv0 = float2(nx0 * 0.5 + 0.5, 0.5 - ny1 * 0.5) - inv;
    float2 uv1 = float2(nx1 * 0.5 + 0.5, 0.5 - ny0 * 0.5) + inv;
    // touching or leaving the previous screen: the Hi-Z knows nothing there
    if (uv0.x < 0.002 || uv0.y < 0.002 || uv1.x > 0.998 || uv1.y > 0.998)
        return false;
    float span = max((uv1.x - uv0.x) * hiz.x, (uv1.y - uv0.y) * hiz.y);
    int maxMip = int(hiz.z);
    int mip = clamp(int(ceil(log2(max(span, 1.0)))), 0, maxMip);
    // texel k of a mip covers the pixels k << mip and up: scaling uv by the rounded-down mip size instead was up to
    // half a texel off (1080 lines have no whole mip 4) and could miss the farther texel at the edge
    int2 px0 = int2(floor(uv0 * hiz.xy)), px1 = int2(floor(uv1 * hiz.xy));
    int2 dims = max(int2(int(hiz.x) >> mip, int(hiz.y) >> mip), int2(1, 1));
    int2 p0 = px0 >> mip;
    int2 p1 = px1 >> mip;
    if ((p1.x - p0.x > 1 || p1.y - p0.y > 1) && mip < maxMip)
    {
        mip += 1;
        dims = max(int2(int(hiz.x) >> mip, int(hiz.y) >> mip), int2(1, 1));
        p0 = px0 >> mip;
        p1 = px1 >> mip;
    }
    // the odd rest of the rows and columns that no texel of this mip covers: unknown, so visible
    if (any(p1 >= dims))
        return false;
    float farthest = 0.0;
    [loop] for (int y = p0.y; y <= p1.y; ++y)
        [loop] for (int x = p0.x; x <= p1.x; ++x)
            farthest = max(farthest, hizTex.Load(int3(x, y, mip)));
    return zNear - proj.w > farthest;
}

// 0 visible, 1 outside the frustum, 2 behind the Hi-Z
uint classify(InstanceData d, float radiusK)
{
    // the model's sphere at the instance scale, room for wind sway and bending (as the scope grass cull)
    float r = radiusK * d.scale * 1.5 + 1.0;
    [loop] for (uint p = 0; p < counts.y; ++p)
        if (dot(planes[p].xyz, d.pos) + planes[p].w < -r)
            return 1;
    if (hiz.w > 0.5 && occluded(d.pos, r))
        return 2;
    return 0;
}

[numthreads(64, 1, 1)]
void main(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
    Bucket m = buckets[gid.x];
    if (gi == 0)
    {
        g_base = 0;
        g_frustum = 0;
        g_hiz = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    // the trip count comes from the constant buffer: the barriers stay in uniform control flow
    [loop] for (uint chunk = 0; chunk < counts.z; ++chunk)
    {
        uint i = chunk * 64 + gi;
        uint keep = 0;
        InstanceData d = (InstanceData)0;
        if (i < m.srcCount)
        {
            d = src[m.srcBase + i];
            uint verdict = classify(d, m.radiusK);
            keep = verdict == 0 ? 1 : 0;
            if (verdict == 1)
                InterlockedAdd(g_frustum, 1);
            else if (verdict == 2)
                InterlockedAdd(g_hiz, 1);
        }
        g_scan[gi] = keep;
        GroupMemoryBarrierWithGroupSync();
        [unroll] for (uint off = 1; off < 64; off <<= 1)
        {
            uint t = gi >= off ? g_scan[gi - off] : 0;
            GroupMemoryBarrierWithGroupSync();
            g_scan[gi] += t;
            GroupMemoryBarrierWithGroupSync();
        }
        if (keep != 0)
            dst[m.srcBase + g_base + g_scan[gi] - 1] = d;
        GroupMemoryBarrierWithGroupSync();
        if (gi == 63)
            g_base += g_scan[63];
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi == 0)
    {
        uint o = gid.x * 20;
        args.Store(o + 0, m.indexCount);
        args.Store(o + 4, g_base);
        args.Store(o + 8, m.startIndex);
        args.Store(o + 12, asuint(m.baseVertex));
        args.Store(o + 16, 0);
        uint prev;
        stats.InterlockedAdd(0, g_base, prev);
        stats.InterlockedAdd(4, g_frustum, prev);
        stats.InterlockedAdd(8, g_hiz, prev);
    }
}
)hlsl";

// Mip 0 (view depth from rt_Position.z) and mips 1..4 through group memory, 16x16 pixels per group. A texel
// holds the FARTHEST depth under it. Sky, NaN and anything nearer than the cut (the HUD shares the G-buffer)
// count as "no occluder" (far).
const char kHiZBuildHlsl[] = R"hlsl(
cbuffer HiZ : register(b0)
{
    uint4 dims;   // source width, height
    float4 cut;   // near cut, far value
};
Texture2D<float4> position : register(t0);
RWTexture2D<float> mip0 : register(u0);
RWTexture2D<float> mip1 : register(u1);
RWTexture2D<float> mip2 : register(u2);
RWTexture2D<float> mip3 : register(u3);
RWTexture2D<float> mip4 : register(u4);

groupshared float s_tile[16][16];

float max4(float a, float b, float c, float d) { return max(max(a, b), max(c, d)); }

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 g : SV_GroupID, uint3 l : SV_GroupThreadID)
{
    uint2 sz = dims.xy;
    uint2 p = min(id.xy, sz - 1);
    float z = position.Load(int3(p, 0)).z;
    if (!(z > cut.x) || !(z < cut.y))
        z = cut.y;
    if (all(id.xy < sz))
        mip0[id.xy] = z;
    s_tile[l.y][l.x] = z;
    GroupMemoryBarrierWithGroupSync();

    if ((l.x & 1) == 0 && (l.y & 1) == 0)
    {
        float v = max4(s_tile[l.y][l.x], s_tile[l.y][l.x + 1], s_tile[l.y + 1][l.x], s_tile[l.y + 1][l.x + 1]);
        s_tile[l.y][l.x] = v;
        if (all((id.xy >> 1) < max(sz >> 1, uint2(1, 1))))
            mip1[id.xy >> 1] = v;
    }
    GroupMemoryBarrierWithGroupSync();

    if ((l.x & 3) == 0 && (l.y & 3) == 0)
    {
        float v = max4(s_tile[l.y][l.x], s_tile[l.y][l.x + 2], s_tile[l.y + 2][l.x], s_tile[l.y + 2][l.x + 2]);
        s_tile[l.y][l.x] = v;
        if (all((id.xy >> 2) < max(sz >> 2, uint2(1, 1))))
            mip2[id.xy >> 2] = v;
    }
    GroupMemoryBarrierWithGroupSync();

    if ((l.x & 7) == 0 && (l.y & 7) == 0)
    {
        float v = max4(s_tile[l.y][l.x], s_tile[l.y][l.x + 4], s_tile[l.y + 4][l.x], s_tile[l.y + 4][l.x + 4]);
        s_tile[l.y][l.x] = v;
        if (all((id.xy >> 3) < max(sz >> 3, uint2(1, 1))))
            mip3[id.xy >> 3] = v;
    }
    GroupMemoryBarrierWithGroupSync();

    if (l.x == 0 && l.y == 0)
    {
        float v = max4(s_tile[0][0], s_tile[0][8], s_tile[8][0], s_tile[8][8]);
        if (all(g.xy < max(sz >> 4, uint2(1, 1))))
            mip4[g.xy] = v;
    }
}
)hlsl";

// One more mip from the one above; an odd source size folds its last row / column into the last texel.
const char kHiZReduceHlsl[] = R"hlsl(
cbuffer HiZ : register(b0)
{
    uint4 dims;   // source width, height, destination width, height
    float4 cut;   // (shared layout with the build pass, unused here)
};
Texture2D<float> srcMip : register(t0);
RWTexture2D<float> dstMip : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint2 s = dims.xy;
    uint2 d = dims.zw;
    if (any(id.xy >= d))
        return;
    uint2 b = id.xy * 2;
    float v = max(max(srcMip.Load(int3(min(b, s - 1), 0)), srcMip.Load(int3(min(b + uint2(1, 0), s - 1), 0))),
                  max(srcMip.Load(int3(min(b + uint2(0, 1), s - 1), 0)), srcMip.Load(int3(min(b + uint2(1, 1), s - 1), 0))));
    bool ex = (s.x & 1) != 0 && id.x + 1 == d.x;
    bool ey = (s.y & 1) != 0 && id.y + 1 == d.y;
    if (ex)
        v = max(v, max(srcMip.Load(int3(min(b + uint2(2, 0), s - 1), 0)), srcMip.Load(int3(min(b + uint2(2, 1), s - 1), 0))));
    if (ey)
        v = max(v, max(srcMip.Load(int3(min(b + uint2(0, 2), s - 1), 0)), srcMip.Load(int3(min(b + uint2(1, 2), s - 1), 0))));
    if (ex && ey)
        v = max(v, srcMip.Load(int3(min(b + uint2(2, 2), s - 1), 0)));
    dstMip[id.xy] = v;
}
)hlsl";

constexpr float kNearCut = 2.0f;   // m: Hi-Z ignores nearer depth (HUD), nothing nearer is ever Hi-Z culled
constexpr float kFarDepth = 65000.f; // "no occluder"
constexpr float kDepthBias = 0.5f; // m

template <typename T>
void SafeRelease(T*& p)
{
	if (p)
	{
		p->Release();
		p = nullptr;
	}
}

bool env_flag(const char* name, int& value, int fallback)
{
	const char* v = getenv(name);
	value = v && *v ? atoi(v) : fallback;
	return v != nullptr;
}

ID3D11ComputeShader* compile_cs(const char* source, size_t size, const char* name)
{
	ID3DBlob* code = nullptr;
	ID3DBlob* errors = nullptr;
	const HRESULT hr = D3DCompile(source, size, name, nullptr, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
	if (FAILED(hr) || !code)
	{
		Msg("! [GRASS-GPU] shader %s does not compile: %s", name, errors ? (const char*)errors->GetBufferPointer() : "(no diagnostics)");
		SafeRelease(errors);
		SafeRelease(code);
		return nullptr;
	}
	SafeRelease(errors);
	ID3D11ComputeShader* cs = nullptr;
	if (FAILED(HW.pDevice->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &cs)))
	{
		Msg("! [GRASS-GPU] shader %s: CreateComputeShader failed", name);
		cs = nullptr;
	}
	SafeRelease(code);
	return cs;
}

ID3D11Buffer* make_cb(u32 bytes)
{
	D3D11_BUFFER_DESC d{};
	d.ByteWidth = (bytes + 15u) & ~15u;
	d.Usage = D3D11_USAGE_DYNAMIC;
	d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	ID3D11Buffer* b = nullptr;
	return SUCCEEDED(HW.pDevice->CreateBuffer(&d, nullptr, &b)) ? b : nullptr;
}

bool upload(ID3D11Buffer* b, const void* data, u32 bytes)
{
	D3D11_MAPPED_SUBRESOURCE m{};
	if (FAILED(HW.pContext->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
		return false;
	std::memcpy(m.pData, data, bytes);
	HW.pContext->Unmap(b, 0);
	return true;
}

// a raw (byte address) UAV over `uints` 32-bit words; the Vulkan renderer takes raw buffers as untyped views
ID3D11UnorderedAccessView* raw_uav(ID3D11Buffer* b, u32 uints)
{
	D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
	d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	d.Buffer.FirstElement = 0;
	d.Buffer.NumElements = uints;
#if defined(USE_VK)
	d.Format = DXGI_FORMAT_UNKNOWN;
#else
	d.Format = DXGI_FORMAT_R32_TYPELESS;
	d.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
#endif
	ID3D11UnorderedAccessView* v = nullptr;
	return SUCCEEDED(HW.pDevice->CreateUnorderedAccessView(b, &d, &v)) ? v : nullptr;
}

ID3D11Buffer* raw_buffer(u32 bytes, UINT misc)
{
	D3D11_BUFFER_DESC d{};
	d.ByteWidth = bytes;
	d.Usage = D3D11_USAGE_DEFAULT;
	d.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	d.MiscFlags = misc | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
	ID3D11Buffer* b = nullptr;
	return SUCCEEDED(HW.pDevice->CreateBuffer(&d, nullptr, &b)) ? b : nullptr;
}

// lateral planes of a row-vector view * projection (clip = v * vp), inward, unit normals. A perspective view's
// four side planes meet at the eye and bound only the space in front of it, so no near plane is needed; an
// orthographic (sun) view is a box without its depth caps.
void lateral_planes(const Fmatrix& vp, Fvector4 out[4])
{
	out[0].set(vp._14 + vp._11, vp._24 + vp._21, vp._34 + vp._31, vp._44 + vp._41);
	out[1].set(vp._14 - vp._11, vp._24 - vp._21, vp._34 - vp._31, vp._44 - vp._41);
	out[2].set(vp._14 + vp._12, vp._24 + vp._22, vp._34 + vp._32, vp._44 + vp._42);
	out[3].set(vp._14 - vp._12, vp._24 - vp._22, vp._34 - vp._32, vp._44 - vp._42);
	for (int i = 0; i < 4; ++i)
	{
		const float len = _sqrt(out[i].x * out[i].x + out[i].y * out[i].y + out[i].z * out[i].z);
		if (len > 1e-6f)
		{
			const float inv = 1.f / len;
			out[i].x *= inv;
			out[i].y *= inv;
			out[i].z *= inv;
			out[i].w *= inv;
		}
	}
}
} // namespace

static_assert(sizeof(SGrassBucketGPU) == 32, "must match the cull shader's Bucket");

CGpuGrassCuller& CGpuGrassCuller::Instance()
{
	static CGpuGrassCuller s;
	return s;
}

int CGpuGrassCuller::Mode()
{
	static int mode = -1;
	if (mode < 0)
	{
		env_flag("XR_GRASS_GPU_CULL", mode, 0); // off: in-run A/B showed no gain (12.63 vs 12.63 ms)
		clamp(mode, 0, 2);
		if (mode)
			Msg("* [GRASS-GPU] XR_GRASS_GPU_CULL=%d: instanced grass culled on the GPU (frustum%s%s), indirect draws", mode,
				HiZWanted() ? " + previous-frame Hi-Z" : "", mode >= 2 ? ", shadow maps too" : "");
	}
	// XR_VK_AB: GPU culling only in variant B windows, A culls on the CPU as before (in-run comparison)
	if (xrvk::ab_old_path("grass_cull"))
		return 0;
	return mode;
}

bool CGpuGrassCuller::HiZWanted()
{
	static int on = -1;
	if (on < 0)
		env_flag("XR_GRASS_GPU_HIZ", on, 1);
	return on != 0;
}

void CGpuGrassCuller::ReleaseViews()
{
	for (ID3D11ShaderResourceView*& v : m_views)
		SafeRelease(v);
	m_views.clear();
	for (ID3D11ShaderResourceView*& v : m_bucketViews)
		SafeRelease(v);
	m_bucketViews.clear();
}

void CGpuGrassCuller::ReleaseHiZ()
{
	for (u32 m = 0; m < kMaxHiZMips; ++m)
	{
		SafeRelease(m_hizMipUav[m]);
		SafeRelease(m_hizMipSrv[m]);
	}
	SafeRelease(m_hizSrv);
	SafeRelease(m_hizTex);
	m_hizW = m_hizH = m_hizMips = 0;
	m_hizFrame = u32(-1);
}

void CGpuGrassCuller::Destroy()
{
	ReleaseViews();
	ReleaseHiZ();
	SafeRelease(m_csCull);
	SafeRelease(m_csHiZBuild);
	SafeRelease(m_csHiZReduce);
	SafeRelease(m_cbCull);
	SafeRelease(m_cbHiZ);
	SafeRelease(m_culledUav);
	SafeRelease(m_culledBuf);
	SafeRelease(m_bucketSrv);
	SafeRelease(m_bucketBuf);
	SafeRelease(m_argsUav);
	SafeRelease(m_argsBuf);
	SafeRelease(m_statsUav);
	SafeRelease(m_statsBuf);
	SafeRelease(m_statsStaging);
	for (Timer& t : m_timers)
	{
		SafeRelease(t.disjoint);
		SafeRelease(t.begin);
		SafeRelease(t.end);
		t.pending = false;
	}
	m_shadersTried = m_shadersReady = false;
	m_hizFailed = false;
	m_statsPending = false;
	m_recordCap = m_bucketCap = 0;
	m_buckets.clear();
}

bool CGpuGrassCuller::EnsureShaders()
{
	if (m_shadersReady)
		return true;
	if (m_shadersTried || !HW.pDevice)
		return false;
	m_shadersTried = true;

	m_csCull = compile_cs(kCullHlsl, sizeof(kCullHlsl) - 1, "grass_gpu_cull");
	if (HiZWanted())
	{
		m_csHiZBuild = compile_cs(kHiZBuildHlsl, sizeof(kHiZBuildHlsl) - 1, "grass_hiz_build");
		m_csHiZReduce = compile_cs(kHiZReduceHlsl, sizeof(kHiZReduceHlsl) - 1, "grass_hiz_reduce");
		if (!m_csHiZBuild || !m_csHiZReduce)
			m_hizFailed = true; // frustum culling still works
	}
	m_cbCull = make_cb(sizeof(CullCB));
	m_cbHiZ = make_cb(32);
	m_statsBuf = raw_buffer(16, 0);
	m_statsUav = m_statsBuf ? raw_uav(m_statsBuf, 4) : nullptr;
	{
		D3D11_BUFFER_DESC d{};
		d.ByteWidth = 16;
		d.Usage = D3D11_USAGE_STAGING;
		d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		if (FAILED(HW.pDevice->CreateBuffer(&d, nullptr, &m_statsStaging)))
			m_statsStaging = nullptr;
	}
	if (!m_csCull || !m_cbCull || !m_cbHiZ || !m_statsUav)
	{
		Msg("! [GRASS-GPU] GPU grass culling unavailable: grass keeps the CPU path");
		Destroy();
		m_shadersTried = true;
		return false;
	}
	static const UINT zero[4] = {};
	HW.pContext->ClearUnorderedAccessViewUint(m_statsUav, zero);
	m_statsLast[0] = m_statsLast[1] = m_statsLast[2] = 0;

	for (Timer& t : m_timers)
	{
		D3D11_QUERY_DESC qd{};
		qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
		if (FAILED(HW.pDevice->CreateQuery(&qd, &t.disjoint)))
			t.disjoint = nullptr;
		qd.Query = D3D11_QUERY_TIMESTAMP;
		if (FAILED(HW.pDevice->CreateQuery(&qd, &t.begin)))
			t.begin = nullptr;
		if (FAILED(HW.pDevice->CreateQuery(&qd, &t.end)))
			t.end = nullptr;
	}

	m_shadersReady = true;
	Msg("* [GRASS-GPU] compute grass culler ready%s", m_hizFailed ? " (no Hi-Z: its shaders failed)" : "");
	return true;
}

bool CGpuGrassCuller::EnsureBuffers(u32 records, u32 buckets)
{
	if (records > m_recordCap)
	{
		ReleaseViews(); // views of the old buffer
		SafeRelease(m_culledUav);
		SafeRelease(m_culledBuf);
		m_recordCap = 0;
		u32 cap = 16384;
		while (cap < records)
			cap *= 2;
		D3D11_BUFFER_DESC d{};
		d.ByteWidth = cap * 48u;
		d.Usage = D3D11_USAGE_DEFAULT;
		d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		d.StructureByteStride = 48u;
		if (FAILED(HW.pDevice->CreateBuffer(&d, nullptr, &m_culledBuf)))
		{
			m_culledBuf = nullptr;
			return false;
		}
		D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
		u.Format = DXGI_FORMAT_UNKNOWN;
		u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		u.Buffer.NumElements = cap;
		if (FAILED(HW.pDevice->CreateUnorderedAccessView(m_culledBuf, &u, &m_culledUav)))
		{
			m_culledUav = nullptr;
			SafeRelease(m_culledBuf);
			return false;
		}
		m_recordCap = cap;
	}
	if (buckets > m_bucketCap)
	{
		SafeRelease(m_bucketSrv);
		SafeRelease(m_bucketBuf);
		SafeRelease(m_argsUav);
		SafeRelease(m_argsBuf);
		m_bucketCap = 0;
		u32 cap = 256;
		while (cap < buckets)
			cap *= 2;
		D3D11_BUFFER_DESC d{};
		d.ByteWidth = cap * sizeof(SGrassBucketGPU);
		d.Usage = D3D11_USAGE_DYNAMIC;
		d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		d.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		d.StructureByteStride = sizeof(SGrassBucketGPU);
		if (FAILED(HW.pDevice->CreateBuffer(&d, nullptr, &m_bucketBuf)))
		{
			m_bucketBuf = nullptr;
			return false;
		}
		D3D11_SHADER_RESOURCE_VIEW_DESC s{};
		s.Format = DXGI_FORMAT_UNKNOWN;
		s.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		s.Buffer.NumElements = cap;
		if (FAILED(HW.pDevice->CreateShaderResourceView(m_bucketBuf, &s, &m_bucketSrv)))
		{
			m_bucketSrv = nullptr;
			return false;
		}
		m_argsBuf = raw_buffer(cap * 20u, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS);
		m_argsUav = m_argsBuf ? raw_uav(m_argsBuf, cap * 5u) : nullptr;
		if (!m_argsUav)
			return false;
		m_bucketCap = cap;
	}
	return m_culledUav && m_bucketSrv && m_argsUav;
}

ID3D11ShaderResourceView* CGpuGrassCuller::RangeSRV(ID3D11Buffer* buf, u32 first, u32 count)
{
	D3D11_SHADER_RESOURCE_VIEW_DESC s{};
	s.Format = DXGI_FORMAT_UNKNOWN;
	s.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	s.Buffer.FirstElement = first;
	s.Buffer.NumElements = count ? count : 1;
	ID3D11ShaderResourceView* v = nullptr;
	return buf && SUCCEEDED(HW.pDevice->CreateShaderResourceView(buf, &s, &v)) ? v : nullptr;
}

ID3D11ShaderResourceView* CGpuGrassCuller::BucketSRV(u32 b)
{
	if (b >= m_buckets.size() || !m_culledBuf)
		return nullptr;
	if (m_bucketViews.size() < m_buckets.size())
		m_bucketViews.resize(m_buckets.size(), nullptr);
	if (!m_bucketViews[b])
		m_bucketViews[b] = RangeSRV(m_culledBuf, m_buckets[b].srcBase, m_buckets[b].srcCount);
	return m_bucketViews[b];
}

ID3D11ShaderResourceView* CGpuGrassCuller::SourceSRV(ID3D11Buffer* srcBuf, const SGrassBucketGPU& bucket)
{
	ID3D11ShaderResourceView* v = RangeSRV(srcBuf, bucket.srcBase, bucket.srcCount);
	if (v)
		m_views.push_back(v);
	return v;
}

bool CGpuGrassCuller::Dispatch(ID3D11ShaderResourceView* srcSrv, ID3D11Buffer* srcBuf, u32 totalRecords, const SGrassBucketGPU* buckets,
                               u32 bucketCount, const Fmatrix& viewProj, bool mainView)
{
	ReleaseViews();
	m_buckets.clear();
	if (!srcSrv || !srcBuf || !totalRecords || !buckets || !bucketCount || bucketCount > 65535u)
		return false;
	if (!EnsureShaders() || !EnsureBuffers(totalRecords, bucketCount))
		return false;

	PROF_EVENT("CGpuGrassCuller::Dispatch", PROF_CAT(Rendering));

	u32 maxCount = 0;
	for (u32 b = 0; b < bucketCount; ++b)
	{
		maxCount = _max(maxCount, buckets[b].srcCount);
		m_submitted += buckets[b].srcCount;
	}
	if (!upload(m_bucketBuf, buckets, bucketCount * sizeof(SGrassBucketGPU)))
		return false;

	if (mainView)
		m_consumerFrame = Device.dwFrame;
	const bool hiz = mainView && HiZWanted() && !m_hizFailed && m_hizSrv && m_hizFrame + 1 == Device.dwFrame;

	CullCB cb{};
	lateral_planes(viewProj, cb.planes);
	cb.prevView = m_hizView;
	cb.hiz.set(float(m_hizW), float(m_hizH), float(m_hizMips ? m_hizMips - 1 : 0), hiz ? 1.f : 0.f);
	cb.proj.set(_abs(m_hizProj._11), _abs(m_hizProj._22), kNearCut, kDepthBias);
	cb.counts[0] = bucketCount;
	cb.counts[1] = 4;
	cb.counts[2] = (maxCount + 63u) / 64u;
	if (!upload(m_cbCull, &cb, sizeof(cb)))
		return false;

	// vertex t0 may still hold a culled-buffer view of an earlier draw: unbind it through the state cache, so
	// the cache and the device agree while the buffer is a UAV
	SRVSManager.SetVSResource(0, nullptr);
	SRVSManager.Apply();
	{
		FfxComputeScope keep(HW.pContext);
		ID3D11ShaderResourceView* srvs[3] = {srcSrv, m_bucketSrv, hiz ? m_hizSrv : nullptr};
		ID3D11UnorderedAccessView* uavs[3] = {m_culledUav, m_argsUav, m_statsUav};
		HW.pContext->CSSetShader(m_csCull, nullptr, 0);
		HW.pContext->CSSetConstantBuffers(0, 1, &m_cbCull);
		HW.pContext->CSSetShaderResources(0, 3, srvs);
		HW.pContext->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
		HW.pContext->Dispatch(bucketCount, 1, 1);
		ID3D11UnorderedAccessView* none[3] = {};
		HW.pContext->CSSetUnorderedAccessViews(0, 3, none, nullptr);
	}
	m_buckets.assign(buckets, buckets + bucketCount);
	++m_dispatches;
	return true;
}

bool CGpuGrassCuller::EnsureHiZ(u32 width, u32 height)
{
	if (m_hizTex && m_hizW == width && m_hizH == height)
		return true;
	ReleaseHiZ();
	if (width < 16 || height < 16)
		return false;
	u32 mips = 1;
	for (u32 d = _max(width, height); d > 1 && mips < kMaxHiZMips; d >>= 1)
		++mips;
	D3D11_TEXTURE2D_DESC td{};
	td.Width = width;
	td.Height = height;
	td.MipLevels = mips;
	td.ArraySize = 1;
	td.Format = DXGI_FORMAT_R32_FLOAT;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	if (FAILED(HW.pDevice->CreateTexture2D(&td, nullptr, &m_hizTex)))
	{
		m_hizTex = nullptr;
		return false;
	}
	D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
	sd.Format = td.Format;
	sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	sd.Texture2D.MostDetailedMip = 0;
	sd.Texture2D.MipLevels = mips;
	bool ok = SUCCEEDED(HW.pDevice->CreateShaderResourceView(m_hizTex, &sd, &m_hizSrv));
	for (u32 m = 0; ok && m < mips; ++m)
	{
		D3D11_SHADER_RESOURCE_VIEW_DESC msd = sd;
		msd.Texture2D.MostDetailedMip = m;
		msd.Texture2D.MipLevels = 1;
		D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
		ud.Format = td.Format;
		ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		ud.Texture2D.MipSlice = m;
		ok = SUCCEEDED(HW.pDevice->CreateShaderResourceView(m_hizTex, &msd, &m_hizMipSrv[m])) &&
			SUCCEEDED(HW.pDevice->CreateUnorderedAccessView(m_hizTex, &ud, &m_hizMipUav[m]));
	}
	if (!ok)
	{
		ReleaseHiZ();
		return false;
	}
	m_hizW = width;
	m_hizH = height;
	m_hizMips = mips;
	Msg("* [GRASS-GPU] Hi-Z %ux%u, %u mips", width, height, mips);
	return true;
}

void CGpuGrassCuller::BuildHiZ(ID3D11ShaderResourceView* positionSrv, u32 width, u32 height)
{
	if (!EnsureHiZ(width, height))
	{
		Msg("! [GRASS-GPU] cannot create the Hi-Z (%ux%u): frustum culling only", width, height);
		m_hizFailed = true;
		return;
	}
	PROF_EVENT("CGpuGrassCuller::BuildHiZ", PROF_CAT(Rendering));

	Timer& t = m_timers[m_timerNext];
	const bool timed = t.disjoint && t.begin && t.end && !t.pending;
	if (timed)
	{
		HW.pContext->Begin(t.disjoint);
		HW.pContext->End(t.begin);
	}

	// rt_Position is a bound render target after the G-buffer: off the output while the compute reads it
	ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
	ID3D11DepthStencilView* dsv = nullptr;
	HW.pContext->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
	HW.pContext->OMSetRenderTargets(0, nullptr, nullptr);
	{
		FfxComputeScope keep(HW.pContext);
		struct
		{
			u32 dims[4];
			float cut[4];
		} c{{width, height, width, height}, {kNearCut, kFarDepth, 0.f, 0.f}};
		upload(m_cbHiZ, &c, sizeof(c));
		HW.pContext->CSSetConstantBuffers(0, 1, &m_cbHiZ);
		HW.pContext->CSSetShader(m_csHiZBuild, nullptr, 0);
		HW.pContext->CSSetShaderResources(0, 1, &positionSrv);
		HW.pContext->CSSetUnorderedAccessViews(0, 5, m_hizMipUav, nullptr);
		HW.pContext->Dispatch((width + 15u) / 16u, (height + 15u) / 16u, 1u);
		ID3D11UnorderedAccessView* none[5] = {};
		ID3D11ShaderResourceView* noSrv = nullptr;
		HW.pContext->CSSetUnorderedAccessViews(0, 5, none, nullptr);
		HW.pContext->CSSetShaderResources(0, 1, &noSrv);

		HW.pContext->CSSetShader(m_csHiZReduce, nullptr, 0);
		for (u32 m = 5; m < m_hizMips; ++m)
		{
			const u32 sw = _max(width >> (m - 1), 1u), sh = _max(height >> (m - 1), 1u);
			const u32 dw = _max(width >> m, 1u), dh = _max(height >> m, 1u);
			c.dims[0] = sw;
			c.dims[1] = sh;
			c.dims[2] = dw;
			c.dims[3] = dh;
			upload(m_cbHiZ, &c, sizeof(c));
			HW.pContext->CSSetConstantBuffers(0, 1, &m_cbHiZ);
			HW.pContext->CSSetShaderResources(0, 1, &m_hizMipSrv[m - 1]);
			HW.pContext->CSSetUnorderedAccessViews(0, 1, &m_hizMipUav[m], nullptr);
			HW.pContext->Dispatch((dw + 7u) / 8u, (dh + 7u) / 8u, 1u);
			HW.pContext->CSSetUnorderedAccessViews(0, 1, none, nullptr);
			HW.pContext->CSSetShaderResources(0, 1, &noSrv);
		}
	}
	HW.pContext->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
	for (ID3D11RenderTargetView*& v : rtvs)
		SafeRelease(v);
	SafeRelease(dsv);

	if (timed)
	{
		HW.pContext->End(t.end);
		HW.pContext->End(t.disjoint);
		t.pending = true;
		m_timerNext = (m_timerNext + 1) % 4;
	}

	m_hizView = Device.mView;
	m_hizProj = Device.mProject;
	m_hizFrame = Device.dwFrame;
	++m_hizBuilds;
}

void CGpuGrassCuller::PollTimers()
{
	for (Timer& t : m_timers)
	{
		if (!t.pending)
			continue;
		D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
		UINT64 b = 0, e = 0;
		if (HW.pContext->GetData(t.disjoint, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
			HW.pContext->GetData(t.begin, &b, sizeof(b), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
			HW.pContext->GetData(t.end, &e, sizeof(e), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
			continue;
		t.pending = false;
		if (!dj.Disjoint && dj.Frequency && e >= b)
		{
			m_hizMsSum += double(e - b) * 1000.0 / double(dj.Frequency);
			++m_hizMsCount;
		}
	}
}

void CGpuGrassCuller::PollStats()
{
	if (!m_statsPending || !m_statsStaging)
		return;
	D3D11_MAPPED_SUBRESOURCE m{};
	if (HW.pContext->Map(m_statsStaging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m) != S_OK)
		return;
	u32 now[3];
	std::memcpy(now, m.pData, sizeof(now));
	HW.pContext->Unmap(m_statsStaging, 0);
	m_statsPending = false;

	const u32 frames = _max(m_logFrames, 1u);
	const double f = double(frames);
	const u32 drawn = now[0] - m_statsLast[0], frustum = now[1] - m_statsLast[1], hiz = now[2] - m_statsLast[2];
	std::memcpy(m_statsLast, now, sizeof(now));
	const u64 submitted = m_submitted - m_submittedLast;
	const u64 fallback = m_fallbackRecords - m_fallbackLast;
	const u32 dispatches = m_dispatches - m_dispatchesLast;
	const u32 builds = m_hizBuilds - m_hizBuildsLast;
	m_submittedLast = m_submitted;
	m_fallbackLast = m_fallbackRecords;
	m_dispatchesLast = m_dispatches;
	m_hizBuildsLast = m_hizBuilds;
	string128 ms = "n/a";
	if (m_hizMsCount)
		xr_sprintf(ms, "%.3f ms", m_hizMsSum / double(m_hizMsCount));
	Msg("* [GRASS-GPU] %u frames: submitted %.0f/frame, drawn %.0f/frame (frustum-culled %.0f, Hi-Z-culled %.0f), %.1f dispatches/frame, "
		"uncull'd fallback %.0f/frame, Hi-Z built %u times, Hi-Z build GPU %s",
		frames, double(submitted) / f, double(drawn) / f, double(frustum) / f, double(hiz) / f, double(dispatches) / f,
		double(fallback) / f, builds, ms);
	m_hizMsSum = 0.0;
	m_hizMsCount = 0;
	m_logFrames = 0;
}

void CGpuGrassCuller::FrameEnd(ID3D11ShaderResourceView* positionSrv, u32 width, u32 height, bool msaa)
{
	if (!Mode() || !m_shadersReady)
		return;

	// the pyramid only while a main-view dispatch used it in the last frames (the consumer is enabled)
	const bool consumer = Device.dwFrame - m_consumerFrame <= 2u;
	if (consumer && HiZWanted() && !m_hizFailed && !msaa && positionSrv && m_csHiZBuild && m_csHiZReduce)
		BuildHiZ(positionSrv, width, height);

	PollTimers();
	PollStats();
	++m_logFrames;
	if (!m_statsPending && m_logFrames >= 600 && m_statsStaging && m_statsBuf)
	{
		HW.pContext->CopyResource(m_statsStaging, m_statsBuf);
		m_statsPending = true; // logged once the copy has landed (PollStats)
	}
}

#endif // USE_DX11
