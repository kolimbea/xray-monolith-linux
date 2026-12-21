# X-Ray Native Realistic shader set

Shaders here replace the files of the same path under `$game_shaders$` when `r__shader_set realistic` is on;
every other shader still comes from the installed mods. Layout mirrors `gamedata/shaders` (`r3/<name>.ps`).
Built into the engine by `cmake/embed_shaders.cmake`; `XR_SHADER_SET_DIR=<dir>` reads a copy of this directory
first, for iterating without a rebuild. Every file is our own work from published techniques: its header names
the sources. Never copy code from shader mods (see docs/prompts/realistic-graphics-full.md).
