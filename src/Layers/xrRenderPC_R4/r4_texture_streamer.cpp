#include "stdafx.h"

#if defined(USE_DX11)

#include "r4_texture_streamer.h"
#include "../xrRender/SH_Texture.h"
#include "../xrRender/dxRenderDeviceRender.h"
#include "../xrRender/ResourceManager.h"
#include "../xrRenderDX10/StateManager/dx10ShaderResourceStateCache.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>

void fix_texture_name(LPSTR fn);
int get_texture_load_lod(LPCSTR fn);

// ============================================================================
// DDS header (self-contained: no D3DX, the header and the needed mips are read straight from the file)
// ============================================================================
#if defined(USE_VK)
namespace xrvk
{
uint64_t vram_slack(); // vkDXGI.cpp
bool outside_vram(ID3D11Resource* r);
uint64_t vram_texture_ceiling(uint64_t budget);
}
#else
namespace xrvk
{
static uint64_t vram_slack() { return 0; }
static bool outside_vram(ID3D11Resource*) { return false; }
static uint64_t vram_texture_ceiling(uint64_t budget) { return budget; }
}
#endif

namespace
{
	constexpr u32 kDdsMagic = 0x20534444u; // "DDS "
	constexpr u32 kDdpfFourCC = 0x00000004u;
	constexpr u32 kDdpfRgb = 0x00000040u;
	constexpr u32 kDdsCaps2Cubemap = 0x00000200u;
	constexpr u32 kDdsCaps2Volume = 0x00200000u;
	constexpr u32 kResourceDimensionTexture2D = 3; // D3D11_RESOURCE_DIMENSION_TEXTURE2D
	constexpr u32 kResourceMiscTextureCube = 0x4;  // D3D11_RESOURCE_MISC_TEXTURECUBE

	constexpr u32 MakeFourCC(char a, char b, char c, char d)
	{
		return u32(u8(a)) | (u32(u8(b)) << 8u) | (u32(u8(c)) << 16u) | (u32(u8(d)) << 24u);
	}

#pragma pack(push, 1)
	struct DDS_PIXELFORMAT_LOCAL
	{
		u32 dwSize;
		u32 dwFlags;
		u32 dwFourCC;
		u32 dwRGBBitCount;
		u32 dwRBitMask;
		u32 dwGBitMask;
		u32 dwBBitMask;
		u32 dwABitMask;
	};

	struct DDS_HEADER_LOCAL
	{
		u32 dwSize;
		u32 dwFlags;
		u32 dwHeight;
		u32 dwWidth;
		u32 dwPitchOrLinearSize;
		u32 dwDepth;
		u32 dwMipMapCount;
		u32 dwReserved1[11];
		DDS_PIXELFORMAT_LOCAL ddspf;
		u32 dwCaps;
		u32 dwCaps2;
		u32 dwCaps3;
		u32 dwCaps4;
		u32 dwReserved2;
	};

	struct DDS_HEADER_DXT10_LOCAL
	{
		u32 dxgiFormat;
		u32 resourceDimension;
		u32 miscFlag;
		u32 arraySize;
		u32 miscFlags2;
	};
#pragma pack(pop)

	static_assert(sizeof(DDS_PIXELFORMAT_LOCAL) == 32, "DDS_PIXELFORMAT size mismatch");
	static_assert(sizeof(DDS_HEADER_LOCAL) == 124, "DDS_HEADER size mismatch");
	static_assert(sizeof(DDS_HEADER_DXT10_LOCAL) == 20, "DDS_HEADER_DXT10 size mismatch");

	bool GetFormatMetrics(DXGI_FORMAT fmt, bool& isBlockCompressed, u32& bytesPerBlockOrPixel)
	{
		switch (fmt)
		{
		case DXGI_FORMAT_BC1_TYPELESS:
		case DXGI_FORMAT_BC1_UNORM:
		case DXGI_FORMAT_BC1_UNORM_SRGB:
		case DXGI_FORMAT_BC4_TYPELESS:
		case DXGI_FORMAT_BC4_UNORM:
		case DXGI_FORMAT_BC4_SNORM:
			isBlockCompressed = true;
			bytesPerBlockOrPixel = 8;
			return true;

		case DXGI_FORMAT_BC2_TYPELESS:
		case DXGI_FORMAT_BC2_UNORM:
		case DXGI_FORMAT_BC2_UNORM_SRGB:
		case DXGI_FORMAT_BC3_TYPELESS:
		case DXGI_FORMAT_BC3_UNORM:
		case DXGI_FORMAT_BC3_UNORM_SRGB:
		case DXGI_FORMAT_BC5_TYPELESS:
		case DXGI_FORMAT_BC5_UNORM:
		case DXGI_FORMAT_BC5_SNORM:
		case DXGI_FORMAT_BC6H_TYPELESS:
		case DXGI_FORMAT_BC6H_UF16:
		case DXGI_FORMAT_BC6H_SF16:
		case DXGI_FORMAT_BC7_TYPELESS:
		case DXGI_FORMAT_BC7_UNORM:
		case DXGI_FORMAT_BC7_UNORM_SRGB:
			isBlockCompressed = true;
			bytesPerBlockOrPixel = 16;
			return true;

		case DXGI_FORMAT_R8_UNORM:
		case DXGI_FORMAT_R8_SNORM:
			isBlockCompressed = false;
			bytesPerBlockOrPixel = 1;
			return true;

		case DXGI_FORMAT_R8G8_UNORM:
		case DXGI_FORMAT_R8G8_SNORM:
			isBlockCompressed = false;
			bytesPerBlockOrPixel = 2;
			return true;

		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8X8_UNORM:
		case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
			isBlockCompressed = false;
			bytesPerBlockOrPixel = 4;
			return true;

		case DXGI_FORMAT_R16G16B16A16_FLOAT:
			isBlockCompressed = false;
			bytesPerBlockOrPixel = 8;
			return true;

		default:
			return false;
		}
	}

	// Legacy pixel formats. A8R8G8B8 files are B8G8R8A8 in memory: the classic path (dds_swap_red_blue in
	// dx10Texture.cpp) swaps them to R8G8B8A8, here the texture takes the bytes as they are; both sample the same.
	DXGI_FORMAT LegacyPfToDxgi(const DDS_PIXELFORMAT_LOCAL& pf)
	{
		if (pf.dwFlags & kDdpfFourCC)
		{
			switch (pf.dwFourCC)
			{
			case MakeFourCC('D', 'X', 'T', '1'): return DXGI_FORMAT_BC1_UNORM;
			case MakeFourCC('D', 'X', 'T', '3'): return DXGI_FORMAT_BC2_UNORM;
			case MakeFourCC('D', 'X', 'T', '5'): return DXGI_FORMAT_BC3_UNORM;
			case MakeFourCC('A', 'T', 'I', '1'):
			case MakeFourCC('B', 'C', '4', 'U'): return DXGI_FORMAT_BC4_UNORM;
			case MakeFourCC('B', 'C', '4', 'S'): return DXGI_FORMAT_BC4_SNORM;
			case MakeFourCC('A', 'T', 'I', '2'):
			case MakeFourCC('B', 'C', '5', 'U'): return DXGI_FORMAT_BC5_UNORM;
			case MakeFourCC('B', 'C', '5', 'S'): return DXGI_FORMAT_BC5_SNORM;
			default: return DXGI_FORMAT_UNKNOWN;
			}
		}

		if ((pf.dwFlags & kDdpfRgb) && pf.dwRGBBitCount == 32)
		{
			if (pf.dwRBitMask == 0x000000FFu && pf.dwGBitMask == 0x0000FF00u &&
				pf.dwBBitMask == 0x00FF0000u && pf.dwABitMask == 0xFF000000u)
				return DXGI_FORMAT_R8G8B8A8_UNORM;

			if (pf.dwRBitMask == 0x00FF0000u && pf.dwGBitMask == 0x0000FF00u &&
				pf.dwBBitMask == 0x000000FFu && pf.dwABitMask == 0xFF000000u)
				return DXGI_FORMAT_B8G8R8A8_UNORM;

			if (pf.dwRBitMask == 0x00FF0000u && pf.dwGBitMask == 0x0000FF00u &&
				pf.dwBBitMask == 0x000000FFu && pf.dwABitMask == 0x00000000u)
				return DXGI_FORMAT_B8G8R8X8_UNORM;
		}

		return DXGI_FORMAT_UNKNOWN;
	}

	int EnvInt(const char* name, int def, int lo, int hi)
	{
		const char* v = getenv(name);
		if (!v || !*v)
			return def;
		return clampr(atoi(v), lo, hi);
	}

	// tunables (env, read once)
	u32 TailRes() { static const u32 v = u32(EnvInt("XR_TEX_STREAM_TAIL", 128, 64, 256)); return v; }
	u32 UploadMB() { static const u32 v = u32(EnvInt("XR_TEX_STREAM_UPLOAD_MB", 12, 1, 64)); return v; }
	u32 BudgetMB() { static const u32 v = u32(EnvInt("XR_TEX_STREAM_BUDGET_MB", 0, 0, 65536)); return v; }

	// a - b for frame counters that start again at a level load: a counter "from the future" counts as long ago
	u32 FramesSince(u32 now, u32 then)
	{
		return now >= then ? now - then : 0x7FFFFFFFu;
	}

	constexpr u32 kStatsInterval = 600;
	constexpr u32 kRampStepFrames = 2;   // one mip finer every 2 frames (NG: MinLOD -0.5 per frame)
	constexpr u32 kMaxRampViewsPerFrame = 64;
	constexpr u32 kMaxInFlight = 4;
}

// ============================================================================
// CTextureStreamer
// ============================================================================
// r__tex_stream: 0 off, 1 on, 2 (default) only for cards up to 8 GB; XR_TEX_STREAM=0/1 in the environment wins.
// It saves memory at the price of textures that sharpen a moment after they come into view. A 4 GB card spilled up to
// 0.7 GB to system memory without it; a 12 GB card has the room and only got the blur (tester report, v0.2.8).
bool CTextureStreamer::Enabled()
{
	static const int forced = []
	{
		const char* v = getenv("XR_TEX_STREAM");
		return v && *v ? int(*v != '0') : -1;
	}();
	if (forced >= 0)
		return forced != 0;
	if (ps_r__tex_stream != 2)
		return ps_r__tex_stream != 0;

	static const bool small_card = []
	{
		DXGI_ADAPTER_DESC desc{};
		if (!HW.m_pAdapter || FAILED(HW.m_pAdapter->GetDesc(&desc)))
			return true;
		const u64 mb = u64(desc.DedicatedVideoMemory) >> 20;
		const bool small = mb <= 8704; // 8 GB cards report a little more or less than 8192
		Msg("* [TexStream] r__tex_stream 2 (auto): %s, the card has %llu MB", small ? "on" : "off", (unsigned long long)mb);
		return small;
	}();
	return small_card;
}

bool CTextureStreamer::Active()
{
	return Enabled() || m_hasEntries.load(std::memory_order_relaxed);
}

CTextureStreamer& CTextureStreamer::Instance()
{
	static CTextureStreamer s_instance;
	return s_instance;
}

CTextureStreamer::~CTextureStreamer()
{
	DrainAndShutdown();
}

void CTextureStreamer::EnsureWorkerStarted()
{
	if (m_workerRunning.load(std::memory_order_acquire))
		return;

	std::lock_guard<std::mutex> qlock(m_queueMutex);
	if (m_workerRunning.load(std::memory_order_relaxed))
		return;

	m_workerStop.store(false, std::memory_order_release);
	m_workerRunning.store(true, std::memory_order_release);
	m_worker = std::thread([this]() { WorkerLoop(); });
}

void CTextureStreamer::StopRampLocked(SStreamEntry* e)
{
	if (!e->ramping)
		return;
	auto rit = std::find(m_rampingEntries.begin(), m_rampingEntries.end(), e);
	if (rit != m_rampingEntries.end())
	{
		*rit = m_rampingEntries.back();
		m_rampingEntries.pop_back();
	}
	e->ramping = false;
}

// takes the entry out of all lists and drops its own references; the CTexture keeps its own
void CTextureStreamer::RemoveEntryLocked(SStreamEntry* e)
{
	auto it = m_entries.find(e->tex);
	if (it != m_entries.end() && it->second == e)
		m_entries.erase(it);
	if (e->listIdx < m_entryList.size() && m_entryList[e->listIdx] == e)
	{
		SStreamEntry* back = m_entryList.back();
		m_entryList[e->listIdx] = back;
		back->listIdx = e->listIdx;
		m_entryList.pop_back();
	}
	m_hasEntries.store(!m_entryList.empty(), std::memory_order_relaxed);
	StopRampLocked(e);
	m_totalTailBytes = (m_totalTailBytes >= e->tailBytes) ? (m_totalTailBytes - e->tailBytes) : 0;
	m_totalHiBytes = (m_totalHiBytes >= e->hiBytes) ? (m_totalHiBytes - e->hiBytes) : 0;
	_RELEASE(e->tailSrv);
	_RELEASE(e->tailTex);
	_RELEASE(e->hiSrv);
	_RELEASE(e->hiTex);
	xr_delete(e);
}

void CTextureStreamer::DrainAndShutdown()
{
	if (m_workerRunning.load(std::memory_order_acquire))
	{
		{
			std::lock_guard<std::mutex> qlock(m_queueMutex);
			m_workerStop.store(true, std::memory_order_release);
			m_pendingJobs.clear();
		}
		m_queueCv.notify_all();
		if (m_worker.joinable())
			m_worker.join();
		m_workerRunning.store(false, std::memory_order_release);
	}

	{
		std::lock_guard<std::mutex> qlock(m_queueMutex);
		for (auto& res : m_completedJobs)
			_RELEASE(res.newTex);
		m_completedJobs.clear();
		m_pendingJobs.clear();
		m_inFlightCount = 0;
	}

	std::lock_guard<std::mutex> lock(m_mutex);
	while (!m_entryList.empty())
		RemoveEntryLocked(m_entryList.back());
	m_entries.clear();
	m_rampingEntries.clear();
	m_totalTailBytes = 0;
	m_totalHiBytes = 0;
	for (ID3DShaderResourceView* v : m_deferredViews)
		_RELEASE(v);
	for (ID3DBaseTexture* t : m_deferredSurfaces)
		_RELEASE(t);
	m_deferredViews.clear();
	m_deferredSurfaces.clear();
}

bool CTextureStreamer::IsStreamableName(LPCSTR lowerName, int& outPriorityBoost)
{
	outPriorityBoost = 0;
	if (!lowerName || !lowerName[0])
		return false;

	// never special, UI, HUD reticle, sky, lightmap, LUT, splat mask, detail, water or FX textures
	static const char* const kPrefixes[] = {"ui", "intro", "sky", "fx", "pfx", "ed", "glow", "water", "map", "detail", "internal"};
	for (const char* p : kPrefixes)
	{
		const size_t n = strlen(p);
		if (strncmp(lowerName, p, n) == 0 && (lowerName[n] == '\\' || lowerName[n] == '/'))
			return false;
	}

	static const char* const kSubstrings[] = {"$user$", "$null", "lmap", "_mask", "_lut", "lut_", "font", "crosshair",
		"reticle", "gasmask", "nvg", "pda", "lens", "scope", "optic", "noise", "rain", "sun", "moon", "flare", "cloud"};
	for (const char* s : kSubstrings)
		if (strstr(lowerName, s))
			return false;

	// first-person weapons, hands and actors first
	if (strncmp(lowerName, "wpn\\", 4) == 0 || strncmp(lowerName, "wpn/", 4) == 0 ||
		strstr(lowerName, "hands") || strstr(lowerName, "act_arm"))
	{
		outPriorityBoost = 10000;
	}
	else if (strncmp(lowerName, "act\\", 4) == 0 || strncmp(lowerName, "act/", 4) == 0 ||
		strncmp(lowerName, "item\\", 5) == 0 || strncmp(lowerName, "item/", 5) == 0)
	{
		outPriorityBoost = 4000;
	}

	return true;
}

// the same lookup order as CRender::texture_load (dx10Texture.cpp); dummy-bump fallbacks stay on the classic path
bool CTextureStreamer::ResolveDdsPath(LPCSTR rawName, string_path& outResolved)
{
	if (!rawName || !rawName[0])
		return false;

	string_path fname;
	xr_strcpy(fname, rawName);
	fix_texture_name(fname);

	if (strstr(fname, "_bump"))
	{
		if (!FS.exist(outResolved, "$game_textures$", fname, ".dds"))
			return false;
		if (Core.ParamsData.test(ECoreParams::no_bump_mode2) ||
			(Core.ParamsData.test(ECoreParams::no_bump_mode1) && strstr(fname, "_bump#")))
			return false;
		return true;
	}

	if (FS.exist(outResolved, "$level$", fname, ".dds")) return true;
	if (FS.exist(outResolved, "$game_saves$", fname, ".dds")) return true;
	if (FS.exist(outResolved, "$game_textures$", fname, ".dds")) return true;
	return false;
}

bool CTextureStreamer::ParseDdsHeader(LPCSTR resolvedPath, SDdsInfo& outInfo)
{
	// large files are mapped (CVirtualFileReader): only the header page is touched here
	IReader* S = FS.r_open(resolvedPath);
	if (!S)
		return false;
	const u64 fileSize = u64(S->length());
	u8 hdrBuf[4 + sizeof(DDS_HEADER_LOCAL) + sizeof(DDS_HEADER_DXT10_LOCAL)]{};
	const u64 bytesRead = std::min<u64>(sizeof(hdrBuf), fileSize);
	if (bytesRead < 4 + sizeof(DDS_HEADER_LOCAL))
	{
		FS.r_close(S);
		return false;
	}
	std::memcpy(hdrBuf, S->pointer(), size_t(bytesRead));
	FS.r_close(S);

	u32 magic = 0;
	std::memcpy(&magic, hdrBuf, sizeof(u32));
	if (magic != kDdsMagic)
		return false;

	DDS_HEADER_LOCAL hdr{};
	std::memcpy(&hdr, hdrBuf + 4, sizeof(DDS_HEADER_LOCAL));
	if (hdr.dwSize != sizeof(DDS_HEADER_LOCAL) || hdr.ddspf.dwSize != sizeof(DDS_PIXELFORMAT_LOCAL))
		return false;

	// no cubemaps, volumes or textures without a real mip chain
	if (hdr.dwCaps2 & (kDdsCaps2Cubemap | kDdsCaps2Volume))
		return false;
	if (hdr.dwWidth == 0 || hdr.dwHeight == 0 || hdr.dwMipMapCount < 5 || hdr.dwMipMapCount > 16)
		return false;
	if (std::max(hdr.dwWidth, hdr.dwHeight) < 512u)
		return false;

	DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
	u64 dataOffset = 4 + sizeof(DDS_HEADER_LOCAL);

	if ((hdr.ddspf.dwFlags & kDdpfFourCC) && hdr.ddspf.dwFourCC == MakeFourCC('D', 'X', '1', '0'))
	{
		if (bytesRead < 4 + sizeof(DDS_HEADER_LOCAL) + sizeof(DDS_HEADER_DXT10_LOCAL))
			return false;
		DDS_HEADER_DXT10_LOCAL dxt10{};
		std::memcpy(&dxt10, hdrBuf + 4 + sizeof(DDS_HEADER_LOCAL), sizeof(DDS_HEADER_DXT10_LOCAL));
		if (dxt10.resourceDimension != kResourceDimensionTexture2D || dxt10.arraySize != 1 || (dxt10.miscFlag & kResourceMiscTextureCube))
			return false;
		fmt = DXGI_FORMAT(dxt10.dxgiFormat);
		dataOffset += sizeof(DDS_HEADER_DXT10_LOCAL);
	}
	else
	{
		fmt = LegacyPfToDxgi(hdr.ddspf);
	}

	bool isBC = false;
	u32 bpb = 0;
	if (!GetFormatMetrics(fmt, isBC, bpb))
		return false;

	// block-compressed: 4-aligned top size
	if (isBC && ((hdr.dwWidth & 3u) != 0 || (hdr.dwHeight & 3u) != 0))
		return false;

	SDdsInfo info{};
	info.width = hdr.dwWidth;
	info.height = hdr.dwHeight;
	info.mipCount = hdr.dwMipMapCount;
	info.format = fmt;
	info.dataOffset = dataOffset;
	info.fileSize = fileSize;

	u64 cursor = dataOffset;
	for (u32 m = 0; m < info.mipCount; ++m)
	{
		const u32 mw = std::max(1u, info.width >> m);
		const u32 mh = std::max(1u, info.height >> m);
		u32 rowPitch = 0;
		u32 slicePitch = 0;
		if (isBC)
		{
			const u32 bx = std::max(1u, (mw + 3u) / 4u);
			const u32 by = std::max(1u, (mh + 3u) / 4u);
			rowPitch = bx * bpb;
			slicePitch = rowPitch * by;
		}
		else
		{
			rowPitch = mw * bpb;
			slicePitch = rowPitch * mh;
		}

		info.mips[m].width = mw;
		info.mips[m].height = mh;
		info.mips[m].rowPitch = rowPitch;
		info.mips[m].slicePitch = slicePitch;
		info.mips[m].fileOffset = cursor;
		cursor += slicePitch;
	}

	// the file must hold the whole declared chain
	if (cursor > fileSize)
		return false;

	outInfo = info;
	return true;
}

// Mips firstMip..last into a new immutable texture. The initial data points into the (mapped) file: the Vulkan layer
// packs it into its upload heap and records the copy under its upload lock, so this runs on the worker thread.
bool CTextureStreamer::ReadMipsAndCreate(LPCSTR resolvedPath, const SDdsInfo& info, u32 firstMip, ID3D11Texture2D*& outTex, u32& outBytes)
{
	outTex = nullptr;
	outBytes = 0;

	if (!HW.pDevice || firstMip >= info.mipCount)
		return false;

	const u32 subMipCount = info.mipCount - firstMip;
	const u64 sliceStart = info.mips[firstMip].fileOffset;
	const u64 sliceEnd = info.mips[info.mipCount - 1].fileOffset + info.mips[info.mipCount - 1].slicePitch;
	if (sliceEnd <= sliceStart || sliceEnd > info.fileSize)
		return false;
	const u64 totalBytes64 = sliceEnd - sliceStart;
	if (totalBytes64 > 128ull * 1024ull * 1024ull)
		return false;

	IReader* S = FS.r_open(resolvedPath);
	if (!S)
		return false;
	if (u64(S->length()) < sliceEnd)
	{
		FS.r_close(S);
		return false;
	}
	const u8* base = static_cast<const u8*>(S->pointer());

	D3D11_SUBRESOURCE_DATA initData[16]{};
	for (u32 i = 0; i < subMipCount; ++i)
	{
		const SMipLayout& ml = info.mips[firstMip + i];
		initData[i].pSysMem = base + ml.fileOffset;
		initData[i].SysMemPitch = ml.rowPitch;
		initData[i].SysMemSlicePitch = ml.slicePitch;
	}

	D3D11_TEXTURE2D_DESC td{};
	td.Width = info.mips[firstMip].width;
	td.Height = info.mips[firstMip].height;
	td.MipLevels = subMipCount;
	td.ArraySize = 1;
	td.Format = info.format;
	td.SampleDesc.Count = 1;
	td.SampleDesc.Quality = 0;
	td.Usage = D3D11_USAGE_IMMUTABLE;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	td.CPUAccessFlags = 0;
	td.MiscFlags = 0;

	ID3D11Texture2D* tex2d = nullptr;
	const HRESULT hr = HW.pDevice->CreateTexture2D(&td, initData, &tex2d);
	FS.r_close(S);
	if (FAILED(hr) || !tex2d)
		return false;

	outTex = tex2d;
	outBytes = u32(totalBytes64);
	return true;
}

ID3DShaderResourceView* CTextureStreamer::CreateView(ID3D11Texture2D* tex, DXGI_FORMAT format, u32 mostDetailedMip)
{
	if (!tex)
		return nullptr;
	D3D11_SHADER_RESOURCE_VIEW_DESC d{};
	d.Format = format;
	d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	d.Texture2D.MostDetailedMip = mostDetailedMip;
	d.Texture2D.MipLevels = UINT(-1);
	ID3DShaderResourceView* srv = nullptr;
	if (FAILED(HW.pDevice->CreateShaderResourceView(tex, &d, &srv)))
		return nullptr;
	return srv;
}

bool CTextureStreamer::TryLoadTexture(CTexture* tex, LPCSTR rawName, ID3DBaseTexture*& outSurf, ID3DShaderResourceView*& outSrv,
	u32& outMemBytes, u32& outWidth, u32& outHeight)
{
	if (!Enabled() || !tex || !rawName || !rawName[0] || tex->bNoEvict || tex->flags.bUser)
		return false;

	string_path lowerName;
	xr_strcpy(lowerName, rawName);
	fix_texture_name(lowerName);
	xr_strlwr(lowerName);

	int priorityBoost = 0;
	if (!IsStreamableName(lowerName, priorityBoost))
		return false;

	string_path resolvedPath{};
	if (!ResolveDdsPath(rawName, resolvedPath))
		return false;

	SDdsInfo info{};
	if (!ParseDdsHeader(resolvedPath, info))
		return false;

	string_path lodPath;
	xr_strcpy(lodPath, resolvedPath);
	xr_strlwr(lodPath);
	const u32 minAllowedMip = u32(clampr(get_texture_load_lod(lodPath), 0, int(info.mipCount) - 1));

	u32 tailMip = minAllowedMip;
	while (tailMip + 1 < info.mipCount && std::max(info.mips[tailMip].width, info.mips[tailMip].height) > TailRes())
		++tailMip;

	// at least one mip above the tail, or there is nothing to stream
	if (tailMip <= minAllowedMip)
		return false;

	ID3D11Texture2D* tailTex = nullptr;
	u32 tailBytes = 0;
	if (!ReadMipsAndCreate(resolvedPath, info, tailMip, tailTex, tailBytes))
		return false;
	ID3DShaderResourceView* tailSrv = CreateView(tailTex, info.format, 0);
	if (!tailSrv)
	{
		_RELEASE(tailTex);
		return false;
	}

	EnsureWorkerStarted();

	SStreamEntry* entry = xr_new<SStreamEntry>();
	entry->tex = tex;
	entry->resolvedPath = resolvedPath;
	entry->dds = info;
	entry->minAllowedMip = minAllowedMip;
	entry->tailMip = tailMip;
	entry->currentMip = tailMip;
	entry->viewMip = tailMip;
	entry->tailBytes = tailBytes;
	entry->tailTex = tailTex;
	entry->tailSrv = tailSrv;
	entry->tailTex->AddRef(); // the entry's references; the ones created above go to the CTexture
	entry->tailSrv->AddRef();
	entry->priorityBoost = priorityBoost;

	{
		std::lock_guard<std::mutex> lock(m_mutex);
		auto it = m_entries.find(tex);
		if (it != m_entries.end() && it->second)
			RemoveEntryLocked(it->second);
		entry->generation = m_nextGeneration++;
		entry->listIdx = u32(m_entryList.size());
		m_entryList.push_back(entry);
		m_entries[tex] = entry;
		m_totalTailBytes += tailBytes;
		m_hasEntries.store(true, std::memory_order_relaxed);
	}

	outSurf = tailTex;
	outSrv = tailSrv;
	outMemBytes = tailBytes;
	outWidth = info.mips[minAllowedMip].width;
	outHeight = info.mips[minAllowedMip].height;
	return true;
}

void CTextureStreamer::UnregisterTexture(CTexture* tex)
{
	if (!tex)
		return;
	std::lock_guard<std::mutex> lock(m_mutex);
	auto it = m_entries.find(tex);
	if (it != m_entries.end() && it->second)
		RemoveEntryLocked(it->second);
}

// NG pins such a texture at top priority; here the consumer may copy the surface right away (CopyResource into a
// texture of get_Width x get_Height), so it gets the full chain now and the texture stays resident from then on.
void CTextureStreamer::MakeResident(CTexture* tex)
{
	if (!tex)
		return;

	xr_string path;
	SDdsInfo dds{};
	u32 mip = 0;
	u64 generation = 0;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		auto it = m_entries.find(tex);
		if (it == m_entries.end() || !it->second)
			return;
		SStreamEntry* e = it->second;
		path = e->resolvedPath;
		dds = e->dds;
		mip = e->minAllowedMip;
		generation = e->generation;
	}

	ID3D11Texture2D* full = nullptr;
	u32 bytes = 0;
	ID3DShaderResourceView* srv = nullptr;
	if (ReadMipsAndCreate(path.c_str(), dds, mip, full, bytes))
		srv = CreateView(full, dds.format, 0);

	std::lock_guard<std::mutex> lock(m_mutex);
	auto it = m_entries.find(tex);
	if (it == m_entries.end() || !it->second || it->second->generation != generation || !srv)
	{
		_RELEASE(srv);
		_RELEASE(full);
		if (it != m_entries.end() && it->second && !srv)
		{
			it->second->pinned = true; // could not read it now: promote first and never demote
			it->second->priorityBoost = std::max(it->second->priorityBoost, 20000);
		}
		return;
	}

	// the CTexture's current surface/view may still be cached by pointer in the SRV state cache: keep them alive
	// until the next Update, which resets the cache
	SStreamEntry* e = it->second;
	ID3DBaseTexture* curSurf = e->currentMip < e->tailMip ? static_cast<ID3DBaseTexture*>(e->hiTex) : e->tailTex;
	ID3DShaderResourceView* curSrv = e->currentMip < e->tailMip ? e->hiSrv : e->tailSrv;
	if (curSurf)
	{
		curSurf->AddRef();
		m_deferredSurfaces.push_back(curSurf);
	}
	if (curSrv)
	{
		curSrv->AddRef();
		m_deferredViews.push_back(curSrv);
	}
	RemoveEntryLocked(e);
	tex->SwapStreamedSurface(full, srv, bytes, false); // hands over the creation references
	m_swappedOffUpdate = true;
}

void CTextureStreamer::WorkerLoop()
{
	thread_name("X-Ray Texture Streamer IO");

	for (;;)
	{
		SPromoteRequest req{};
		{
			std::unique_lock<std::mutex> qlock(m_queueMutex);
			m_queueCv.wait(qlock, [this]() { return m_workerStop.load(std::memory_order_acquire) || !m_pendingJobs.empty(); });
			if (m_workerStop.load(std::memory_order_acquire))
				break;
			req = std::move(m_pendingJobs.front());
			m_pendingJobs.pop_front();
		}

		SPromoteResult res{};
		res.tex = req.tex;
		res.generation = req.generation;
		res.targetMip = req.targetMip;

		// unloaded while queued: no IO
		bool stillAlive = false;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			auto it = m_entries.find(req.tex);
			stillAlive = it != m_entries.end() && it->second && it->second->generation == req.generation;
		}

		if (stillAlive)
			res.ok = ReadMipsAndCreate(req.resolvedPath.c_str(), req.dds, req.targetMip, res.newTex, res.bytes);

		std::lock_guard<std::mutex> qlock(m_queueMutex);
		m_completedJobs.push_back(res);
	}
}

void CTextureStreamer::NotifyCameraTeleport(u32 curFrame)
{
	if (!Active())
		return;
	m_teleportCleanupUntilFrame = curFrame + 90u;
	m_lastVramPollFrame = 0;
}

void CTextureStreamer::PollVramBudget(u32 curFrame)
{
	if (m_lastVramPollFrame != 0 && FramesSince(curFrame, m_lastVramPollFrame) < 30u && m_vramBudgetBytes > 0)
		return;
	m_lastVramPollFrame = curFrame ? curFrame : 1;

	// Vulkan layer: VMA's heap budget of the device-local heaps (VK_EXT_memory_budget when the driver has it)
	static IDXGIAdapter3* adapter = nullptr;
	static bool noAdapter = false;
	if (!adapter && !noAdapter &&
		(!HW.m_pAdapter || FAILED(HW.m_pAdapter->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter)))))
		noAdapter = true;
	if (adapter)
	{
		DXGI_QUERY_VIDEO_MEMORY_INFO info{};
		if (SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) && info.Budget > 0)
		{
			m_vramBudgetBytes = info.Budget;
			m_vramUsageBytes = info.CurrentUsage;
		}
	}

	constexpr u64 kMB = 1024ull * 1024ull;
	if (!Enabled())
	{
		// switched off in the console: textures that were loaded streamed go to full detail as they are drawn and stay
		m_effectivePoolBudgetBytes = ~0ull / 128ull;
		m_vramEmergency = false;
		return;
	}
	if (BudgetMB() > 0)
	{
		m_effectivePoolBudgetBytes = u64(BudgetMB()) * kMB;
	}
	else if (m_vramBudgetBytes > 0)
	{
		// what is not streamed (render targets, buffers, classic textures in VRAM) stays as it is: the pool gets the
		// rest of the budget less a reserve (16%, at most 640 MB), at most 60% of it and the budget minus 1.25 GB.
		// Free space inside VMA's blocks is not "used": freed textures leave it and the next ones fill it (counted as
		// used, 1-2 GB of it squeezed the pool of a 12 GB card to 88 MB). A quarter of it stays out as fragmentation. With no rest left it shrinks to
		// the resident low mips (+64 MB): a fixed 512 MB floor kept promoting full mips into a full VRAM, and with
		// 4 GB cards and HD texture packs they spilled to system memory instead of streaming down.
		u64 streamedBytes = 0, tailBytes = 0;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			tailBytes = m_totalTailBytes;
			// what landed in system memory takes no room on the card
			streamedBytes = m_totalHiBytes + m_totalTailBytes;
			for (SStreamEntry* e : m_entryList)
			{
				e->outside = e->hiTex && xrvk::outside_vram(e->hiTex);
				if (e->outside)
					streamedBytes -= std::min<u64>(streamedBytes, e->hiBytes);
			}
		}
		const u64 slackBytes = (xrvk::vram_slack() / 4ull) * 3ull;
		const u64 occupiedBytes = streamedBytes + slackBytes;
		const u64 nonStreamedBytes = (m_vramUsageBytes > occupiedBytes) ? (m_vramUsageBytes - occupiedBytes) : 0ull;
		// never more than the placement of textures gives (less one upload in flight), or the rest lands in system memory
		const u64 ceiling = xrvk::vram_texture_ceiling(m_vramBudgetBytes);
		const u64 safeTotalTarget = std::min<u64>(m_vramBudgetBytes - std::min<u64>((m_vramBudgetBytes * 10ull) / 100ull, 640ull * kMB),
			ceiling > 48ull * kMB ? ceiling - 48ull * kMB : 0ull);
		const u64 taken = m_vramUsageBytes > slackBytes ? m_vramUsageBytes - slackBytes : 0ull;
		m_roomBytes = safeTotalTarget > taken ? safeTotalTarget - taken : 0ull;
		const u64 floorBytes = tailBytes + 64ull * kMB;
		const u64 dynamicCap = (safeTotalTarget > nonStreamedBytes) ? (safeTotalTarget - nonStreamedBytes) : floorBytes;
		const u64 sixtyPct = (m_vramBudgetBytes * 60ull) / 100ull;
		const u64 reserve = 1280ull * kMB;
		const u64 headroomBudget = (m_vramBudgetBytes > reserve) ? (m_vramBudgetBytes - reserve) : floorBytes;
		m_effectivePoolBudgetBytes = std::max<u64>(floorBytes, std::min(dynamicCap, std::min(sixtyPct, headroomBudget)));
	}

	m_vramEmergency = m_vramBudgetBytes > 0 &&
		m_vramUsageBytes > m_vramBudgetBytes - std::min<u64>((m_vramBudgetBytes * 12ull) / 100ull, 480ull * kMB);
}

void CTextureStreamer::Update(u32 curFrame)
{
	if (!Active())
		return;

	PROF_EVENT("CTextureStreamer::Update", PROF_CAT(Streaming));

	// release what the previous frame swapped out; an off-Update swap (MakeResident) also needs the cache reset
	bool resetCache = false;
	{
		std::vector<ID3DBaseTexture*> surfaces;
		std::vector<ID3DShaderResourceView*> views;
		{
			std::lock_guard<std::mutex> lock(m_mutex);
			surfaces.swap(m_deferredSurfaces);
			views.swap(m_deferredViews);
			resetCache = m_swappedOffUpdate;
			m_swappedOffUpdate = false;
		}
		if (resetCache)
			SRVSManager.ResetDeviceState();
		for (ID3DShaderResourceView* v : views)
			_RELEASE(v);
		for (ID3DBaseTexture* t : surfaces)
			_RELEASE(t);
	}

	PollVramBudget(curFrame);

	const u64 uploadBudgetBytes = u64(UploadMB()) * 1024ull * 1024ull;
	u64 committedBytesThisFrame = 0;
	u32 swappedCount = 0;

	// 1. finished promotions, capped by bytes per frame (always at least one so big textures never starve)
	std::vector<SPromoteResult> results;
	{
		std::lock_guard<std::mutex> qlock(m_queueMutex);
		while (!m_completedJobs.empty())
		{
			const SPromoteResult& res = m_completedJobs.front();
			if (swappedCount > 0 && (committedBytesThisFrame + res.bytes) > uploadBudgetBytes)
				break;
			results.push_back(res);
			m_completedJobs.pop_front();
			if (m_inFlightCount > 0)
				--m_inFlightCount;
			if (results.back().ok)
			{
				committedBytesThisFrame += results.back().bytes;
				++swappedCount;
			}
		}
	}

	u32 actualSwaps = 0;
	const bool doFullScan = m_vramEmergency || FramesSince(curFrame, m_lastScanFrame) >= 4u;
	if (!results.empty() || !m_rampingEntries.empty() || doFullScan)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		for (auto& res : results)
		{
			auto it = m_entries.find(res.tex);
			if (it == m_entries.end() || !it->second || it->second->generation != res.generation)
			{
				_RELEASE(res.newTex);
				continue;
			}

			SStreamEntry* e = it->second;
			e->inFlight = false;

			// failed, outdated, or the CTexture is being (re)loaded right now: drop it (a later scan asks again)
			const bool moved = res.newTex && e->outside && res.targetMip == e->currentMip; // the same detail, now on the card
			if (!res.ok || !res.newTex || (res.targetMip >= e->currentMip && !moved) || e->tex->flags.bLoading)
			{
				_RELEASE(res.newTex);
				continue;
			}

			// the new view starts at the detail shown now and ramps down from there
			const u32 startView = std::max(res.targetMip, std::min(e->viewMip, e->dds.mipCount - 1));
			ID3DShaderResourceView* srv = CreateView(res.newTex, e->dds.format, startView - res.targetMip);
			if (!srv)
			{
				_RELEASE(res.newTex);
				continue;
			}

			m_totalHiBytes = (m_totalHiBytes >= e->hiBytes) ? (m_totalHiBytes - e->hiBytes) : 0;
			if (e->hiSrv) { m_deferredViews.push_back(e->hiSrv); e->hiSrv = nullptr; }
			if (e->hiTex) { m_deferredSurfaces.push_back(e->hiTex); e->hiTex = nullptr; }

			e->hiTex = res.newTex;
			e->hiSrv = srv;
			e->hiBytes = res.bytes;
			e->outside = false; // the next look at the budget tells
			e->currentMip = res.targetMip;
			e->viewMip = startView;
			e->lastPromotedFrame = curFrame;
			e->lastRampFrame = curFrame;
			m_totalHiBytes += e->hiBytes;
			++m_totalPromotions;
			if (e->viewMip > e->currentMip && !e->ramping)
			{
				e->ramping = true;
				m_rampingEntries.push_back(e);
			}

			e->hiTex->AddRef(); // the CTexture's references
			e->hiSrv->AddRef();
			e->tex->SwapStreamedSurface(e->hiTex, e->hiSrv, e->hiBytes, true);
			++actualSwaps;
		}

		// 2a. one mip finer every kRampStepFrames for the textures that were just promoted
		u32 rampViews = 0;
		for (size_t i = 0; i < m_rampingEntries.size();)
		{
			SStreamEntry* e = m_rampingEntries[i];
			if (!e->hiTex || e->viewMip <= e->currentMip)
			{
				e->ramping = false;
				m_rampingEntries[i] = m_rampingEntries.back();
				m_rampingEntries.pop_back();
				continue;
			}
			if (rampViews >= kMaxRampViewsPerFrame || FramesSince(curFrame, e->lastRampFrame) < kRampStepFrames)
			{
				++i;
				continue;
			}
			ID3DShaderResourceView* srv = CreateView(e->hiTex, e->dds.format, e->viewMip - 1 - e->currentMip);
			++rampViews;
			if (!srv)
			{
				// keep the current view; the texture just stays one step coarser until demoted or promoted again
				e->ramping = false;
				m_rampingEntries[i] = m_rampingEntries.back();
				m_rampingEntries.pop_back();
				continue;
			}
			if (e->hiSrv)
				m_deferredViews.push_back(e->hiSrv);
			e->hiSrv = srv;
			--e->viewMip;
			e->lastRampFrame = curFrame;
			srv->AddRef(); // the CTexture's reference
			e->tex->SwapStreamedView(srv);
			++actualSwaps;
			++i;
		}

		// 2b. promotion and demotion candidates (every 4 frames, or after swaps)
		if (doFullScan || actualSwaps > 0)
		{
			m_lastScanFrame = curFrame;

			struct SCandidate
			{
				SStreamEntry* entry;
				int score;
				u32 age;
			};
			static xr_vector<SCandidate> promoCandidates;
			static xr_vector<SCandidate> demoCandidates;
			promoCandidates.clear();
			demoCandidates.clear();

			const bool teleportTrim = m_teleportCleanupUntilFrame > 0 && curFrame <= m_teleportCleanupUntilFrame &&
				m_vramBudgetBytes > 0 && m_vramUsageBytes > (m_vramBudgetBytes * 75ull) / 100ull;
			const u64 poolBytes = m_totalHiBytes + m_totalTailBytes;
			const bool overBudget = poolBytes > m_effectivePoolBudgetBytes || m_vramEmergency;
			const bool softTrim = poolBytes > ((m_effectivePoolBudgetBytes * 85ull) / 100ull) || teleportTrim;
			const bool checkDemo = overBudget || softTrim;
			const u32 minStaleFrames = m_vramEmergency ? 45u : (teleportTrim ? 24u : (overBudget ? 120u : 1800u));
			const u32 minPromoAge = teleportTrim ? 30u : 90u;

			u64 room = m_roomBytes;
			for (SStreamEntry* e : m_entryList)
			{
				if (!e->tex || e->tex->flags.bLoading)
					continue;

				e->lastUsedFrame = e->tex->dwLastUsedFrame;
				const u32 age = e->lastUsedFrame ? FramesSince(curFrame, e->lastUsedFrame) : 0x7FFFFFFFu;

				// promotion: bound recently (or pinned) and below its full resolution
				if (!e->inFlight && e->currentMip > e->minAllowedMip && (e->pinned || age <= 24u))
				{
					const int score = e->priorityBoost + (24 - int(std::min(age, 24u))) * 32 + int(e->currentMip - e->minAllowedMip) * 16;
					promoCandidates.push_back({e, score, age});
				}

				// whole but in system memory: a second reading brings it onto the card once there is room
				else if (!e->inFlight && e->outside && age <= 24u && room > u64(e->hiBytes) + 32ull * 1024ull * 1024ull)
				{
					room -= e->hiBytes;
					promoCandidates.push_back({e, e->priorityBoost, age});
				}

				// demotion: promoted, not pinned, not bound for a while
				if (checkDemo && !e->inFlight && !e->pinned && e->hiTex && e->currentMip < e->tailMip &&
					age >= minStaleFrames && FramesSince(curFrame, e->lastPromotedFrame) >= minPromoAge)
				{
					demoCandidates.push_back({e, 0, age});
				}
			}

			// 3. least recently used back to the resident tail, no IO
			if (!demoCandidates.empty())
			{
				std::sort(demoCandidates.begin(), demoCandidates.end(), [](const SCandidate& a, const SCandidate& b) { return a.age > b.age; });

				u32 demotedThisFrame = 0;
				const u32 maxDemotesPerFrame = m_vramEmergency ? 32u : (teleportTrim ? 24u : 8u);
				const u64 targetPoolBytes = (m_effectivePoolBudgetBytes * 85ull) / 100ull;

				for (const auto& c : demoCandidates)
				{
					if (demotedThisFrame >= maxDemotesPerFrame)
						break;
					if (!m_vramEmergency && !teleportTrim && (m_totalHiBytes + m_totalTailBytes) <= targetPoolBytes)
						break;

					SStreamEntry* e = c.entry;
					if (!e->tailTex || !e->tailSrv)
						continue;

					m_totalHiBytes = (m_totalHiBytes >= e->hiBytes) ? (m_totalHiBytes - e->hiBytes) : 0;
					if (e->hiSrv) { m_deferredViews.push_back(e->hiSrv); e->hiSrv = nullptr; }
					if (e->hiTex) { m_deferredSurfaces.push_back(e->hiTex); e->hiTex = nullptr; }
					e->hiBytes = 0;
					e->currentMip = e->tailMip;
					e->viewMip = e->tailMip;
					StopRampLocked(e);

					e->tailTex->AddRef(); // the CTexture's references
					e->tailSrv->AddRef();
					e->tex->SwapStreamedSurface(e->tailTex, e->tailSrv, e->tailBytes, true);

					++m_totalDemotions;
					++demotedThisFrame;
					++actualSwaps;
				}
			}

			// 4. the best candidates to the worker
			if (!promoCandidates.empty() && !m_vramEmergency)
			{
				u32 slotsFree = 0;
				{
					std::lock_guard<std::mutex> qlock(m_queueMutex);
					if (m_inFlightCount < kMaxInFlight)
						slotsFree = kMaxInFlight - m_inFlightCount;
				}

				if (slotsFree > 0)
				{
					// over budget only weapons/actors/items/pinned get promoted: sort them first so they take the slots
					const auto better = [overBudget](const SCandidate& a, const SCandidate& b)
					{
						if (overBudget)
						{
							const bool ea = a.entry->pinned || a.entry->priorityBoost >= 4000;
							const bool eb = b.entry->pinned || b.entry->priorityBoost >= 4000;
							if (ea != eb)
								return ea;
						}
						return a.score > b.score;
					};
					const size_t n = std::min<size_t>(slotsFree, promoCandidates.size());
					std::partial_sort(promoCandidates.begin(), promoCandidates.begin() + n, promoCandidates.end(), better);

					bool pushedAny = false;
					{
						std::lock_guard<std::mutex> qlock(m_queueMutex);
						for (size_t i = 0; i < n; ++i)
						{
							SStreamEntry* e = promoCandidates[i].entry;
							if (overBudget && !e->pinned && e->priorityBoost < 4000)
								continue;

							// tight on memory: one level below full first, otherwise the full mip at once
							const u32 targetMip = (overBudget && !e->pinned && (e->minAllowedMip + 1u) < e->tailMip)
								? (e->minAllowedMip + 1u)
								: e->minAllowedMip;
							if (targetMip >= e->currentMip && !(e->outside && targetMip == e->currentMip))
								continue;

							SPromoteRequest req{};
							req.tex = e->tex;
							req.generation = e->generation;
							req.resolvedPath = e->resolvedPath;
							req.dds = e->dds;
							req.targetMip = targetMip;

							e->inFlight = true;
							m_pendingJobs.push_back(std::move(req));
							++m_inFlightCount;
							pushedAny = true;
						}
					}
					if (pushedAny)
						m_queueCv.notify_one();
				}
			}
		}
	}

	// a CTexture's view pointer changed: the SRV state cache must not skip a bind by an old pointer
	if (actualSwaps > 0)
		SRVSManager.ResetDeviceState();

	if (FramesSince(curFrame, m_lastStatsLogFrame) >= kStatsInterval)
	{
		m_lastStatsLogFrame = curFrame;
		LogStats();
	}
}

void CTextureStreamer::LogStats()
{
	u32 tracked = 0, promoted = 0, ramping = 0;
	u64 tailBytes = 0, hiBytes = 0, fullEquivalentBytes = 0;
	u32 pending = 0;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		tracked = u32(m_entryList.size());
		ramping = u32(m_rampingEntries.size());
		tailBytes = m_totalTailBytes;
		hiBytes = m_totalHiBytes;
		for (const SStreamEntry* e : m_entryList)
		{
			if (e->currentMip < e->tailMip)
				++promoted;
			const u64 minStart = e->dds.mips[e->minAllowedMip].fileOffset;
			const u64 end = e->dds.mips[e->dds.mipCount - 1].fileOffset + e->dds.mips[e->dds.mipCount - 1].slicePitch;
			if (end > minStart)
				fullEquivalentBytes += end - minStart;
		}
		std::lock_guard<std::mutex> qlock(m_queueMutex);
		pending = m_inFlightCount;
	}

	const double kMB = 1024.0 * 1024.0;
	const double residentMB = double(tailBytes + hiBytes) / kMB;
	const double fullMB = double(fullEquivalentBytes) / kMB;
	Msg("* [TexStream] resident %.1f MB (tail %.1f + hi %.1f) / pool %.0f MB, VRAM %.0f/%.0f MB, saved %.1f MB | "
		"tracked %u, hi %u, ramping %u | streamed-in %u, evicted %u, pending %u%s",
		residentMB, double(tailBytes) / kMB, double(hiBytes) / kMB, double(m_effectivePoolBudgetBytes) / kMB,
		double(m_vramUsageBytes) / kMB, double(m_vramBudgetBytes) / kMB, fullMB > residentMB ? fullMB - residentMB : 0.0,
		tracked, promoted, ramping, m_totalPromotions, m_totalDemotions, pending, m_vramEmergency ? " [VRAM emergency]" : "");
	static const bool report = EnvInt("XR_VRAM_REPORT", 0, 0, 1) != 0;
	if (report)
		LogTexturesOutsideVram();
}

// XR_VRAM_REPORT=1: where the textures lie, streamed or not, and how much of it the last frames drew
void CTextureStreamer::LogTexturesOutsideVram()
{
	struct SSum { u64 bytes = 0, drawn = 0; u32 count = 0; };
	SSum sums[2][2]; // [streamed][outside]
	struct SItem { LPCSTR name; u64 bytes; bool streamed; };
	xr_vector<SItem> drawnOutside;
	std::unordered_map<const CTexture*, std::pair<ID3D11Resource*, u64>> streamed;
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		for (const SStreamEntry* e : m_entryList)
			streamed[e->tex] = {e->hiTex ? e->hiTex : e->tailTex, e->hiTex ? e->hiBytes : e->tailBytes};
	}
	for (const auto& it : DEV->Textures())
	{
		CTexture* t = it.second;
		if (!t || t->flags.bLoadedAsStaging || t->flags.bLoading || strstr(it.first, "$user$"))
			continue;
		const auto s = streamed.find(t);
		const bool isStreamed = s != streamed.end();
		if (!isStreamed && t->bStreamed)
			continue; // surface_peek would take it out of streaming
		ID3D11Resource* surface = isStreamed ? s->second.first : t->surface_peek();
		if (!surface)
			continue;
		const bool out = xrvk::outside_vram(surface);
		const u64 bytes = isStreamed ? s->second.second : u64(t->flags.MemoryUsage);
		const bool drawn = t->dwLastUsedFrame && RDEVICE.dwFrame - t->dwLastUsedFrame < 30;
		SSum& sum = sums[isStreamed][out];
		sum.bytes += bytes;
		sum.drawn += drawn ? bytes : 0;
		++sum.count;
		if (out && drawn)
			drawnOutside.push_back({it.first, bytes, isStreamed});
	}
	const auto mb = [](u64 b) { return u32(b >> 20); };
	Msg("* [VRAM report] streamed: on the card %u MB (%u), outside %u MB (%u), of it drawn %u MB | others: on the card %u MB (%u), "
		"drawn %u MB, outside %u MB (%u), of it drawn %u MB",
		mb(sums[1][0].bytes), sums[1][0].count, mb(sums[1][1].bytes), sums[1][1].count, mb(sums[1][1].drawn), mb(sums[0][0].bytes),
		sums[0][0].count, mb(sums[0][0].drawn), mb(sums[0][1].bytes), sums[0][1].count, mb(sums[0][1].drawn));
	std::sort(drawnOutside.begin(), drawnOutside.end(), [](const SItem& a, const SItem& b) { return a.bytes > b.bytes; });
	for (size_t i = 0; i < std::min<size_t>(drawnOutside.size(), 12); ++i)
		Msg("*   %s %s %.1f MB", drawnOutside[i].name, drawnOutside[i].streamed ? "streamed" : "whole", drawnOutside[i].bytes / 1048576.0);
}

#endif // USE_DX11
