#pragma once

#if defined(USE_DX11)

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

class CTexture;

// Mip streaming of world textures (port of Next Gen 1.0.4 r4_texture_streamer), r__tex_stream 0/1/2 (off / on / by card
// size). Off: textures load exactly as before. Switching it on in game applies to textures loaded from then on (the next
// level load); switching it off brings the streamed ones to full detail as they are drawn.
//   1. A streamable 2D DDS (BC or plain RGBA formats, >= 512 px, complete mip chain, not UI/sky/FX/LUT/detail/...)
//      loads only its mip tail (<= XR_TEX_STREAM_TAIL px, default 128) as an immutable GPU texture: the CTexture is
//      valid and bindable at once.
//   2. Textures bound in the last frames (CTexture::dwLastUsedFrame, set by Apply) are promoted: a worker thread reads
//      the bytes of the needed mips from the file (loose files are mapped, so the top mips of unused textures are
//      never read) and creates a texture from them.
//   3. The render thread swaps the new surface into the CTexture at frame start (XR_TEX_STREAM_UPLOAD_MB per frame,
//      default 12) and lowers the view's most detailed mip one level every two frames, instead of popping from the
//      tail to full size. NG ramps a fractional SetResourceMinLOD; the Vulkan layer has no per-resource LOD clamp
//      (Vulkan has none either without VK_EXT_image_view_min_lod), so the SRV's MostDetailedMip does it in whole mips.
//   4. Over the VRAM budget (IDXGIAdapter3::QueryVideoMemoryInfo = VMA's heap budget, minus what is not streamed; or
//      XR_TEX_STREAM_BUDGET_MB) the least recently used promoted textures drop back to their resident tail (no IO).
// The CTexture object never changes, only its surface/view, so shaders and scripts that refer to it by name keep a valid
// texture. A consumer that takes the surface itself (CTexture::surface_get) gets the full chain synchronously and the
// texture leaves streaming. Every 600 frames one log line: resident MB, streamed-in / evicted counts, pending jobs.
class CTextureStreamer
{
public:
	static bool Enabled(); // r__tex_stream / XR_TEX_STREAM: new textures load streamed
	bool Active(); // Enabled, or textures loaded streamed are still around
	static CTextureStreamer& Instance();

	// CTexture::Load (any thread). True: the texture is now streamed and out* hold its tail (references owned by the
	// CTexture); outWidth/outHeight are its full size at the user's texture LOD (what get_Width/get_Height report).
	bool TryLoadTexture(CTexture* tex, LPCSTR rawName, ID3DBaseTexture*& outSurf, ID3DShaderResourceView*& outSrv,
		u32& outMemBytes, u32& outWidth, u32& outHeight);

	// CTexture::Unload, before the CTexture releases its surface
	void UnregisterTexture(CTexture* tex);

	// CTexture::surface_get: loads the full chain now, swaps it in and stops streaming the texture
	void MakeResident(CTexture* tex);

	// render thread, once per frame before the scene: commits finished promotions, steps view ramps, demotes under
	// VRAM pressure, queues new promotions, logs every 600 frames
	void Update(u32 curFrame);

	// the camera jumped far (fast travel): shed far-side mips before the destination's textures come in
	void NotifyCameraTeleport(u32 curFrame);

	// device destroy
	void DrainAndShutdown();

	void LogStats();
	void LogTexturesOutsideVram();

private:
	CTextureStreamer() = default;
	~CTextureStreamer();

	struct SMipLayout
	{
		u32 width = 0;
		u32 height = 0;
		u32 rowPitch = 0;
		u32 slicePitch = 0;
		u64 fileOffset = 0;
	};

	struct SDdsInfo
	{
		u32 width = 0;
		u32 height = 0;
		u32 mipCount = 0;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		u64 dataOffset = 0;
		u64 fileSize = 0;
		SMipLayout mips[16]{};
	};

	struct SStreamEntry
	{
		CTexture* tex = nullptr;
		u64 generation = 0;
		xr_string resolvedPath;
		SDdsInfo dds{};

		u32 minAllowedMip = 0; // the user's texture LOD (get_texture_load_lod)
		u32 tailMip = 0;       // first mip of the always resident tail
		u32 currentMip = 0;    // first mip of the bound texture (tailMip: the tail is bound)
		u32 viewMip = 0;       // most detailed mip the bound view shows (absolute); > currentMip while ramping
		u32 tailBytes = 0;
		u32 hiBytes = 0;

		ID3D11Texture2D* tailTex = nullptr;
		ID3DShaderResourceView* tailSrv = nullptr;
		ID3D11Texture2D* hiTex = nullptr;
		ID3DShaderResourceView* hiSrv = nullptr;

		u32 lastUsedFrame = 0;
		u32 lastPromotedFrame = 0;
		u32 lastRampFrame = 0;
		int priorityBoost = 0;
		u32 listIdx = u32(-1);
		bool pinned = false;
		bool inFlight = false;
		bool ramping = false;
		bool outside = false; // hiTex landed in system memory
	};

	struct SPromoteRequest
	{
		CTexture* tex = nullptr;
		u64 generation = 0;
		xr_string resolvedPath;
		SDdsInfo dds{};
		u32 targetMip = 0;
	};

	struct SPromoteResult
	{
		CTexture* tex = nullptr;
		u64 generation = 0;
		u32 targetMip = 0;
		u32 bytes = 0;
		ID3D11Texture2D* newTex = nullptr;
		bool ok = false;
	};

	void EnsureWorkerStarted();
	void WorkerLoop();
	void PollVramBudget(u32 curFrame);
	void RemoveEntryLocked(SStreamEntry* e);
	void StopRampLocked(SStreamEntry* e);

	static bool IsStreamableName(LPCSTR lowerName, int& outPriorityBoost);
	static bool ResolveDdsPath(LPCSTR rawName, string_path& outResolved);
	static bool ParseDdsHeader(LPCSTR resolvedPath, SDdsInfo& outInfo);
	static bool ReadMipsAndCreate(LPCSTR resolvedPath, const SDdsInfo& info, u32 firstMip, ID3D11Texture2D*& outTex, u32& outBytes);
	static ID3DShaderResourceView* CreateView(ID3D11Texture2D* tex, DXGI_FORMAT format, u32 mostDetailedMip);

	// entries, accounting and deferred releases: m_mutex
	std::mutex m_mutex;
	std::unordered_map<CTexture*, SStreamEntry*> m_entries;
	std::vector<SStreamEntry*> m_entryList;
	std::vector<SStreamEntry*> m_rampingEntries;
	// old surfaces/views of swaps, released at the next Update (after the frame that may still bind them by pointer)
	std::vector<ID3DBaseTexture*> m_deferredSurfaces;
	std::vector<ID3DShaderResourceView*> m_deferredViews;
	bool m_swappedOffUpdate = false;          // MakeResident swapped: the next Update resets the SRV state cache
	u64 m_nextGeneration = 1;
	u64 m_totalTailBytes = 0;
	u64 m_totalHiBytes = 0;

	// worker queue: m_queueMutex
	std::mutex m_queueMutex;
	std::condition_variable m_queueCv;
	std::deque<SPromoteRequest> m_pendingJobs;
	std::deque<SPromoteResult> m_completedJobs;
	std::thread m_worker;
	std::atomic<bool> m_workerRunning{false};
	std::atomic<bool> m_workerStop{false};
	u32 m_inFlightCount = 0;

	// render thread only
	u32 m_lastScanFrame = 0;
	u64 m_roomBytes = 0; // on the card for textures that lie outside
	u64 m_vramBudgetBytes = 0;
	u64 m_vramUsageBytes = 0;
	u64 m_effectivePoolBudgetBytes = 2048ull << 20;
	u32 m_lastVramPollFrame = 0;
	u32 m_teleportCleanupUntilFrame = 0;
	u32 m_lastStatsLogFrame = 0;
	u32 m_totalPromotions = 0;
	u32 m_totalDemotions = 0;
	bool m_vramEmergency = false;
	std::atomic<bool> m_hasEntries{false};
};

#endif // USE_DX11
