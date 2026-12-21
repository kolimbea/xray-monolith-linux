#include "stdafx.h"
#include "ShaderSet.h"
#include "FS_internal.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>

// built from src/shaders_realistic by cmake/embed_shaders.cmake (empty until the set owns a shader)
struct ShaderSetEmbedded
{
	const char* path; // lower case, '\\' separated, relative to $game_shaders$
	const unsigned char* data;
	unsigned size;
};
#ifdef XR_SHADER_SET_EMBEDDED
extern const ShaderSetEmbedded g_shader_set_embedded[];
extern const unsigned g_shader_set_embedded_count;
#else
// builds without the cmake step (xrCore.vcxproj): no built-in files, XR_SHADER_SET_DIR still works
static const ShaderSetEmbedded g_shader_set_embedded[] = {{nullptr, nullptr, 0u}};
static const unsigned g_shader_set_embedded_count = 0;
#endif

namespace
{
bool g_realistic = false;

void normalize(LPCSTR in, string_path& out)
{
	xr_strcpy(out, in);
	for (char* c = out; *c; ++c)
		*c = (*c == '/') ? '\\' : char(tolower(*c));
}

// XR_SHADER_SET_DIR: a copy of src/shaders_realistic to iterate without rebuilding the engine
IReader* open_dev(LPCSTR rel)
{
	const char* dir = getenv("XR_SHADER_SET_DIR");
	if (!dir || !*dir)
		return nullptr;
	string_path path;
	xr_strcpy(path, dir);
	xr_strcat(path, "/");
	xr_strcat(path, rel);
	for (char* c = path; *c; ++c)
		if (*c == '\\')
			*c = '/';
	FILE* f = fopen(path, "rb");
	if (!f)
		return nullptr;
	fseek(f, 0, SEEK_END);
	const long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	if (size < 0)
	{
		fclose(f);
		return nullptr;
	}
	void* data = xr_malloc(size_t(size) + 1);
	const size_t got = fread(data, 1, size_t(size), f);
	fclose(f);
	if (got != size_t(size))
	{
		xr_free(data);
		Msg("! [SHADER-SET] %s: short read", path);
		return nullptr;
	}
	return xr_new<CTempReader>(data, int(size), 0);
}

// one line per served file, so a log shows what the set replaced; shaders compile on several threads
void note_served(LPCSTR rel, bool dev)
{
	static std::mutex lock;
	static std::set<std::string> seen;
	std::lock_guard<std::mutex> guard(lock);
	if (seen.insert(rel).second)
		Msg("* [SHADER-SET] %s from %s", rel, dev ? "XR_SHADER_SET_DIR" : "the engine");
}

const ShaderSetEmbedded* find_embedded(LPCSTR rel)
{
	for (unsigned i = 0; i < g_shader_set_embedded_count; ++i)
		if (!xr_strcmp(g_shader_set_embedded[i].path, rel))
			return &g_shader_set_embedded[i];
	return nullptr;
}
}

namespace ShaderSet
{
void set_active(bool realistic)
{
	if (realistic != g_realistic)
		Msg("* [SHADER-SET] %s (%u built-in files%s)", realistic ? "realistic" : "mods", g_shader_set_embedded_count,
		    getenv("XR_SHADER_SET_DIR") ? ", XR_SHADER_SET_DIR first" : "");
	g_realistic = realistic;
}

bool active() { return g_realistic; }

LPCSTR id() { return g_realistic ? "realistic" : "mods"; }

static thread_local int t_mods_only = 0;
mods_only_scope::mods_only_scope() { ++t_mods_only; }
mods_only_scope::~mods_only_scope() { --t_mods_only; }

IReader* open(LPCSTR rel_path)
{
	if (!g_realistic || !rel_path || t_mods_only)
		return nullptr;
	string_path rel;
	normalize(rel_path, rel);
	if (IReader* r = open_dev(rel))
	{
		note_served(rel, true);
		return r;
	}
	if (const ShaderSetEmbedded* e = find_embedded(rel))
	{
		note_served(rel, false);
		return xr_new<IReader>((void*)e->data, int(e->size));
	}
	return nullptr;
}

bool mods_path(LPCSTR include_name, string_path& out)
{
	if (!include_name || strncmp(include_name, "@mods", 5) || (include_name[5] != '/' && include_name[5] != '\\'))
		return false;
	xr_strcpy(out, include_name + 6);
	for (char* c = out; *c; ++c)
		if (*c == '/')
			*c = '\\';
	return true;
}

bool has(LPCSTR rel_path)
{
	IReader* r = open(rel_path);
	if (!r)
		return false;
	FS.r_close(r);
	return true;
}
}
