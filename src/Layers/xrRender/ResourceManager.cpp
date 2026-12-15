
//
//////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#include "xrRender_console.h"
#pragma hdrstop

#pragma warning(disable:4995)
#include <d3dx9.h>
#pragma warning(default:4995)

#include "ResourceManager.h"
#include "HW.h"
#include <chrono>
#include "tss.h"
#include "blenders/Blender.h"
#include "blenders/Blender_Recorder.h"
#include "../../xrCore/_thread_types.h"

//	Already defined in Texture.cpp
void fix_texture_name(LPSTR fn);

/*
void fix_texture_name(LPSTR fn)
{
	LPSTR _ext = strext(fn);
	if(  _ext					&&
	  (0==stricmp(_ext,".tga")	||
		0==stricmp(_ext,".dds")	||
		0==stricmp(_ext,".bmp")	||
		0==stricmp(_ext,".ogm")	) )
		*_ext = 0;
}
*/
//--------------------------------------------------------------------------------------------------------------
template <class T>
BOOL reclaim(xr_vector<T*>& vec, const T* ptr)
{
	typename xr_vector<T*>::iterator it = vec.begin();
	typename xr_vector<T*>::iterator end = vec.end();
	for (; it != end; it++)
		if (*it == ptr)
		{
			vec.erase(it);
			return TRUE;
		}
	return FALSE;
}

//--------------------------------------------------------------------------------------------------------------
IBlender* CResourceManager::_GetBlender(LPCSTR Name)
{
	R_ASSERT(Name && Name[0]);

	LPSTR N = LPSTR(Name);
	map_Blender::iterator I = m_blenders.find(N);
#ifdef _EDITOR
	if (I==m_blenders.end())	return 0;
#else
	//	TODO: DX10: When all shaders are ready switch to common path
#if defined(USE_DX10) || defined(USE_DX11)
	if (I == m_blenders.end())
	{
		Msg("DX10: Shader '%s' not found in library.", Name);
		return 0;
	}
#endif
	if (I == m_blenders.end())
	{
		Debug.fatal(DEBUG_INFO, "Shader '%s' not found in library.", Name);
		return 0;
	}
#endif
	else return I->second;
}

IBlender* CResourceManager::_FindBlender(LPCSTR Name)
{
	if (!(Name && Name[0])) return 0;

	LPSTR N = LPSTR(Name);
	map_Blender::iterator I = m_blenders.find(N);
	if (I == m_blenders.end()) return 0;
	else return I->second;
}

void CResourceManager::ED_UpdateBlender(LPCSTR Name, IBlender* data)
{
	LPSTR N = LPSTR(Name);
	map_Blender::iterator I = m_blenders.find(N);
	if (I != m_blenders.end())
	{
		R_ASSERT(data->getDescription().CLS == I->second->getDescription().CLS);
		xr_delete(I->second);
		I->second = data;
	}
	else
	{
		m_blenders.insert(mk_pair(xr_strdup(Name), data));
	}
}

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////
void CResourceManager::_ParseList(sh_list& dest, LPCSTR names)
{
	if (0 == names || 0 == names[0])
		names = "$null";

	ZeroMemory(&dest, sizeof(dest));
	char* P = (char*)names;
	svector<char, 128> N;

	while (*P)
	{
		if (*P == ',')
		{
			// flush
			N.push_back(0);
			strlwr(N.begin());

			fix_texture_name(N.begin());
			//. andy			if (strext(N.begin())) *strext(N.begin())=0;
			dest.push_back(N.begin());
			N.clear();
		}
		else
		{
			N.push_back(*P);
		}
		P++;
	}
	if (N.size())
	{
		// flush
		N.push_back(0);
		strlwr(N.begin());

		fix_texture_name(N.begin());
		//. andy		if (strext(N.begin())) *strext(N.begin())=0;
		dest.push_back(N.begin());
	}
}

ShaderElement* CResourceManager::_CreateElement(ShaderElement& S)
{
	if (S.passes.empty()) return 0;

	xrCriticalSectionGuard guard(creationGuard);

	// Search equal in shaders array
	for (u32 it = 0; it < v_elements.size(); it++)
		if (S.equal(*(v_elements[it]))) return v_elements[it];

	// Create _new_ entry
	ShaderElement* N = xr_new<ShaderElement>(S);
	//N->_copy(S);
	N->dwFlags |= xr_resource_flagged::RF_REGISTERED;
	v_elements.push_back(N);
	return N;
}

void CResourceManager::_DeleteElement(const ShaderElement* S)
{
	xrCriticalSectionGuard guard(creationGuard);
	if (0 == (S->dwFlags & xr_resource_flagged::RF_REGISTERED)) return;
	if (reclaim(v_elements, S)) return;
	Msg("! ERROR: Failed to find compiled 'shader-element'");
}

Shader* CResourceManager::_cpp_Create(IBlender* B, LPCSTR s_shader, LPCSTR s_textures, LPCSTR s_constants,
                                      LPCSTR s_matrices)
{
	xrCriticalSectionGuard guard(compileGuard);

	CBlender_Compile C;
	Shader S;

	//.
	// if (strstr(s_shader,"transparent"))	__asm int 3;

	// Access to template
	C.BT = B;
	C.bEditor = FALSE;
	C.bDetail = FALSE;

#if defined(USE_DX11)
	C.HudElement = false;
#endif

#ifdef _EDITOR
	if (!C.BT)			{ ELog.Msg(mtError,"Can't find shader '%s'",s_shader); return 0; }
	C.bEditor			= TRUE;
#endif

	// Parse names
	_ParseList(C.L_textures, s_textures);
	_ParseList(C.L_constants, s_constants);
	_ParseList(C.L_matrices, s_matrices);

#if defined(USE_DX11)
	if (::Render->hud_loading && RImplementation.o.ssfx_core)
	{
		C.HudElement = true;
	}
#endif

	// Compile element	(LOD0 - HQ)
	{
		C.iElement = 0;
		C.bDetail = m_textures_description.GetDetailTexture(C.L_textures[0], C.detail_texture, C.detail_scaler);
		//.		C.bDetail			= _GetDetailTexture(*C.L_textures[0],C.detail_texture,C.detail_scaler);
		ShaderElement E;
		C._cpp_Compile(&E);
		S.E[0] = _CreateElement(E);
	}

	// Compile element	(LOD1)
	{
		C.iElement = 1;
		//.		C.bDetail			= _GetDetailTexture(*C.L_textures[0],C.detail_texture,C.detail_scaler);
		C.bDetail = m_textures_description.GetDetailTexture(C.L_textures[0], C.detail_texture, C.detail_scaler);
		ShaderElement E;
		C._cpp_Compile(&E);
		S.E[1] = _CreateElement(E);
	}

	// Compile element
	{
		C.iElement = 2;
		C.bDetail = FALSE;
		ShaderElement E;
		C._cpp_Compile(&E);
		S.E[2] = _CreateElement(E);
	}

	// Compile element
	{
		C.iElement = 3;
		C.bDetail = FALSE;
		ShaderElement E;
		C._cpp_Compile(&E);
		S.E[3] = _CreateElement(E);
	}

	// Compile element
	{
		C.iElement = 4;
		C.bDetail = TRUE; //.$$$ HACK :)
		ShaderElement E;
		C._cpp_Compile(&E);
		S.E[4] = _CreateElement(E);
	}

	// Compile element
	{
		C.iElement = 5;
		C.bDetail = FALSE;
		ShaderElement E;
		C._cpp_Compile(&E);
		S.E[5] = _CreateElement(E);
	}

	// Hacky way to remove from the HUD mask transparent stuff. ( Let's try something better later... )
	if (::Render->hud_loading)
	{
		if (strstr(s_shader, "lens"))
			S.E[0]->passes[0]->ps->hud_disabled = TRUE;
	}

	// Search equal in shaders array, or create _new_ entry (under creationGuard)
	Shader* ResultShader = _CreateShader(&S);
	return ResultShader;
}

Shader* CResourceManager::_cpp_Create(LPCSTR s_shader, LPCSTR s_textures, LPCSTR s_constants, LPCSTR s_matrices)
{
	//#ifndef DEDICATED_SERVER
#ifndef _EDITOR
	if (!g_dedicated_server)
#endif
	{
		//	TODO: DX10: When all shaders are ready switch to common path
#if defined(USE_DX10) || defined(USE_DX11)
		IBlender* pBlender = _GetBlender(s_shader ? s_shader : "null");
		if (!pBlender) return NULL;
		return _cpp_Create(pBlender, s_shader, s_textures, s_constants, s_matrices);
#else	//	USE_DX10
		return _cpp_Create(_GetBlender(s_shader ? s_shader : "null"), s_shader, s_textures, s_constants, s_matrices);
#endif	//	USE_DX10
		//#else
	}
#ifndef _EDITOR
	else
#endif
	{
		return NULL;
	}
	//#endif
}

Shader* CResourceManager::Create(IBlender* B, LPCSTR s_shader, LPCSTR s_textures, LPCSTR s_constants, LPCSTR s_matrices)
{
	//#ifndef DEDICATED_SERVER
#ifndef _EDITOR
	if (!g_dedicated_server)
#endif
	{
		return _cpp_Create(B, s_shader, s_textures, s_constants, s_matrices);
		//#else
	}
#ifndef _EDITOR
	else
#endif
	{
		return NULL;
		//#endif
	}
}

Shader* CResourceManager::Create(LPCSTR s_shader, LPCSTR s_textures, LPCSTR s_constants, LPCSTR s_matrices)
{
	//#ifndef DEDICATED_SERVER
#ifndef _EDITOR
	if (!g_dedicated_server)
#endif
	{
		//	TODO: DX10: When all shaders are ready switch to common path
#if defined(USE_DX10) || defined(USE_DX11)
		if (_lua_HasShader(s_shader))
			return _lua_Create(s_shader, s_textures);
		else
		{
			Shader* pShader = _cpp_Create(s_shader, s_textures, s_constants, s_matrices);
			if (pShader)
				return pShader;
			else
			{
				if (_lua_HasShader("stub_default"))
					return _lua_Create("stub_default", s_textures);
				else
				{
					FATAL("Can't find stub_default.s");
					return 0;
				}
			}
		}
#else	//	USE_DX10
#ifndef _EDITOR
		if (_lua_HasShader(s_shader))
			return _lua_Create(s_shader, s_textures);
		else
#endif
			return _cpp_Create(s_shader, s_textures, s_constants, s_matrices);
#endif	//	USE_DX10
	}
		//#else
#ifndef _EDITOR
	else
#endif
	{
		return NULL;
	}
	//#endif
}

void CResourceManager::Delete(const Shader* S)
{
	if (0 == (S->dwFlags & xr_resource_flagged::RF_REGISTERED))
		return;

	xrCriticalSectionGuard guard(creationGuard);

	if (reclaim(v_shaders, S))
		return;

	Msg("! ERROR: Failed to find complete shader");
}

void CResourceManager::DeferredUpload()
{
	PROF_EVENT("CResourceManager::DeferredUpload", PROF_CAT(Streaming));
	if (!RDEVICE.b_is_Ready) return;

	Msg("CResourceManager::DeferredUpload -> START, size = %d", m_textures.size());

	CTimer timer;
	timer.Start();

	// Snapshot the pointers under creationGuard so this walk doesn't run
	// concurrently with _CreateTexture's insert into the same std::map, then
	// release the lock before running Load() across PPL worker threads (some
	// of which may themselves need creationGuard, e.g. via _CreateTexture).
	xr_vector<CTexture*> textures;
	{
		xrCriticalSectionGuard guard(creationGuard);
		textures.reserve(m_textures.size());
		for (auto& pair : m_textures)
			textures.push_back(pair.second);
	}

	static DWORD this_thread_id = 0;
	this_thread_id = GetCurrentThreadId();
	xr_parallel_foreach(textures.begin(), textures.end(), [](CTexture* texture)
	{
		if (this_thread_id != GetCurrentThreadId()) { PROF_THREAD("X-Ray PPL Thread") }
		texture->Load();
	});

	Msg("texture loading time: %d", timer.GetElapsed_ms());
}

void CResourceManager::DeferredUnload()
{
	if (!RDEVICE.b_is_Ready)
		return;

	xr_vector<CTexture*> textures;
	{
		xrCriticalSectionGuard guard(creationGuard);
		textures.reserve(m_textures.size());
		for (auto& pair : m_textures)
			textures.push_back(pair.second);
	}

	xr_parallel_foreach(textures.begin(), textures.end(), [](CTexture* texture)
	{
		texture->Unload();
	});
}

void CResourceManager::UnloadAllTexturesOnLevelUnload()
{
	if (!RDEVICE.b_is_Ready)
		return;

    xrCriticalSectionGuard guard(creationGuard);

    xr_vector<CTexture*> textures_to_unload;
    textures_to_unload.reserve(m_textures.size());

    for (const auto& pair : m_textures)
    {
        CTexture* texture = pair.second;
        if (!texture)
            continue;

        if (texture->flags.bUser)
            continue;

        // Keep $ textures alive since they are bound to runtime render targets or other important parts
        if (strstr(*texture->cName, "$"))
            continue;

        // Keep UI textures
        LPCSTR name = pair.first;
        if (strncmp(name, "ui\\", 3) == 0 || strncmp(name, "ui/", 3) == 0)
            continue;

        textures_to_unload.push_back(texture);
    }

    for (CTexture* texture : textures_to_unload)
        texture->Unload();
}

#ifdef _EDITOR
void	CResourceManager::ED_UpdateTextures(AStringVec* names)
{
	// 1. Unload
	if (names){
		for (u32 nid=0; nid<names->size(); nid++)
		{
			map_TextureIt I = m_textures.find	((*names)[nid].c_str());
			if (I!=m_textures.end())	I->second->Unload();
		}
	}else{
		for (map_TextureIt t=m_textures.begin(); t!=m_textures.end(); t++)
			t->second->Unload();
	}

	// 2. Load
	// DeferredUpload	();
}
#endif

Shader* CResourceManager::_CreateShader(Shader* InShader)
{
	xrCriticalSectionGuard guard(creationGuard);

	// Search equal in shaders array
	for (Shader* it : v_shaders)
	{
		if (InShader->equal(it))
			return it;
	}

	// Create _new_ entry
	Shader* N = xr_new<Shader>(*InShader);
	//N->_copy(*InShader);
	N->dwFlags |= xr_resource_flagged::RF_REGISTERED;
	v_shaders.push_back(N);

	return N;
}

void CResourceManager::_GetMemoryUsage(u32& m_base, u32& c_base, u32& m_lmaps, u32& c_lmaps)
{
	m_base = c_base = m_lmaps = c_lmaps = 0;

	map_Texture::iterator I = m_textures.begin();
	map_Texture::iterator E = m_textures.end();
	for (; I != E; I++)
	{
		u32 m = I->second->flags.MemoryUsage;
		if (strstr(I->first, "lmap"))
		{
			c_lmaps ++;
			m_lmaps += m;
		}
		else
		{
			c_base ++;
			m_base += m;
		}
	}
}

extern xr_set<shared_str> g_audit_textures_with_surface; // dx10SH_Texture.cpp

// args "full": also every pass that misses a constant some other pass gets (mostly constants of a shared
// header the shader does not read: this backend's reflection marks every cbuffer member as read)
void CResourceManager::ShaderAudit(bool full)
{
	// constants written in any drawn pass: a name the engine never writes anywhere is one it does not provide
	xr_set<shared_str> written;
	for (SPass* P : v_passes)
		if (P->constants && P->constants->drawn)
			for (const ref_constant& C : P->constants->table)
				if (C->written)
					written.insert(C->name);
	// one line per shader pair and finding: the same pair is compiled into many passes
	xr_set<xr_string> lines;
	u32 drawn = 0;
	for (SPass* P : v_passes)
	{
		if (!P->constants || !P->constants->drawn)
			continue;
		++drawn;
		string512 who;
		xr_sprintf(who, "vs '%s' ps '%s'", P->vs ? P->vs->cName.c_str() : "-", P->ps ? P->ps->cName.c_str() : "-");
		for (const ref_constant& C : P->constants->table)
		{
			if (!C->used)
				continue;
			string1024 line;
			line[0] = 0;
			if (C->type == RC_dx10texture)
			{
				const ref_texture* bound = nullptr;
				if (P->T)
					for (const auto& t : *P->T)
						if (t.first == C->samp.index)
							bound = &t.second;
				if (!bound || !*bound)
					xr_sprintf(line, "%s: texture '%s' has no texture bound (reads black)", who, C->name.c_str());
				else if ((*bound)->cName.c_str()[0] == '$' && !(*bound)->surface_peek() &&
					!g_audit_textures_with_surface.count((*bound)->cName))
					xr_sprintf(line, "%s: texture '%s' is render target '%s', which this engine never created (reads black)", who,
						C->name.c_str(), (*bound)->cName.c_str());
			}
			else if (C->type <= RC_uint && !C->written && !written.count(C->name))
				xr_sprintf(line, "%s: constant '%s' is never set by the engine (reads 0)", who, C->name.c_str());
			else if (full && C->type <= RC_uint && !C->written)
				xr_sprintf(line, "%s: constant '%s' was not set in this pass (reads 0; if the shader reads it)", who, C->name.c_str());
			if (line[0])
				lines.insert(line);
		}
	}
	for (const xr_string& l : lines)
		Msg("! [shader audit] %s", l.c_str());
	Msg("* [shader audit] %u of %u passes drawn so far, %u findings", drawn, u32(v_passes.size()), u32(lines.size()));
}

void CResourceManager::_DumpMemoryUsage()
{
	xr_multimap<u32, std::pair<u32, shared_str>> mtex;

	// sort
	{
		map_Texture::iterator I = m_textures.begin();
		map_Texture::iterator E = m_textures.end();
		for (; I != E; I++)
		{
			u32 m = I->second->flags.MemoryUsage;
			shared_str n = I->second->cName;
			mtex.insert(mk_pair(m, mk_pair(I->second->dwReference.load(std::memory_order_relaxed), n)));
		}
	}

	// dump
	{
		xr_multimap<u32, std::pair<u32, shared_str>>::iterator I = mtex.begin();
		xr_multimap<u32, std::pair<u32, shared_str>>::iterator E = mtex.end();
		for (; I != E; I++)
			Msg("* %4.1f : [%4d] %s", float(I->first) / 1024.f, I->second.first, I->second.second.c_str());
	}
}

void CResourceManager::Evict()
{
	//	TODO: DX10: check if we really need this method
#if !defined(USE_DX10) && !defined(USE_DX11)
	CHK_DX(HW.pDevice->EvictManagedResources());
#endif	//	USE_DX10
}

// GAMMA loads every level texture as a staging copy in process memory and uploads it on first use (Apply),
// within 3 ms per frame; until then the texture samples as zero, and the copies hold gigabytes of RAM. While
// the GPU has memory to spare, textures are uploaded ahead of use, up to 1 ms of each frame, oldest first
// in name order: first sight no longer waits or pops in, and the host copies are freed. Uploads stop at 75 %
// of the driver's VRAM budget (r__tex_promote_vram) so the game's own allocations never spill into system memory.
#if defined(USE_DX11) && defined(__linux__)
#include <malloc.h>
// Free system memory in MB (MemAvailable), or -1 when unknown
static long long system_available_mb()
{
	FILE* f = fopen("/proc/meminfo", "r");
	if (!f)
		return -1;
	char line[128];
	long long kb = -1;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "MemAvailable: %lld kB", &kb) == 1)
			break;
	fclose(f);
	return kb < 0 ? -1 : kb / 1024;
}
#endif

extern int ps_r__tex_staging_low_ram_mb;

void CResourceManager::PromoteStagedTextures()
{
#if defined(USE_DX11)
	if (!ps_r__tex_promote || !RDEVICE.b_is_Ready || RDEVICE.dwPrecacheFrame)
		return;
	static IDXGIAdapter3* adapter = nullptr;
	static bool no_adapter = false;
	if (!adapter && !no_adapter && FAILED(HW.m_pAdapter->QueryInterface(__uuidof(IDXGIAdapter3), (void**)&adapter)))
		no_adapter = true;
	if (no_adapter)
		return;
	// VRAM is full, so staged textures stay in system memory (GAMMA on a 4 GB card: 6.4 GB in 2200 of them). When
	// system memory runs low too (below r__tex_staging_low_ram_mb free), drop the copies of the ones not drawn for
	// r__tex_evict_age_frames: a later Apply loads them from disk again (apply_load), as after an eviction.
	auto drop_idle_staged = [this]()
	{
#if defined(__linux__)
		if (!ps_r__tex_staging_low_ram_mb)
			return;
		static u32 last_check = 0;
		const u32 frame = RDEVICE.dwFrame;
		if (frame >= last_check && frame - last_check < 300) // dwFrame starts again at a level load
			return;
		last_check = frame;
		const long long avail = system_available_mb();
		if (avail < 0 || avail >= ps_r__tex_staging_low_ram_mb)
			return;
		const u32 max_age = u32(ps_r__tex_evict_age_frames);
		u64 freed = 0;
		u32 dropped = 0;
		creationGuard.Enter();
		for (auto& it : m_textures)
		{
			CTexture* tex = it.second;
			if (!tex || !tex->flags.bLoadedAsStaging || tex->flags.bLoading || tex->flags.bUser || tex->bNoEvict ||
				!tex->pSurface || frame - tex->dwLastUsedFrame < max_age)
				continue;
			LPCSTR name = it.first;
			if (strstr(name, "$user$") || strstr(name, "$null") || !strncmp(name, "ui\\", 3) || !strncmp(name, "ui/", 3))
				continue;
			freed += tex->flags.MemoryUsage;
			++dropped;
			tex->Unload();
			// enough for now: the next check sees the new free memory
			if (avail + (long long)(freed >> 20) >= ps_r__tex_staging_low_ram_mb + 512)
				break;
		}
		creationGuard.Leave();
		// the copies were malloc'd among other blocks: hand the freed pages back to the system
		if (dropped)
		{
			malloc_trim(0);
			Msg("* textures: system memory low (%lld MB free), dropped %u idle staged textures (%llu MB)", avail,
				dropped, (unsigned long long)(freed >> 20));
		}
#endif
	};
	DXGI_QUERY_VIDEO_MEMORY_INFO local = {};
	if (FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) || !local.Budget)
		return;
	if (local.CurrentUsage * 100 >= local.Budget * UINT64(ps_r__tex_promote_vram))
	{
		drop_idle_staged();
		return;
	}

	static xr_string cursor;
	const auto start = std::chrono::steady_clock::now();
	const auto budget = std::chrono::microseconds(1000);
	creationGuard.Enter();
	map_Texture::iterator I = cursor.empty() ? m_textures.begin() : m_textures.lower_bound(cursor.c_str());
	u32 scanned = 0;
	for (; I != m_textures.end() && scanned < 256; ++I, ++scanned)
	{
		CTexture* tex = I->second;
		if (!tex || !tex->flags.bLoadedAsStaging || tex->flags.bLoading || !tex->pSurface)
			continue;
		tex->ProcessStaging();
		if (std::chrono::steady_clock::now() - start >= budget)
		{
			++I;
			break;
		}
	}
	cursor = I == m_textures.end() ? xr_string() : xr_string(I->first);
	creationGuard.Leave();
#endif // USE_DX11
}

void CResourceManager::EvictStalledTextures() {
#if defined(USE_DX11)
  if (!ps_r__tex_evict_enabled)
    return;
#ifdef DEBUG
  Msg("* [TexEvict] pass called, frame=%u", RDEVICE.dwFrame);
#endif // DEBUG
  if (!RDEVICE.b_is_Ready)
    return;

  u32 cur_frame = RDEVICE.dwFrame;
  u32 max_age   = (u32)ps_r__tex_evict_age_frames;
#ifdef DEBUG
  u32 evicted      = 0;
  u32 evicted_kb   = 0;
  u32 skip_user    = 0;
  u32 skip_name    = 0;
  u32 skip_unloaded = 0;
  u32 skip_refs    = 0;
  u32 skip_recent  = 0;
#endif // DEBUG

  static xr_string s_evict_cursor;
  const u32 batch_size = (u32)ps_r__tex_evict_batch_size;

  creationGuard.Enter();

  map_Texture::iterator I;
  if (s_evict_cursor.empty()) {
    I = m_textures.begin();
  } else {
    I = m_textures.lower_bound(s_evict_cursor.c_str());
    if (I == m_textures.end())
      I = m_textures.begin();
  }

  u32 scanned = 0;
  for (; I != m_textures.end() && scanned < batch_size; ++I, ++scanned) {
    CTexture *tex = I->second;
    if (tex->flags.bUser || tex->bNoEvict) {
#ifdef DEBUG
      skip_user++;
#endif // DEBUG
      continue;
    }
    if (tex->cName.size() && strstr(tex->cName.c_str(), "$user$")) {
#ifdef DEBUG
      skip_user++;
#endif // DEBUG
      continue;
    }
    if (tex->cName.size() && strstr(tex->cName.c_str(), "$null")) {
#ifdef DEBUG
      skip_user++;
#endif // DEBUG
      continue;
    }
    if (!tex->flags.bLoaded) {
#ifdef DEBUG
      skip_unloaded++;
#endif // DEBUG
      continue;
    }
    // UI textures — PDA, inventory icons, etc. — must never be evicted
    LPCSTR name = I->first;
    if (strncmp(name, "ui\\", 3) == 0 || strncmp(name, "ui/", 3) == 0) {
#ifdef DEBUG
      skip_name++;
#endif // DEBUG
      continue;
    }
    if (tex->dwReference.load(std::memory_order_relaxed) > 1) {
#ifdef DEBUG
      u32 refs = tex->dwReference.load(std::memory_order_relaxed);
      if (refs > 2)
        Msg("* [TexEvict] stuck: [%4d] %s", refs, tex->cName.c_str());
      skip_refs++;
#endif // DEBUG
      continue;
    }
    if (cur_frame - tex->dwLastUsedFrame < max_age) {
#ifdef DEBUG
      skip_recent++;
#endif // DEBUG
      continue;
    }

#ifdef DEBUG
    evicted_kb += tex->flags.MemoryUsage / 1024;
#endif // DEBUG
    tex->Unload();
#ifdef DEBUG
    evicted++;
#endif // DEBUG
  }

  s_evict_cursor = (I != m_textures.end()) ? xr_string(I->first) : xr_string();

  creationGuard.Leave();

#ifdef DEBUG
  Msg("* [TexEvict] frame=%u total=%u scanned=%u evicted=%u skip_user=%u "
      "skip_name=%u skip_unloaded=%u skip_refs=%u skip_recent=%u freed_kb=%u",
      cur_frame, (u32)m_textures.size(), scanned, evicted, skip_user, skip_name,
      skip_unloaded, skip_refs, skip_recent, evicted_kb);
#endif // DEBUG
#endif
}


/*
BOOL	CResourceManager::_GetDetailTexture(LPCSTR Name,LPCSTR& T, R_constant_setup* &CS)
{
	LPSTR N = LPSTR(Name);
	map_TD::iterator I = m_td.find	(N);
	if (I!=m_td.end())
	{
		T	= I->second.T;
		CS	= I->second.cs;
		return TRUE;
	} else {
		return FALSE;
	}
}*/
