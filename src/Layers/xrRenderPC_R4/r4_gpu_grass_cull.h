#pragma once

#if defined(USE_DX11)

// ============================================================================================================
// GPU grass culling + indirect instanced draws + Hi-Z depth pyramid (T-0117, after Next Gen 1.0.4
// r4_gpu_grass_cull / native_grass_cull.cs / native_hiz_build.cs / native_hiz_reduce.cs).
//
// XR_GRASS_GPU_CULL=1 (off by default: the CPU path is untouched). Applies to the instanced grass shaders, the
// ones that read "StructuredBuffer<InstanceData> detail_buffer : register(t0)" with SV_InstanceID (SSS 24 "Grass
// Instancing"): the CPU builds exactly the InstanceData records it uploads today, one bucket per (detail object,
// shader pass); one dispatch per hw_Render_dump call tests every record against the view's lateral frustum planes
// and (main view only) the previous frame's Hi-Z, and compacts the survivors in their CPU order (a stable,
// per-bucket scan: SV_InstanceID still walks the records in the same order, only culled ones are missing), and
// writes each bucket's DrawIndexedInstancedIndirect arguments. The "array"-constant grass shaders cannot be fed
// from the GPU and keep the CPU path.
//   XR_GRASS_GPU_CULL=2  also cull the shadow-map passes (lateral planes of RCache's view * projection)
//   XR_GRASS_GPU_HIZ=0   frustum only, no Hi-Z (the pyramid is never built)
// The Hi-Z (max view depth per texel, R32F, full mip chain) is built from rt_Position.z after the main G-buffer,
// only while a main-view consumer has run in the last frames. Engine-owned HLSL: embedded below, compiled at
// runtime by D3DCompile (on the Vulkan renderer that is DXC -> SPIR-V, cs_6_0).
// ============================================================================================================

struct SGrassBucketGPU // matches the cull shader's Bucket, 32 bytes
{
	u32 srcBase;    // first record in the source (and culled) buffer, a multiple of kAlign
	u32 srcCount;   // records of the bucket
	u32 indexCount; // indices of one model copy
	u32 startIndex;
	s32 baseVertex;
	float radiusK;  // bounding radius per unit instance scale (|sphere.P| + sphere.R of the detail model)
	u32 pad0;
	u32 pad1;
};

class CGpuGrassCuller
{
public:
	// bucket bases are multiples of this (a 48-byte record * 16 = 768 bytes: any storage-buffer offset alignment)
	static constexpr u32 kAlign = 16;

	static CGpuGrassCuller& Instance();
	static int Mode();      // XR_GRASS_GPU_CULL: 0 off, 1 colour views, 2 also shadow maps
	static bool HiZWanted(); // XR_GRASS_GPU_HIZ, default on

	void Destroy();

	// srcSrv views the InstanceData records (all buckets). viewProj: the view's row-vector view * projection.
	// mainView: the main camera's G-buffer pass (the Hi-Z of the previous frame is valid there).
	// False: nothing was dispatched; the caller draws the records uncull'd (FallbackSRV).
	bool Dispatch(ID3D11ShaderResourceView* srcSrv, ID3D11Buffer* srcBuf, u32 totalRecords, const SGrassBucketGPU* buckets,
	              u32 bucketCount, const Fmatrix& viewProj, bool mainView);

	// after a successful Dispatch: the culled records of bucket b (SV_InstanceID 0..n-1) and its draw arguments
	ID3D11ShaderResourceView* BucketSRV(u32 b);
	ID3D11Buffer* Args() const { return m_argsBuf; }
	static u32 ArgsOffset(u32 b) { return b * 20u; }
	// without a dispatch: bucket b straight from the source buffer
	ID3D11ShaderResourceView* SourceSRV(ID3D11Buffer* srcBuf, const SGrassBucketGPU& bucket);
	void ReleaseViews(); // the per-bucket views of the last Dispatch / SourceSRV calls

	void CountFallback(u32 records) { m_fallbackRecords += records; }

	// once per frame after the main G-buffer: builds the Hi-Z when a consumer wants it, logs every 600 frames
	void FrameEnd(ID3D11ShaderResourceView* positionSrv, u32 width, u32 height, bool msaa);

private:
	CGpuGrassCuller() = default;
	~CGpuGrassCuller() = default; // D3D objects go in Destroy (device / level teardown), not at exit

	struct CullCB
	{
		Fvector4 planes[6];
		Fmatrix prevView;
		Fvector4 hiz;    // width, height, max mip, enabled
		Fvector4 proj;   // |P11|, |P22| of the Hi-Z frame, near cut, depth bias
		u32 counts[4];   // bucket count, plane count, chunks of the largest bucket, unused
	};

	bool EnsureShaders();
	bool EnsureBuffers(u32 records, u32 buckets);
	bool EnsureHiZ(u32 width, u32 height);
	void ReleaseHiZ();
	void BuildHiZ(ID3D11ShaderResourceView* positionSrv, u32 width, u32 height);
	void PollTimers();
	void PollStats();
	ID3D11ShaderResourceView* RangeSRV(ID3D11Buffer* buf, u32 first, u32 count);

	bool m_shadersTried = false;
	bool m_shadersReady = false;

	ID3D11ComputeShader* m_csCull = nullptr;
	ID3D11ComputeShader* m_csHiZBuild = nullptr;
	ID3D11ComputeShader* m_csHiZReduce = nullptr;
	ID3D11Buffer* m_cbCull = nullptr;
	ID3D11Buffer* m_cbHiZ = nullptr;

	u32 m_recordCap = 0;
	ID3D11Buffer* m_culledBuf = nullptr;
	ID3D11UnorderedAccessView* m_culledUav = nullptr;

	u32 m_bucketCap = 0;
	ID3D11Buffer* m_bucketBuf = nullptr; // dynamic, structured
	ID3D11ShaderResourceView* m_bucketSrv = nullptr;
	ID3D11Buffer* m_argsBuf = nullptr;   // DRAWINDIRECT_ARGS, raw UAV
	ID3D11UnorderedAccessView* m_argsUav = nullptr;

	// GPU counters (raw, 4 uints): drawn, frustum-culled, Hi-Z-culled; staging copy for the log
	ID3D11Buffer* m_statsBuf = nullptr;
	ID3D11UnorderedAccessView* m_statsUav = nullptr;
	ID3D11Buffer* m_statsStaging = nullptr;
	bool m_statsPending = false;
	u32 m_statsLast[3] = {};

	xr_vector<SGrassBucketGPU> m_buckets; // of the last Dispatch
	xr_vector<ID3D11ShaderResourceView*> m_views;
	xr_vector<ID3D11ShaderResourceView*> m_bucketViews; // index = bucket of the last Dispatch, created lazily

	// Hi-Z pyramid
	enum { kMaxHiZMips = 14 };
	ID3D11Texture2D* m_hizTex = nullptr;
	ID3D11ShaderResourceView* m_hizSrv = nullptr;
	ID3D11ShaderResourceView* m_hizMipSrv[kMaxHiZMips] = {};
	ID3D11UnorderedAccessView* m_hizMipUav[kMaxHiZMips] = {};
	u32 m_hizW = 0, m_hizH = 0, m_hizMips = 0;
	bool m_hizFailed = false;
	u32 m_hizFrame = u32(-1);        // Device.dwFrame of the last build
	u32 m_consumerFrame = u32(-100); // last frame a main-view dispatch wanted the Hi-Z
	Fmatrix m_hizView = Fidentity;
	Fmatrix m_hizProj = Fidentity;

	struct Timer
	{
		ID3D11Query* disjoint = nullptr;
		ID3D11Query* begin = nullptr;
		ID3D11Query* end = nullptr;
		bool pending = false;
	};
	Timer m_timers[4];
	u32 m_timerNext = 0;
	double m_hizMsSum = 0.0;
	u32 m_hizMsCount = 0;

	// CPU-side counters for the 600-frame log
	u64 m_submitted = 0, m_submittedLast = 0;
	u64 m_fallbackRecords = 0, m_fallbackLast = 0;
	u32 m_dispatches = 0, m_dispatchesLast = 0;
	u32 m_hizBuilds = 0, m_hizBuildsLast = 0;
	u32 m_logFrames = 0;
};

#endif // USE_DX11
