#pragma once

// The scene shader set (r__shader_set): "mods" reads every shader from $game_shaders$ as before; "realistic"
// first looks a shader or include up in our own library (src/shaders_realistic, built into the engine, or the
// directory XR_SHADER_SET_DIR while developing) and falls back to $game_shaders$ for every name it does not have.
// Paths are relative to $game_shaders$, as the renderer builds them ("r3\\deffer_base_bump.ps").
namespace ShaderSet
{
// chosen by the renderer when it is created; shaders compiled before keep their set until the next create
XRCORE_API void set_active(bool realistic);
XRCORE_API bool active();
// "mods" or "realistic": part of the shader cache path, so the two sets never share compiled shaders
XRCORE_API LPCSTR id();
// our source for this path, or nullptr (also always nullptr while the set is not active); FS.r_close frees it
XRCORE_API IReader* open(LPCSTR rel_path);
XRCORE_API bool has(LPCSTR rel_path);
// "@mods/r3/x.ps" in an #include of our set names the installed mods' file itself (e.g. to wrap it or to keep it
// for MSAA): false when there is no prefix, else `out` = the path after it, '\\'-separated
XRCORE_API bool mods_path(LPCSTR include_name, string_path& out);
// while alive on this thread, open() serves nothing: a shader of ours that failed to compile is compiled again from
// the installed mods' files alone (their includes too, e.g. deffer_base_bump-hq.ps includes deffer_base_bump.ps)
struct XRCORE_API mods_only_scope
{
	mods_only_scope();
	~mods_only_scope();
	mods_only_scope(const mods_only_scope&) = delete;
	mods_only_scope& operator=(const mods_only_scope&) = delete;
};
}
