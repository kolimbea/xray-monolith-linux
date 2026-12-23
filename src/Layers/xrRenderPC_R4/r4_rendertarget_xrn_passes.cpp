#include "stdafx.h"
#include "../xrRender/dxEnvironmentRender.h"
#include "../xrRender/blenders/Blender.h"
#include "../../xrEngine/Environment.h"
#include "../../xrEngine/IGame_Persistent.h"
#include "../../xrCore/ShaderSet.h"
#include "../../xrEngine/IGame_Level.h"
#include "../../xrCDB/xr_area.h"
#include "../../xrEngine/xrn_breath.h"
#include "../../xrEngine/IGame_Level.h"
#include "../xrRender/vrs_scope.h"
#include "../xrRenderVK/vkCore.h"

// Passes of the realistic shader set. Nothing here exists or runs with the mods' shaders. The targets live while the
// renderer does (xrn_passes_release).
//  - reflected light: src/shaders_realistic/r3/xrn_bounce.h
//  - light scattered by the air: src/shaders_realistic/r3/xrn_air.h
int ps_r__realistic_bounce = 1;
int ps_r__realistic_rain = 1; // rain farther than the drops around the player
int ps_r__realistic_air = 1;
int ps_r__realistic_water = 1;
// 1: weak cards: no reflected light, no scattered light, no contact shadows, plain relief; 2: reflected and scattered
// light, contact shadows of the sun only, relief near the eye; 3: everything
int ps_r__realistic_quality = 3;
// milliseconds of the graphics card for a frame the passes try to stay under, 0: always at full strength. Above it the
// rays get fewer, down to four in ten; nothing is switched off, so nothing jumps
float ps_r__realistic_budget = 0.f;
float g_xrn_load = 1.f;
u32 g_xrn_msaa = 0; // samples a pixel of the scene has with our shaders, 0: MSAA off (r4.cpp)

extern int g_game_day_of_year; // xrEngine/Environment.cpp
extern float g_game_moon_age;
extern Fvector4 g_xrn_flash; // xrEngine/thunderbolt.cpp
extern Fvector4 ps_ssfx_ssr_2;
float xrn_daylight(); // xrRender/Blender_Recorder_StandartBinding.cpp

void xrn_noise_texture(); // r4_rendertarget_xrn_probes.cpp
void xrn_probes_release();
void xrn_steps_release(); // r4_rendertarget_xrn_steps.cpp
void xrn_sky_release(); // r4_rendertarget_xrn_sky.cpp

namespace
{
const char* const rt_light = "$user$xrn_bounce_light";
const char* const rt_surface = "$user$xrn_bounce_surface";
const char* const rt_now = "$user$xrn_bounce";
const char* const rt_temp = "$user$xrn_bounce_temp";
const char* const rt_history = "$user$xrn_bounce_history";
const char* const rt_glow = "$user$xrn_glow";
// the air as a grid of cells, slices side by side (xrn_air.h)
constexpr u32 vol_w = 160, vol_h = 90, vol_slices = 48, vol_row = 8;
const char* const rt_air_raw = "$user$xrn_volume_raw";
const char* const rt_air_steady = "$user$xrn_volume_steady";
const char* const rt_volume = "$user$xrn_volume";
const char* const rt_air = "$user$xrn_air";
// the same for the light of the lamps, in colour
const char* const rt_lamps_raw = "$user$xrn_lamps_raw";
const char* const rt_lamps_steady = "$user$xrn_lamps_steady";
const char* const rt_lamps_history = "$user$xrn_lamps_history";
const char* const rt_lamps_volume = "$user$xrn_lamps_volume";
const char* const rt_lamps = "$user$xrn_lamps";
const char* const rt_air_history = "$user$xrn_volume_history";
const char* const tex_mist = "$user$xrn_mist";
const char* const tex_probes = "$user$xrn_probes";
const char* const tex_noise = "$user$xrn_noise";
const char* const rt_ao = "$user$xrn_ao";
const char* const rt_ao_temp = "$user$xrn_ao_temp";
const char* const rt_ao_history = "$user$xrn_ao_history";
const char* const rt_tiles = "$user$xrn_tiles";
const char* const rt_tiles_fine = "$user$xrn_tiles_fine";
// the scene with several samples a pixel (xrn_msaa.h)
const char* const rt_ms_position = "$user$xrn_ms_position";
const char* const rt_ms_color = "$user$xrn_ms_color";
const char* const rt_ms_heat = "$user$xrn_ms_heat";
const char* const rt_reactive = "$user$xrn_reactive";
const char* const rt_ms_velocity = "$user$xrn_ms_velocity";
const char* const rt_ms_material = "$user$xrn_ms_material";
const char* const rt_ms_depth = "$user$xrn_ms_depth";

enum
{
	pass_bounce_source,
	pass_bounce,
	pass_bounce_blur,
	pass_bounce_blur_wide,
	pass_tiles,
	pass_glow, // the last that fits into one shader
	pass_air_sun,
	pass_air_lamp,
	pass_air_steady,
	pass_air_resolve,
	pass_air_sky,
	pass_downpour, // the last that fits into the second one
	pass_tiles_fine,
	pass_msaa_resolve, // these two with MSAA only
	pass_msaa_edges
};
constexpr u32 shader_passes = 6, shader_count = pass_tiles_fine / shader_passes + 1;

// a shader holds six elements at most, so the passes of the air have one of their own
class CBlender_xrn_passes : public IBlender
{
	const u32 first;

public:
	explicit CBlender_xrn_passes(u32 first_pass) : first(first_pass) {}
	virtual LPCSTR getComment() { return "xrn_passes"; }
	virtual BOOL canBeDetailed() { return FALSE; }
	virtual BOOL canBeLMAPped() { return FALSE; }
	virtual void Compile(CBlender_Compile& C)
	{
		IBlender::Compile(C);
		const u32 pass = first + C.iElement;
		if (C.iElement >= shader_passes || (pass >= pass_msaa_resolve && g_xrn_msaa < 2))
			return;
		switch (pass)
		{
		case pass_bounce_source:
			C.r_Pass("stub_screen_space", "xrn_bounce_source", FALSE, FALSE, FALSE);
			C.r_dx10Texture("s_diffuse", r2_RT_albedo);
			C.r_dx10Texture("s_xrn_material", r2_RT_xrn_material);
			C.r_dx10Texture("s_accumulator", r2_RT_accum);
			C.r_dx10Texture("s_xrn_glow", rt_glow);
			C.r_dx10Texture("env_s0", r2_T_envs0);
			C.r_dx10Texture("env_s1", r2_T_envs1);
			break;
		case pass_bounce:
			C.r_Pass("stub_screen_space", "xrn_bounce", FALSE, FALSE, FALSE);
			C.r_dx10Texture("s_xrn_light", rt_light);
			C.r_dx10Texture("s_xrn_surface", rt_surface);
			C.r_dx10Texture("s_xrn_ao_history", rt_ao_history);
			C.r_dx10Texture("s_xrn_probes", tex_probes);
			C.r_dx10Texture("env_s0", r2_T_envs0);
			C.r_dx10Texture("env_s1", r2_T_envs1);
			break;
		case pass_bounce_blur:
		case pass_bounce_blur_wide:
			C.r_Pass("stub_screen_space", "xrn_bounce_blur", FALSE, FALSE, FALSE);
			C.r_dx10Texture("s_xrn_light", pass == pass_bounce_blur ? rt_now : rt_temp);
			C.r_dx10Texture("s_xrn_ao", pass == pass_bounce_blur ? rt_ao : rt_ao_temp);
			break;
		case pass_tiles_fine:
			C.r_Pass("stub_screen_space", "xrn_depth_tiles_fine", FALSE, FALSE, FALSE);
			break;
		case pass_tiles:
			C.r_Pass("stub_screen_space", "xrn_depth_tiles", FALSE, FALSE, FALSE);
			C.r_dx10Texture("s_xrn_tiles_fine", rt_tiles_fine);
			break;
		case pass_glow:
			C.r_Pass("stub_screen_space", "xrn_glow", FALSE, FALSE, FALSE);
			C.r_dx10Texture("s_xrn_after", r2_RT_generic0);
			C.r_dx10Texture("s_xrn_before", "$user$generic_temp");
			break;
		case pass_air_sun:
			C.r_Pass("stub_screen_space", "xrn_air_sun", FALSE, FALSE, FALSE);
			C.r_dx10Texture("s_smap", r2_RT_smap_depth);
			C.r_dx10Texture("s_xrn_mist", tex_mist);
			C.r_dx10Sampler("smp_smap");
			break;
		case pass_air_lamp:
			C.r_Pass("stub_screen_space", "xrn_air_lamp", FALSE, FALSE, FALSE, TRUE, D3DBLEND_ONE, D3DBLEND_ONE);
			C.r_dx10Texture("s_smap", r2_RT_smap_depth);
			C.r_dx10Texture("s_xrn_mist", tex_mist);
			C.r_dx10Sampler("smp_smap");
			break;
		case pass_air_steady:
			C.r_Pass("stub_screen_space", "xrn_air_steady", FALSE, FALSE, FALSE);
			C.r_dx10Texture("s_xrn_air_raw", rt_air_raw);
			C.r_dx10Texture("s_xrn_air_history", rt_air_history);
			C.r_dx10Texture("s_xrn_lamps_raw", rt_lamps_raw);
			C.r_dx10Texture("s_xrn_lamps_history", rt_lamps_history);
			break;
		case pass_air_resolve:
			C.r_Pass("stub_screen_space", "xrn_air_resolve", FALSE, FALSE, FALSE);
			C.r_dx10Texture("s_xrn_volume", rt_volume);
			C.r_dx10Texture("s_xrn_lamps_volume", rt_lamps_volume);
			break;
		case pass_air_sky:
			C.r_Pass("stub_screen_space", "xrn_air_sky", FALSE, FALSE, FALSE, TRUE, D3DBLEND_ONE, D3DBLEND_INVSRCALPHA);
			C.r_dx10Texture("env_s0", r2_T_envs0);
			C.r_dx10Texture("env_s1", r2_T_envs1);
			C.r_dx10Texture("s_tonemap", r2_RT_luminance_cur);
			C.r_dx10Texture("s_xrn_air", rt_air);
			C.r_dx10Texture("s_xrn_lamps", rt_lamps);
			break;
		case pass_downpour:
			C.r_Pass("xrn_downpour", "xrn_downpour", FALSE, FALSE, FALSE, TRUE, D3DBLEND_ONE, D3DBLEND_INVSRCALPHA);
			C.r_dx10Texture("env_s0", r2_T_envs0);
			C.r_dx10Texture("env_s1", r2_T_envs1);
			C.r_dx10Texture("s_tonemap", r2_RT_luminance_cur);
			break;
		case pass_msaa_resolve:
			C.r_Pass("stub_screen_space", "xrn_msaa_resolve", FALSE, TRUE, TRUE);
			C.r_dx10Texture("s_ms_position", rt_ms_position);
			C.r_dx10Texture("s_ms_color", rt_ms_color);
			C.r_dx10Texture("s_ms_heat", rt_ms_heat);
			C.r_dx10Texture("s_ms_velocity", rt_ms_velocity);
			C.r_dx10Texture("s_ms_material", rt_ms_material);
			C.r_dx10Texture("s_ms_depth", rt_ms_depth);
			break;
		case pass_msaa_edges:
			C.r_Pass("stub_screen_space", "xrn_msaa_edges", FALSE, FALSE, FALSE);
			C.r_dx10Texture("s_ms_position", rt_ms_position);
			C.r_dx10Texture("s_xrn_frame", "$user$generic_temp");
			break;
		default: return;
		}
		C.r_dx10Texture("s_position", r2_RT_P);
		C.r_dx10Texture("s_xrn_noise", tex_noise);
		C.r_dx10Texture("s_motion_vectors", r2_RT_ssfx_motion_vectors);
		C.r_dx10Texture("s_xrn_history", rt_history);
		C.r_dx10Sampler("smp_nofilter");
		C.r_dx10Sampler("smp_rtlinear");
		C.r_End();
	}
};

class CBlender_xrn_air_sum : public IBlender
{
public:
	virtual LPCSTR getComment() { return "xrn_air_sum"; }
	virtual BOOL canBeDetailed() { return FALSE; }
	virtual BOOL canBeLMAPped() { return FALSE; }
	virtual void Compile(CBlender_Compile& C)
	{
		IBlender::Compile(C);
		if (C.iElement)
			return;
		C.r_ComputePass("xrn_air_sum");
		C.r_dx10Texture("s_xrn_air_steady", rt_air_steady);
		C.r_dx10Texture("s_xrn_lamps_steady", rt_lamps_steady);
		C.r_End();
	}
};
CBlender_xrn_air_sum* sum_blender = nullptr;
ref_shader sum_shader;

// lakes, marshes and puddles of the levels
class CBlender_xrn_water : public IBlender
{
public:
	virtual LPCSTR getComment() { return "xrn_water"; }
	virtual BOOL canBeDetailed() { return FALSE; }
	virtual BOOL canBeLMAPped() { return FALSE; }
	virtual void Compile(CBlender_Compile& C)
	{
		IBlender::Compile(C);
		if (C.iElement)
			return;
		C.r_Pass("xrn_water", "xrn_water", FALSE, TRUE, FALSE);
		C.r_dx10Texture("s_position", r2_RT_P);
		C.r_dx10Texture("s_xrn_scene", "$user$generic_temp");
		C.r_dx10Texture("s_xrn_air", rt_air);
			C.r_dx10Texture("s_xrn_lamps", rt_lamps);
		C.r_dx10Texture("s_sky0", r2_T_sky0);
		C.r_dx10Texture("s_sky1", r2_T_sky1);
		C.r_dx10Texture("env_s0", r2_T_envs0);
		C.r_dx10Texture("env_s1", r2_T_envs1);
		C.r_dx10Texture("s_tonemap", r2_RT_luminance_cur);
		C.r_dx10Sampler("smp_nofilter");
		C.r_dx10Sampler("smp_rtlinear");
		C.r_End();
	}
};
CBlender_xrn_water* water_blender = nullptr;
ref_shader water_shader;

CBlender_xrn_passes* blenders[shader_count] = {};
ref_shader shaders[shader_count]; // reflected light, air, the rest
ref_rt lit, surface, now, temp, history;
ref_rt ao_now, ao_temp, ao_history, tiles, tiles_fine;
bool tiles_ready = false;
ref_rt air_raw, air_steady, air_history, volume, air, glow;
ref_rt lamps_raw, lamps_steady, lamps_history, lamps_volume, lamps_before;
ref_rt ms_position, ms_color, ms_heat, ms_velocity, ms_material, ms_depth;
ref_rt reactive;        // how little of the last frames the upscaler may keep: drops and lightning bring no motion of their own
u32 reactive_frame = 0; // the frame it belongs to
bool ready = false;     // the reflected light of the main view is there
bool air_ready = false; // its scattered light too
u32 air_frame = 0;      // the frame air_raw belongs to
u32 lamps = 0;
constexpr u32 max_lamps = 16; // a draw of a part of the grid each

ref_rt* const targets[] = {&lit, &surface, &now, &temp, &history, &air_raw, &air_steady, &air_history, &volume, &air, &lamps_raw, &lamps_steady,
	&lamps_history, &lamps_volume, &lamps_before, &glow, &ao_now, &ao_temp,
	&ao_history, &tiles, &tiles_fine, &ms_position, &ms_color, &ms_heat, &ms_velocity, &ms_material, &ms_depth, &reactive};

void create_targets(u32 w, u32 h)
{
	// ref_rt finds a target by its name: the old ones must be gone before a new size
	for (ref_rt* t : targets)
		t->destroy();
	lit.create(rt_light, _max(w / 4, 1u), _max(h / 4, 1u), D3DFMT_A16B16G16R16F);
	surface.create(rt_surface, _max(w / 4, 1u), _max(h / 4, 1u), D3DFMT_A16B16G16R16F);
	now.create(rt_now, _max(w / 2, 1u), _max(h / 2, 1u), D3DFMT_A16B16G16R16F);
	temp.create(rt_temp, _max(w / 2, 1u), _max(h / 2, 1u), D3DFMT_A16B16G16R16F);
	history.create(rt_history, _max(w / 2, 1u), _max(h / 2, 1u), D3DFMT_A16B16G16R16F);
	const u32 vw = vol_w * vol_row, vh = vol_h * (vol_slices / vol_row);
	air_raw.create(rt_air_raw, vw, vh, D3DFMT_G16R16F);
	air_steady.create(rt_air_steady, vw, vh, D3DFMT_G16R16F);
	air_history.create(rt_air_history, vw, vh, D3DFMT_G16R16F);
	volume.create(rt_volume, vw, vh, D3DFMT_G16R16F, 1, true);
	lamps_raw.create(rt_lamps_raw, vw, vh, D3DFMT_A16B16G16R16F);
	lamps_steady.create(rt_lamps_steady, vw, vh, D3DFMT_A16B16G16R16F);
	lamps_history.create(rt_lamps_history, vw, vh, D3DFMT_A16B16G16R16F);
	lamps_volume.create(rt_lamps_volume, vw, vh, D3DFMT_A16B16G16R16F, 1, true);
	lamps_before.create(rt_lamps, _max(w / 4, 1u), _max(h / 4, 1u), D3DFMT_A16B16G16R16F);
	glow.create(rt_glow, _max(w / 4, 1u), _max(h / 4, 1u), D3DFMT_A16B16G16R16F);
	air.create(rt_air, _max(w / 4, 1u), _max(h / 4, 1u), D3DFMT_A16B16G16R16F);
	ao_now.create(rt_ao, _max(w / 2, 1u), _max(h / 2, 1u), D3DFMT_G16R16F);
	ao_temp.create(rt_ao_temp, _max(w / 2, 1u), _max(h / 2, 1u), D3DFMT_G16R16F);
	ao_history.create(rt_ao_history, _max(w / 2, 1u), _max(h / 2, 1u), D3DFMT_G16R16F);
	tiles.create(rt_tiles, (w + 7) / 8, (h + 7) / 8, D3DFMT_R32F);
	tiles_fine.create(rt_tiles_fine, (w + 7) / 8 * 2, (h + 7) / 8 * 2, D3DFMT_R32F);
	reactive.create(rt_reactive, w, h, D3DFMT_A8R8G8B8);
	const FLOAT zero[4] = {0.f, 0.f, 0.f, 0.f};
	HW.pContext->ClearRenderTargetView(ao_history->pRT, zero);
	HW.pContext->ClearRenderTargetView(history->pRT, zero);
	HW.pContext->ClearRenderTargetView(air_history->pRT, zero);
	HW.pContext->ClearRenderTargetView(lamps_history->pRT, zero);
	HW.pContext->ClearRenderTargetView(glow->pRT, zero);
}

bool air_wanted() { return ps_r__realistic_air && ps_r__realistic_quality > 1; }

bool available(CRenderTarget& T) { return ShaderSet::active() && T.rt_Material && !RImplementation.o.dx10_msaa; }

void prepare()
{
	xrn_noise_texture();
	const u32 w = RenderScreenWidth(), h = RenderScreenHeight();
	if (!now || now->dwWidth != _max(w / 2, 1u) || now->dwHeight != _max(h / 2, 1u))
		create_targets(w, h);
	if (!blenders[0])
	{
		static const char* const names[shader_count] = {"r3\\xrn_bounce", "r3\\xrn_air", "r3\\xrn_tiles"};
		for (u32 i = 0; i < shader_count; ++i)
		{
			blenders[i] = xr_new<CBlender_xrn_passes>(i * shader_passes);
			shaders[i].create(blenders[i], names[i]);
		}
		sum_blender = xr_new<CBlender_xrn_air_sum>();
		sum_shader.create(sum_blender, "r3\\xrn_air_sum");
	}
}

// The map of the mist: the ground of the level from above and how high mist fills its hollows. Mist is cold air: it runs
// down and stands where the ground is lower than around. Made once per level from its collision model.
struct mist_map
{
	ref_texture texture;
	shared_str level;
	Fvector4 area = {0.f, 0.f, 0.f, 0.f}; // corner x, z, 1 / size x, z
	float indoors = 0.f;                  // 0 open sky .. 1 a roof over the eye, over about a second
	CDB::COLLIDER collider;

	static void box_filter(xr_vector<float>& v, int w, int h, int r, int kind) // kind: -1 min, 1 max, 0 mean
	{
		xr_vector<float> t(v.size());
		for (int pass = 0; pass < 2; ++pass)
		{
			const int step = pass ? w : 1, count = pass ? h : w, lines = pass ? w : h, line = pass ? 1 : w;
			for (int l = 0; l < lines; ++l)
				for (int i = 0; i < count; ++i)
				{
					const int a = _max(i - r, 0), b = _min(i + r, count - 1);
					float x = v[l * line + a * step];
					for (int k = a + 1; k <= b; ++k)
					{
						const float y = v[l * line + k * step];
						x = kind < 0 ? _min(x, y) : kind > 0 ? _max(x, y) : x + y;
					}
					t[l * line + i * step] = kind ? x : x / float(b - a + 1);
				}
			v.swap(t);
		}
	}

	void create()
	{
		CTimer timer;
		timer.Start();
		const Fbox& box = g_pGameLevel->ObjectSpace.GetBoundingVolume();
		const float cell = _max(4.f, _max(box.max.x - box.min.x, box.max.z - box.min.z) / 256.f);
		const int w = _max(2, iCeil((box.max.x - box.min.x) / cell)), h = _max(2, iCeil((box.max.z - box.min.z) / cell));
		xr_vector<float> top(w * h);
		const CDB::MODEL* model = g_pGameLevel->ObjectSpace.GetStaticModel();
		collider.ray_options(CDB::OPT_ONLYNEAREST);
		const float range = box.max.y - box.min.y + 2.f;
		for (int z = 0; z < h; ++z)
			for (int x = 0; x < w; ++x)
			{
				const Fvector from = {box.min.x + (x + .5f) * cell, box.max.y + 1.f, box.min.z + (z + .5f) * cell};
				collider.ray_query(model, from, Fvector().set(0.f, -1.f, 0.f), range);
				top[z * w + x] = collider.r_count() ? from.y - collider.r_begin()->range : flt_max;
			}
		// no ground there (outside the level): as high as the highest, so that it is no hollow
		float highest = -flt_max;
		for (float y : top)
			if (y < flt_max)
				highest = _max(highest, y);
		for (float& y : top)
			if (y == flt_max)
				y = highest;
		// houses and trees off: nothing narrower than some 25 m stays
		xr_vector<float> ground = top;
		const int r = _max(1, iCeil(12.f / cell));
		box_filter(ground, w, h, r, -1);
		box_filter(ground, w, h, r, 1);
		xr_vector<float> around = ground;
		for (int i = 0; i < 3; ++i)
			box_filter(around, w, h, _max(1, iFloor(35.f / cell)), 0);

		xr_vector<Fvector4> data(w * h);
		xr_vector<float> cover(w * h);
		for (int i = 0; i < w * h; ++i)
		{
			const float g = _min(ground[i], top[i]);
			data[i].set(g, _min(around[i] - .7f, g + 5.f), 0.f, 0.f);
			cover[i] = top[i] > g + 2.f ? 1.f : 0.f;
		}
		box_filter(cover, w, h, 1, 0); // soft edges
		box_filter(cover, w, h, 1, 0);
		for (int i = 0; i < w * h; ++i)
			data[i].z = cover[i];
		D3D_TEXTURE2D_DESC desc = {};
		desc.Width = w;
		desc.Height = h;
		desc.MipLevels = desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D_USAGE_IMMUTABLE;
		desc.BindFlags = D3D_BIND_SHADER_RESOURCE;
		D3D_SUBRESOURCE_DATA init = {data.data(), u32(w * sizeof(Fvector4)), 0};
		ID3DTexture2D* surface = nullptr;
		R_CHK(HW.pDevice->CreateTexture2D(&desc, &init, &surface));
		if (!texture)
			texture.create(tex_mist);
		texture->surface_set(surface);
		_RELEASE(surface);
		area.set(box.min.x, box.min.z, 1.f / (w * cell), 1.f / (h * cell));
		level = g_pGameLevel->name();
		Msg("* [realistic] mist map %dx%d, %.1f m a cell, %d ms; day %d of the year, moon %.2f, air %.0f C", w, h, cell,
			timer.GetElapsed_ms(), g_game_day_of_year, g_game_moon_age, xrn_air_temperature());
	}

	void update()
	{
		if (!texture || level != g_pGameLevel->name())
			create();
		collider.ray_options(CDB::OPT_ONLYFIRST);
		collider.ray_query(g_pGameLevel->ObjectSpace.GetStaticModel(), Device.vCameraPosition, Fvector().set(0.f, 1.f, 0.f), 30.f);
		indoors += ((collider.r_count() ? 1.f : 0.f) - indoors) * _min(Device.fTimeDelta * 1.5f, 1.f);
	}

	Fvector4 weather() const
	{
		CEnvironment& env = g_pGamePersistent->Environment();
		// the ground cools through a clear calm night: mist grows after midnight, is thickest at sunrise and gone by ten
		// (the weathers count wind in cm/s: 100 is a breath of air, 500 blows mist away)
		const float calm = .2f * clampr(1.25f - env.CurrentEnv->wind_velocity / 450.f, .1f, 1.f);
		const float rain = clampr(env.CurrentEnv->rain_density * 3.f, 0.f, 1.f);
		// after rain wet ground steams at any hour
		const float strength = _max(xrn_night_cooling() * calm, .5f * env.wetness_factor) * (1.f - .8f * rain);
		Fvector4 v;
		v.set(.001f + .004f * indoors, strength, _sin(env.CurrentEnv->wind_direction) * Device.fTimeGlobal * .4f,
			_cos(env.CurrentEnv->wind_direction) * Device.fTimeGlobal * .4f);
		return v;
	}
};
mist_map* mist = nullptr;

struct part { float x0, y0, x1, y1; }; // of the target, 0..1
constexpr part whole = {0.f, 0.f, 1.f, 1.f};

template <class F> void draw(CRenderTarget& T, u32 element, F constants, const part* parts = &whole, u32 count = 1)
{
	const float w = float(RenderScreenWidth()), h = float(RenderScreenHeight());
	const u32 C = color_rgba(0, 0, 0, 255);
	u32 offset = 0;
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(count * 4, T.bus_quad()->vb_stride, offset);
	for (const part* p = parts; p != parts + count; ++p)
	{
		pv->set(p->x0 * w, p->y1 * h, EPS_S, 1.f, C, p->x0, p->y1); pv++;
		pv->set(p->x0 * w, p->y0 * h, EPS_S, 1.f, C, p->x0, p->y0); pv++;
		pv->set(p->x1 * w, p->y1 * h, EPS_S, 1.f, C, p->x1, p->y1); pv++;
		pv->set(p->x1 * w, p->y0 * h, EPS_S, 1.f, C, p->x1, p->y0); pv++;
	}
	RCache.Vertex.Unlock(count * 4, T.bus_quad()->vb_stride);
	RCache.set_Element(shaders[element / shader_passes]->E[element % shader_passes]);
	RCache.set_c("m_previous", T.Matrix_previous);
	RCache.set_c("xrn_bounce_size", float(now->dwWidth), float(now->dwHeight), 1.f / now->dwWidth, 1.f / now->dwHeight);
	RCache.set_c("xrn_air_size", float(air->dwWidth), float(air->dwHeight), 1.f / air->dwWidth, 1.f / air->dwHeight);
	RCache.set_c("xrn_bounce_step", element == pass_bounce_blur ? 2.f : 5.f, 0.f, 0.f, 0.f);
	constants();
	RCache.set_Geometry(T.bus_quad());
	RCache.Render(D3DPT_TRIANGLELIST, offset, 0, count * 4, 0, count * 2);
}

// sky and ambient light as phase_combine sets them for the frame
void sky_constants()
{
	const CEnvDescriptorMixer& weather = *g_pGamePersistent->Environment().CurrentEnv;
	Fvector4 env = {weather.hemi_color.x * 2 + EPS, weather.hemi_color.y * 2 + EPS, weather.hemi_color.z * 2 + EPS, 0.f};
	env.mul(2 * ps_r2_sun_lumscale_hemi);
	env.w = weather.weight;
	Fvector4 ambient = {_max(weather.ambient.x * 2, 0.001f), _max(weather.ambient.y * 2, 0.001f),
		_max(weather.ambient.z * 2, 0.001f), 0};
	ambient.mul(ps_r2_sun_lumscale_amb + g_pGamePersistent->nv_shader_data.lum_factor);
	RCache.set_c("env_color", env);
	RCache.set_c("L_ambient", ambient);
}

void target(CRenderTarget& T, const ref_rt& a, const ref_rt& b)
{
	T.u_setrt(a, b, nullptr, nullptr);
	T.set_viewport_size(HW.pContext, float(a->dwWidth), float(a->dwHeight));
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);
	RCache.set_ColorWriteEnable();
}
}

// breath in cold air: the player's own puffs and those of the people near, as spheres of vapour
constexpr u32 max_puffs = 16;

static void breath_constants()
{
	const float cold = clampr((10.f - xrn_air_temperature() - 8.f * mist->indoors) / 8.f, 0.f, 1.f);
	u32 count = 0;
	Fvector4 puffs[max_puffs];
	float strength[max_puffs];
	if (cold > 0.f)
	{
		const Fmatrix& eye = Device.mInvView;
		Fvector mouth;
		mouth.mad(Device.vCameraPosition, eye.k, .1f).mad(eye.j, -.1f);
		if (g_pGameLevel && g_pGameLevel->CurrentEntity())
			xrn_breathe(0, mouth, eye.k);
		const CEnvDescriptorMixer& weather = *g_pGamePersistent->Environment().CurrentEnv;
		const float wind = _min(weather.wind_velocity * .0006f, .5f) * (1.f - mist->indoors);
		for (const xrn_puff& p : g_xrn_puffs)
		{
			const float t = Device.fTimeGlobal - p.born;
			if (count == max_puffs)
				break;
			if (p.born <= 0.f || t < 0.f || t > 2.2f)
				continue;
			// stopped by the air, then drifting up and with the wind while it spreads and dries
			Fvector at;
			at.mad(p.position, p.velocity, .35f * (1.f - expf(-t / .35f)));
			at.y += .08f * t;
			at.x += _sin(weather.wind_direction) * wind * t;
			at.z += _cos(weather.wind_direction) * wind * t;
			if (at.distance_to_sqr(Device.vCameraPosition) > 400.f)
				continue;
			const float radius = .035f + .10f * _sqrt(t);
			Device.mView.transform_tiny(at);
			if (at.z < -radius)
				continue;
			puffs[count].set(at.x, at.y, at.z, 1.f / radius);
			const float left = 1.f - t / 2.2f;
			strength[count++] = cold * p.strength * left * left * .0013f / (radius * radius) * clampr((at.magnitude() - .15f) / .3f, 0.f, 1.f); // extinction in the middle
		}
	}
	RCache.set_c("xrn_puffs", float(count), 0.f, 0.f, 0.f);
	for (u32 i = 0; i < count; ++i)
	{
		RCache.set_ca("xrn_puff", i, puffs[i]);
		RCache.set_ca("xrn_puff_density", i, strength[i], 0.f, 0.f, 0.f);
	}
}

static bool sun_in_air = false;

// first of the air passes in a frame; shadow: of the far sun cascade, null without sun
static void air_begin(CRenderTarget& T, const Fmatrix* shadow)
{
	if (air_raw && air_frame == Device.dwFrame)
		return;
	xrvk::GpuPassScope gpu_pass("xrn_air");
	PIX_EVENT(xrn_air_sun);
	prepare();
	if (!mist)
		mist = xr_new<mist_map>();
	mist->update();
	const FLOAT zero[4] = {0.f, 0.f, 0.f, 0.f};
	HW.pContext->ClearRenderTargetView(lamps_raw->pRT, zero);
	target(T, air_raw, nullptr);
	draw(T, pass_air_sun, [&]
	{
		RCache.set_c("m_shadow", shadow ? *shadow : Fidentity);
		RCache.set_c("xrn_air_sun_on", shadow ? 1.f : 0.f, 0.f, 0.f, 0.f);
		RCache.set_c("xrn_air_weather", mist->weather());
		RCache.set_c("xrn_mist_area", mist->area);
	});
	sun_in_air = shadow != nullptr;
	T.set_viewport_size(HW.pContext, float(RenderScreenWidth()), float(RenderScreenHeight()));
	air_frame = Device.dwFrame;
	lamps = 0;
}

// beams in the air are ours or, with r__realistic_air 0 and on weak cards, none: never those of the installed shaders
bool xrn_own_beams(CRenderTarget& T) { return available(T); }

// contact shadows of the sun or of the lamps (r4_R_render.cpp); the mods' own shaders keep the game's setting
bool xrn_contact_shadows(bool sun) { return !ShaderSet::active() || ps_r__realistic_quality > (sun ? 1 : 2); }

bool xrn_water_on() { return ps_r__realistic_water && ShaderSet::active() && !RImplementation.o.dx10_msaa; }

// the water surfaces are drawn with our shader (xrRender/r__dsgraph_render.cpp)
void xrn_water_shader()
{
	if (!water_blender)
	{
		water_blender = xr_new<CBlender_xrn_water>();
		water_shader.create(water_blender, "xrn_water");
	}
	RCache.set_Shader(water_shader);
}

// after the shader and the matrices of the surface
extern float xrn_night_strength(); // xrRender/dxEnvironmentRender.cpp

// the painted sky (xrn_night_sky.h)
static void sky_box_constants()
{
	const CEnvDescriptorMixer& weather = *g_pGamePersistent->Environment().CurrentEnv;
	// the installed sky shaders draw the box 1.7 times brighter than the weather's colour
	RCache.set_c("xrn_water_sky", weather.sky_color.x * 1.7f, weather.sky_color.y * 1.7f, weather.sky_color.z * 1.7f, 0.f);
	RCache.set_c("xrn_night", _cos(weather.sky_rotation), _sin(weather.sky_rotation), weather.weight,
		xrn_night_strength());
}

void xrn_water_constants()
{
	const CEnvDescriptorMixer& weather = *g_pGamePersistent->Environment().CurrentEnv;
	sky_constants();
	RCache.set_c("xrn_water", _min(weather.wind_velocity * .01f, 12.f), _sin(weather.wind_direction),
		_cos(weather.wind_direction), air_ready && !Device.m_SecondViewport.IsSVPFrame() ? 1.f : 0.f);
	sky_box_constants();
}

// while the far sun cascade is in the shadow map (r4_rendertarget_accum_direct.cpp); true: it replaces the installed
// volumetric sun
bool xrn_air_sun(CRenderTarget& T, const Fmatrix& shadow)
{
	if (!air_wanted() || !available(T))
		return false;
	if (!Device.m_SecondViewport.IsSVPFrame())
		air_begin(T, &shadow);
	return true;
}

// a torch or spot lamp whose shadow map is there (xrRender/lights_render.cpp)
void xrn_air_lamp(CRenderTarget& T, const light& L)
{
	if (!air_wanted() || !available(T) || Device.m_SecondViewport.IsSVPFrame() || (L.flags.type != IRender_Light::SPOT && L.flags.type != IRender_Light::OMNIPART))
		return;
	air_begin(T, nullptr);
	const float power = L.color.r * .2126f + L.color.g * .7152f + L.color.b * .0722f;
	if (lamps >= (ps_r__realistic_quality < 3 ? max_lamps / 2 : max_lamps) || power <= 0.f || L.range < 1.f)
		return;

	// as accum_spot: view space -> the lamp's rectangle of the shadow map, and -> 0..1 over its cone
	const float map = float(RImplementation.o.smapsize), texel = .5f / map;
	const auto matrix = [&](float dim, float x, float y)
	{
		const Fmatrix adjust = {dim / 2.f, 0.f, 0.f, 0.f, 0.f, -dim / 2.f, 0.f, 0.f, 0.f, 0.f, ps_r2_ls_depth_scale, 0.f,
			dim / 2.f + x + texel, dim / 2.f + y + texel, ps_r2_ls_depth_bias, 1.f};
		Fmatrix project, m;
		project.mul(adjust, L.X.S.project);
		m.mul(L.X.S.view, Device.mInvView);
		m.mulA_44(project);
		return m;
	};
	const Fmatrix shadow = matrix(float(L.X.S.size - 2) / map, float(L.X.S.posX + 1) / map, float(L.X.S.posY + 1) / map);
	const Fmatrix cone = matrix(1.f, 0.f, 0.f);
	Fvector pos;
	Device.mView.transform_tiny(pos, L.position);

	// Only the cells its light can reach: the ball around its cone, in every slice that ball touches
	// (the shadow map is some degrees wider than the lamp, light.cpp; of a cube's side its corner counts)
	const float half = L.flags.type == IRender_Light::OMNIPART ? 1.1f : _min((L.cone + deg2rad(4.5f)) * .5f, PI_DIV_2);
	const float away = half > PI_DIV_4 ? L.range * _cos(half) : L.range / (2.f * _cos(half));
	const float radius = half > PI_DIV_4 ? L.range * _sin(half) : away;
	Fvector middle, dir;
	Device.mView.transform_dir(dir, L.direction);
	middle.mad(pos, dir, away);
	const float d = middle.magnitude();
	const auto slice = [](float dist) { return 8.f * logf(_max(dist, 0.f) / 2.0317f + 1.f) / logf(2.f); };
	const int first = iFloor(slice(d - radius)), last = _min(iFloor(slice(d + radius)), int(vol_slices) - 1);
	float x0 = 0.f, y0 = 0.f, x1 = 1.f, y1 = 1.f;
	const float near_z = middle.z - radius, far_z = middle.z + radius;
	if (far_z <= 0.f)
		return; // behind the eye
	if (near_z > .1f)
	{
		const auto least = [&](float v) { return v < 0.f ? v / near_z : v / far_z; };
		const auto most = [&](float v) { return v > 0.f ? v / near_z : v / far_z; };
		const float px = .5f * Device.mProject._11, py = .5f * Device.mProject._22;
		const float mx = 1.5f / vol_w, my = 1.5f / vol_h;
		x0 = _max(.5f + least(middle.x - radius) * px - mx, 0.f);
		x1 = _min(.5f + most(middle.x + radius) * px + mx, 1.f);
		y0 = _max(.5f - most(middle.y + radius) * py - my, 0.f);
		y1 = _min(.5f - least(middle.y - radius) * py + my, 1.f);
	}
	if (first > last || x0 >= x1 || y0 >= y1)
		return;
	// only lamps in the picture count
	++lamps;
	part cells[vol_slices];
	u32 count = 0;
	constexpr float tile_w = 1.f / vol_row, tile_h = float(vol_row) / vol_slices;
	for (int i = first; i <= last; ++i)
	{
		const float x = float(i % int(vol_row)) * tile_w, y = float(i / int(vol_row)) * tile_h;
		cells[count++] = {x + x0 * tile_w, y + y0 * tile_h, x + x1 * tile_w, y + y1 * tile_h};
	}

	xrvk::GpuPassScope gpu_pass("xrn_air");
	PIX_EVENT(xrn_air_lamp);
	target(T, lamps_raw, nullptr);
	RCache.set_Scissor(nullptr);
	draw(T, pass_air_lamp, [&]
	{
		RCache.set_c("m_shadow", shadow);
		RCache.set_c("xrn_lamp", cone);
		RCache.set_c("xrn_lamp_pos", pos.x, pos.y, pos.z, 1.f / (L.range * L.range));
		// in daylight the beam of a lamp cannot be seen, the air itself is brighter
		const float day = xrn_daylight() * (1.f - mist->indoors);
		const float seen = 1.f - .95f * day, white = .35f * power; // as xrn_lamp_color (xrn_light.h)
		RCache.set_c("xrn_lamp_power", (L.color.r * .65f + white) * seen, (L.color.g * .65f + white) * seen,
			(L.color.b * .65f + white) * seen, L.flags.type == IRender_Light::OMNIPART ? 1.f : 0.f);
		RCache.set_c("xrn_air_weather", mist->weather());
		RCache.set_c("xrn_mist_area", mist->area);
	}, cells, count);
	T.set_viewport_size(HW.pContext, float(RenderScreenWidth()), float(RenderScreenHeight()));
}

// the sky is not part of the pass that puts the frame together: its share is added after it, to the bound targets
void xrn_air_sky(CRenderTarget& T, bool main_view)
{
	if (!air_ready || !main_view)
		return;
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);
	RCache.set_ColorWriteEnable(D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
	draw(T, pass_air_sky, sky_constants);
	RCache.set_ColorWriteEnable();
}

// bloom_luminance_3.ps: a cloudburst is gloomy, but not under a roof
void xrn_luminance_constants()
{
	const bool known = g_pGamePersistent && g_pGamePersistent->Environment().CurrentEnv;
	RCache.set_c("xrn_downpour", known ? clampr(g_pGamePersistent->Environment().CurrentEnv->rain_density, 0.f, 1.f) : 0.f, 0.f, 0.f,
		mist ? 1.f - mist->indoors : 1.f);
}

static bool downpour_on(CRenderTarget& T)
{
	return ps_r__realistic_rain && ps_r__realistic_quality > 1 && available(T) && g_pGameLevel && blenders[1] &&
		!Device.m_SecondViewport.IsSVPFrame() && g_pGamePersistent->Environment().CurrentEnv->rain_density >= .02f;
}

static void downpour_constants()
{
	const CEnvDescriptorMixer& weather = *g_pGamePersistent->Environment().CurrentEnv;
	// as steep as the engine's drops (Rain.cpp): 35 degrees in a storm
	const float side = 9.f * tanf(deg2rad(35.f) * clampr(weather.wind_velocity * .001f, 0.f, 1.f));
	RCache.set_c("xrn_downpour", _min(weather.rain_density, 1.f), side * _sin(weather.wind_direction),
		side * _cos(weather.wind_direction), mist ? 1.f - mist->indoors : 1.f);
}

// what mirrors in the world see beyond the picture (rendertarget_phase_blur.cpp): the sky, and the rain before it
void xrn_mirror_constants(CRenderTarget& T)
{
	if (!ShaderSet::active() || !g_pGamePersistent || !g_pGamePersistent->Environment().CurrentEnv)
		return;
	sky_constants();
	sky_box_constants();
	if (downpour_on(T))
		downpour_constants();
	else
		RCache.set_c("xrn_downpour", 0.f, 0.f, 0.f, 0.f);
}

// rain beyond the engine's own drops, over the finished frame and under those drops
void xrn_downpour(CRenderTarget& T)
{
	if (!downpour_on(T))
		return;
	xrvk::GpuPassScope gpu_pass("xrn_downpour");
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);
	RCache.set_ColorWriteEnable(D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
	static const bool told = !getenv("XR_XRN_NO_REACTIVE"); // to compare
	const bool mask = told && reactive && dlss::Active();
	static float flash_before = 0.f;
	const float flash = clampr(_abs(g_xrn_flash.w - flash_before) * 3.f, 0.f, .9f);
	flash_before = g_xrn_flash.w;
	if (mask)
		RCache.set_RT(reactive->pRT, 1);
	draw(T, pass_downpour, [flash]
	{
		sky_constants();
		downpour_constants();
		RCache.set_c("xrn_react", flash, 0.f, 0.f, 0.f);
	});
	if (mask)
	{
		RCache.set_RT(nullptr, 1);
		reactive_frame = Device.dwFrame;
	}
	RCache.set_ColorWriteEnable();
	RCache.set_CullMode(CULL_CCW);
}

// for the upscaler (Dlss/DlssIntegration.cpp), nullptr: nothing to say about this frame
ID3DTexture2D* xrn_reactive_mask() { return reactive && reactive_frame == Device.dwFrame ? reactive->pSurface : nullptr; }

// the frame is put together with "on" = 0 where the passes did not run (r4_rendertarget_phase_combine.cpp)
void xrn_passes_constants(bool main_view)
{
	RCache.set_c("xrn_bounce_on", ready && main_view ? 1.f : 0.f, .8f * _min(ps_ssfx_ao.y, 1.25f), 0.f, 0.f);
	RCache.set_c("xrn_air_on", air_ready && main_view ? 1.f : 0.f, 0.f, 0.f, 0.f);
	RCache.set_c("xrn_mirror_on", RImplementation.o.ssfx_ssr && main_view && ps_ssfx_ssr_2.x > .5f ? 1.f : 0.f, 0.f, 0.f, 0.f);
	if (ready)
		RCache.set_c("xrn_bounce_size", float(now->dwWidth), float(now->dwHeight), 1.f / now->dwWidth, 1.f / now->dwHeight);
	if (air_ready)
		RCache.set_c("xrn_air_size", float(air->dwWidth), float(air->dwHeight), 1.f / air->dwWidth, 1.f / air->dwHeight);
}

static u32 volume_frame = 0; // the frame the summed grid belongs to

// constant of particle.ps
bool xrn_volume_on() { return air_ready && volume_frame == Device.dwFrame && !Device.m_SecondViewport.IsSVPFrame(); }

static void air_resolve(CRenderTarget& T)
{
	air_ready = air_wanted();
	if (!air_ready)
		return;
	air_begin(T, nullptr); // neither sun nor lamps: mist only
	xrvk::GpuPassScope gpu_pass("xrn_air");
	PIX_EVENT(xrn_air_resolve);
	target(T, air_steady, lamps_steady);
	draw(T, pass_air_steady, [] {});
	HW.pContext->CopyResource(air_history->pSurface, air_steady->pSurface);
	HW.pContext->CopyResource(lamps_history->pSurface, lamps_steady->pSurface);

	// from the eye on: every cell needs the one before it, so one compute shader instead of 48 draws
	for (u32 i = 0; i < 4; ++i)
		RCache.set_RT(nullptr, i);
	RCache.set_ZB(nullptr);
	RCache.clear_cs_resources();
	RCache.unbind_texture(&*volume->pTexture);
	RCache.unbind_texture(&*lamps_volume->pTexture);
	SPass& P = *sum_shader->E[0]->passes[0];
	RCache.set_States(P.state);
	RCache.pass_textures = P.T._get();
	RCache.set_Constants(P.constants);
	RCache.set_Textures(P.T);
	RCache.set_CS(P.cs);
	ID3D11UnorderedAccessView *out[2] = {volume->pUAView, lamps_volume->pUAView}, *none[2] = {};
	HW.pContext->CSSetUnorderedAccessViews(0, 2, out, nullptr);
	RCache.Compute((vol_w + 7) / 8, (vol_h + 7) / 8, 1);
	HW.pContext->CSSetUnorderedAccessViews(0, 2, none, nullptr);
	RCache.clear_cs_resources();
	volume_frame = Device.dwFrame;

	target(T, air, lamps_before);
	draw(T, pass_air_resolve, []
	{
		RCache.set_c("xrn_air_sun_on", sun_in_air ? 1.f : 0.f, 0.f, 0.f, 0.f);
		breath_constants();
	});
	T.set_viewport_size(HW.pContext, float(RenderScreenWidth()), float(RenderScreenHeight()));
}

static void bounce_pass(CRenderTarget& T)
{
	if (!ps_r__realistic_bounce || ps_r__realistic_quality < 2 || !T.rt_ssfx_motion_vectors)
	{
		ready = false;
		return;
	}
	xrvk::GpuPassScope gpu_pass("xrn_bounce");
	PIX_EVENT(phase_xrn_bounce);
	prepare();

	CEnvDescriptorMixer& weather = *g_pGamePersistent->Environment().CurrentEnv;
	dxEnvDescriptorMixerRender& sky = *(dxEnvDescriptorMixerRender*)(&*weather.m_pDescriptorMixer);
	for (u32 i = 0; i < 2; ++i)
	{
		ID3DBaseTexture* cube = sky.sky_r_textures_env[i].second->surface_get();
		(i ? T.t_envmap_1 : T.t_envmap_0)->surface_set(cube);
		_RELEASE(cube);
	}

	target(T, lit, surface);
	draw(T, pass_bounce_source, sky_constants);
	target(T, now, ao_now);
	draw(T, pass_bounce, sky_constants);
	HW.pContext->CopyResource(history->pSurface, now->pSurface);
	HW.pContext->CopyResource(ao_history->pSurface, ao_now->pSurface);
	target(T, temp, ao_temp);
	draw(T, pass_bounce_blur, [] {});
	target(T, now, ao_now);
	draw(T, pass_bounce_blur_wide, [] {});
	T.set_viewport_size(HW.pContext, float(RenderScreenWidth()), float(RenderScreenHeight()));
	ready = true;
}

static void tiles_pass(CRenderTarget& T)
{
	tiles_ready = RImplementation.o.ssfx_ssr;
	if (!tiles_ready)
		return;
	xrvk::GpuPassScope gpu_pass("xrn_tiles");
	PIX_EVENT(xrn_depth_tiles);
	prepare();
	target(T, tiles_fine, nullptr);
	draw(T, pass_tiles_fine, [] {});
	target(T, tiles, nullptr);
	draw(T, pass_tiles, [] {});
	T.set_viewport_size(HW.pContext, float(RenderScreenWidth()), float(RenderScreenHeight()));
}

// the reflected light gives the occlusion too (xrn_bounce.ps): the pass for it alone is not needed
bool xrn_own_occlusion(CRenderTarget& T)
{
	return available(T) && ps_r__realistic_bounce && ps_r__realistic_quality > 1 && T.rt_ssfx_motion_vectors;
}

// after what shines and smokes is drawn (r4_rendertarget_phase_combine.cpp): its light for the next frame
void xrn_glow_pass(CRenderTarget& T)
{
	if (!ready || !available(T) || Device.m_SecondViewport.IsSVPFrame())
		return;
	xrvk::GpuPassScope gpu_pass("xrn_glow");
	PIX_EVENT(xrn_glow);
	target(T, glow, nullptr);
	draw(T, pass_glow, [] {});
	T.set_viewport_size(HW.pContext, float(RenderScreenWidth()), float(RenderScreenHeight()));
}

bool xrn_tiles_on() { return tiles_ready && !Device.m_SecondViewport.IsSVPFrame(); }

// once a frame: how much of their rays the passes may cast
void xrn_load_update()
{
	static u32 seen_samples = 0;
	static double seen_ms = 0;
	if (ps_r__realistic_budget <= 0.f)
	{
		g_xrn_load = 1.f;
		return;
	}
	const xrvk::Core* c = xrvk::core();
	const u32 n = c->gpu_samples;
	if (n < seen_samples) // counted from the start again
	{
		seen_samples = n;
		seen_ms = c->gpu_ms;
		return;
	}
	if (n - seen_samples < 8)
		return;
	const float ms = float((c->gpu_ms - seen_ms) / double(n - seen_samples));
	seen_samples = n;
	seen_ms = c->gpu_ms;
	// slowly, and with a gap between down and up, so that it does not swing
	if (ms > ps_r__realistic_budget)
		g_xrn_load = _max(g_xrn_load - .05f, .4f);
	else if (ms < ps_r__realistic_budget * .88f)
		g_xrn_load = _min(g_xrn_load + .02f, 1.f);
}

// before the frame is put together, main view only
void xrn_passes(CRenderTarget& T)
{
	if (!available(T))
	{
		ready = air_ready = tiles_ready = false;
		return;
	}
	tiles_pass(T);
	bounce_pass(T);
	air_resolve(T);
}

// Edges smoothed by several samples a pixel (xrn_msaa.h). The scene goes into targets of its own; everything after it finds
// the usual ones filled, as without MSAA. The view of a scope is drawn with one sample.
bool xrn_msaa_on() { return g_xrn_msaa > 1 && ShaderSet::active() && !Device.m_SecondViewport.IsSVPFrame(); }

ID3DDepthStencilView* xrn_scene_depth() { return xrn_msaa_on() && ms_depth ? ms_depth->pZRT : dlss::SceneDepth(); }

ID3DRenderTargetView* xrn_scene_velocity(CRenderTarget& T)
{
	return xrn_msaa_on() && ms_velocity ? ms_velocity->pRT : T.rt_ssfx_motion_vectors->pRT;
}

void xrn_msaa_prepare(CRenderTarget& T)
{
	if (!xrn_msaa_on() || !available(T))
		return;
	prepare();
	if (!ms_position)
	{
		const u32 w = T.rt_Position->dwWidth, h = T.rt_Position->dwHeight, n = g_xrn_msaa;
		ms_position.create(rt_ms_position, w, h, T.rt_Position->fmt, n);
		ms_color.create(rt_ms_color, w, h, (RImplementation.o.albedo_wo ? T.rt_Accumulator : T.rt_Color)->fmt, n);
		ms_heat.create(rt_ms_heat, w, h, T.rt_Heat->fmt, n);
		if (T.rt_ssfx_motion_vectors)
			ms_velocity.create(rt_ms_velocity, w, h, T.rt_ssfx_motion_vectors->fmt, n);
		ms_material.create(rt_ms_material, w, h, T.rt_Material->fmt, n);
		ms_depth.create(rt_ms_depth, w, h, D3DFMT_D24S8, n);
		Msg("* [realistic] MSAA %ux: samples for the scene, light once a pixel", n);
	}
	const FLOAT zero[4] = {0.f, 0.f, 0.f, 0.f};
	for (const ref_rt* t : {&ms_position, &ms_color, &ms_heat, &ms_velocity, &ms_material})
		if (*t)
			HW.pContext->ClearRenderTargetView((*t)->pRT, zero);
	HW.pContext->ClearDepthStencilView(ms_depth->pZRT, D3D_CLEAR_DEPTH | D3D_CLEAR_STENCIL, 1.f, 0);
}

// the targets of phase_scene_begin; false: the usual ones
bool xrn_msaa_bind(CRenderTarget& T)
{
	if (!xrn_msaa_on() || !ms_position)
		return false;
	T.u_setrt(ms_position, ms_color, ms_heat, ms_velocity, ms_depth->pZRT);
	RCache.set_RT(ms_material->pRT, 4);
	return true;
}

static void scene_targets(CRenderTarget& T)
{
	T.u_setrt(T.rt_Position, RImplementation.o.albedo_wo ? T.rt_Accumulator : T.rt_Color, T.rt_Heat, T.rt_ssfx_motion_vectors,
		dlss::SceneDepth());
	RCache.set_RT(T.rt_Material->pRT, 4);
}

// from the samples into the usual targets. early: what is drawn so far, for those who need it before the scene is complete
void xrn_msaa_resolve(CRenderTarget& T, bool early)
{
	if (!xrn_msaa_on() || !ms_position)
		return;
	xrvk::GpuPassScope gpu_pass("xrn_msaa");
	PIX_EVENT(xrn_msaa_resolve);
	if (!early) // an early one may have filled it
		HW.pContext->ClearDepthStencilView(dlss::SceneDepth(), D3D_CLEAR_DEPTH | D3D_CLEAR_STENCIL, 1.f, 0);
	scene_targets(T);
	RCache.set_CullMode(CULL_NONE);
	RCache.set_ColorWriteEnable();
	RCache.set_Stencil(TRUE, D3DCMP_ALWAYS, 0x01, 0xff, 0x7f, D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE, D3DSTENCILOP_KEEP);
	draw(T, pass_msaa_resolve, [] {});
	RCache.set_CullMode(CULL_CCW);
}

// over the finished frame, before bloom
void xrn_msaa_edges(CRenderTarget& T)
{
	if (!xrn_msaa_on() || !ms_position)
		return;
	xrvk::GpuPassScope gpu_pass("xrn_msaa");
	PIX_EVENT(xrn_msaa_edges);
	HW.pContext->CopyResource(T.rt_Generic_temp->pTexture->surface_peek(), T.rt_Generic_0->pTexture->surface_peek());
	T.u_setrt(T.rt_Generic_0, nullptr, nullptr, nullptr);
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);
	RCache.set_ColorWriteEnable(D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
	draw(T, pass_msaa_edges, [] {});
	RCache.set_ColorWriteEnable();
	RCache.set_CullMode(CULL_CCW);
}

void xrn_passes_release()
{
	sum_shader.destroy();
	xr_delete(sum_blender);
	water_shader.destroy();
	xr_delete(water_blender);
	for (u32 i = 0; i < shader_count; ++i)
	{
		shaders[i].destroy();
		xr_delete(blenders[i]);
	}
	for (ref_rt* t : targets)
		t->destroy();
	xr_delete(mist);
	ready = air_ready = tiles_ready = false;
	xrn_probes_release();
	xrn_sky_release();
	xrn_steps_release();
}
