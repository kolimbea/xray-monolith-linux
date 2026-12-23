#include "stdafx.h"
#pragma hdrstop

#pragma warning(push)
#pragma warning(disable:4995)
#include <d3dx9.h>
#pragma warning(pop)

#include "ResourceManager.h"
#include "RenderDimensions.h"
#include "blenders/Blender_Recorder.h"
#include "blenders/Blender.h"

#include "../../xrEngine/IGame_Persistent.h"
#include "../../xrEngine/xrn_breath.h"
#include "../../xrEngine/Environment.h"

extern float ps_r__realistic_cloud_shadows; // xrRender_console.cpp
#include "../../xrEngine/shader_bus.h"

#include "dxRenderDeviceRender.h"
#include "../../xrCore/ShaderSet.h"
#ifdef USE_DX11
#include "../xrRenderPC_R4/Dlss/DlssIntegration.h"
#endif

float xrn_daylight();

// matrices
#define	BIND_DECLARE(xf)	\
class cl_xform_##xf	: public R_constant_setup {	virtual void setup (R_constant* C) { RCache.xforms.set_c_##xf (C); } }; \
	static cl_xform_##xf	binder_##xf
BIND_DECLARE(w);
BIND_DECLARE(invw);
BIND_DECLARE(v);
BIND_DECLARE(p);
BIND_DECLARE(wv);
BIND_DECLARE(vp);
BIND_DECLARE(wvp);

BIND_DECLARE(v_prev);
BIND_DECLARE(p_prev);
BIND_DECLARE(wv_prev);
BIND_DECLARE(vp_prev);
BIND_DECLARE(wvp_prev);

#define DECLARE_TREE_BIND(c)	\
	class cl_tree_##c: public R_constant_setup	{virtual void setup(R_constant* C) {RCache.tree.set_c_##c(C);} };	\
	static cl_tree_##c	tree_binder_##c

DECLARE_TREE_BIND(m_xform_v);
DECLARE_TREE_BIND(m_xform);
DECLARE_TREE_BIND(consts);
DECLARE_TREE_BIND(wave);
DECLARE_TREE_BIND(wind);
DECLARE_TREE_BIND(c_scale);
DECLARE_TREE_BIND(c_bias);
DECLARE_TREE_BIND(c_sun);

class cl_hemi_cube_pos_faces : public R_constant_setup
{
	virtual void setup(R_constant* C) { RCache.hemi.set_c_pos_faces(C); }
};

static cl_hemi_cube_pos_faces binder_hemi_cube_pos_faces;

class cl_hemi_cube_neg_faces : public R_constant_setup
{
	virtual void setup(R_constant* C) { RCache.hemi.set_c_neg_faces(C); }
};

static cl_hemi_cube_neg_faces binder_hemi_cube_neg_faces;

class cl_material : public R_constant_setup
{
	virtual void setup(R_constant* C) { RCache.hemi.set_c_material(C); }
};

static cl_material binder_material;

extern Fvector4 g_xrn_flash; // xrEngine/thunderbolt.cpp
extern int ps_r__realistic_quality; // r4_rendertarget_xrn_passes.cpp
extern float g_xrn_load;
bool xrn_volume_on();
bool xrn_steps_on(); // r4_rendertarget_xrn_steps.cpp
bool xrn_sky_drawn(); // r4_rendertarget_xrn_sky.cpp
bool xrn_probes_on(); // r4_rendertarget_xrn_probes.cpp
Fvector4 xrn_probe_grid(u32 i);

// xrn_material (realistic shader set): metal, porosity, class / 7, foliage transmission of the pass's base
// texture, from the path conventions of the game's textures (folder and name parts). GAMMA textures carry no
// metal/porosity channels; this table is the one place that decides them.
// samples of a pixel of the scene with the realistic set (xrRenderPC_R4/r4_rendertarget_xrn_passes.cpp)
extern u32 g_xrn_msaa;
bool xrn_msaa_on();

namespace
{
struct xrn_material_rule
{
	const char* part; // substring of the lower-case texture path
	float metal, porosity;
	int cls; // 1 dielectric, 2 metal, 3 mineral, 4 wood, 5 soil, 6 foliage, 7 organic
	float transmission;
};
// first match wins: specific parts before folder names
const xrn_material_rule xrn_material_rules[] = {
	// the light model knows these two by their porosity (xrn_light.h)
	{"eyeball", 0.f, 0.f, 7, 0.f}, {"act_eye", 0.f, 0.f, 7, 0.f}, {"_eyes", 0.f, 0.f, 7, 0.f},
	{"_hair", 0.f, 0.2f, 7, 0.f}, {"\\hair", 0.f, 0.2f, 7, 0.f}, {"_beard", 0.f, 0.2f, 7, 0.f},
	// rusted steel: rough, partly dielectric
	{"rust", 0.35f, 0.55f, 2, 0.f}, {"_rja", 0.35f, 0.55f, 2, 0.f}, {"_rza", 0.35f, 0.55f, 2, 0.f}, {"rzhav", 0.35f, 0.55f, 2, 0.f},
	{"glass", 0.f, 0.f, 1, 0.f}, {"glas\\", 0.f, 0.f, 1, 0.f}, {"steklo", 0.f, 0.f, 1, 0.f}, {"wind\\", 0.f, 0.f, 1, 0.f},
	// foliage before the tree folders (trunks of the same folders are wood)
	{"frond", 0.f, 0.3f, 6, 0.6f}, {"_cap", 0.f, 0.3f, 6, 0.6f}, {"branch", 0.f, 0.3f, 6, 0.5f}, {"bush", 0.f, 0.3f, 6, 0.6f},
	{"listja", 0.f, 0.3f, 6, 0.6f}, {"leaf", 0.f, 0.3f, 6, 0.6f}, {"leaves", 0.f, 0.3f, 6, 0.6f}, {"grass", 0.f, 0.3f, 6, 0.5f},
	{"trava", 0.f, 0.3f, 6, 0.5f}, {"flora\\", 0.f, 0.3f, 6, 0.5f}, {"kust", 0.f, 0.3f, 6, 0.6f},
	{"trees", 0.f, 0.6f, 4, 0.f}, {"bark", 0.f, 0.6f, 4, 0.f}, {"kora", 0.f, 0.6f, 4, 0.f},
	{"mtl\\", 1.f, 0.1f, 2, 0.f}, {"metal", 1.f, 0.1f, 2, 0.f}, {"iron", 1.f, 0.1f, 2, 0.f}, {"steel", 1.f, 0.1f, 2, 0.f},
	{"zhelez", 1.f, 0.1f, 2, 0.f}, {"armatur", 1.f, 0.15f, 2, 0.f}, {"pipe", 1.f, 0.15f, 2, 0.f}, {"trub", 1.f, 0.15f, 2, 0.f},
	{"veh\\", 1.f, 0.15f, 2, 0.f}, {"wpn\\", 1.f, 0.05f, 2, 0.f}, {"wpn_", 1.f, 0.05f, 2, 0.f}, {"lamppost", 1.f, 0.15f, 2, 0.f},
	{"reshetk", 1.f, 0.15f, 2, 0.f}, {"grate", 1.f, 0.15f, 2, 0.f}, {"vishka", 1.f, 0.15f, 2, 0.f}, {"provod", 1.f, 0.1f, 2, 0.f},
	{"elec", 1.f, 0.15f, 2, 0.f}, {"kran", 1.f, 0.15f, 2, 0.f}, {"bochk", 1.f, 0.15f, 2, 0.f}, {"barrel", 1.f, 0.15f, 2, 0.f},
	{"wood", 0.f, 0.6f, 4, 0.f}, {"derev", 0.f, 0.6f, 4, 0.f}, {"doska", 0.f, 0.6f, 4, 0.f}, {"crate", 0.f, 0.6f, 4, 0.f},
	{"door\\", 0.f, 0.5f, 4, 0.f}, {"plank", 0.f, 0.6f, 4, 0.f},
	{"crete\\", 0.f, 0.8f, 3, 0.f}, {"beton", 0.f, 0.8f, 3, 0.f}, {"concrete", 0.f, 0.8f, 3, 0.f},
	{"brick", 0.f, 0.85f, 3, 0.f}, {"briks", 0.f, 0.85f, 3, 0.f}, {"kirpich", 0.f, 0.85f, 3, 0.f},
	{"ston\\", 0.f, 0.6f, 3, 0.f}, {"stone", 0.f, 0.6f, 3, 0.f}, {"kamni", 0.f, 0.6f, 3, 0.f}, {"asphalt", 0.f, 0.7f, 3, 0.f},
	{"asfalt", 0.f, 0.7f, 3, 0.f}, {"plaster", 0.f, 0.85f, 3, 0.f}, {"shtukatur", 0.f, 0.85f, 3, 0.f}, {"stupeni", 0.f, 0.7f, 3, 0.f},
	{"tile", 0.f, 0.3f, 3, 0.f}, {"plitk", 0.f, 0.3f, 3, 0.f}, {"roof", 0.f, 0.6f, 3, 0.f}, {"wall", 0.f, 0.8f, 3, 0.f},
	{"floor", 0.f, 0.6f, 3, 0.f}, {"build\\", 0.f, 0.75f, 3, 0.f},
	{"terrain\\", 0.f, 0.9f, 5, 0.f}, {"grnd\\", 0.f, 0.9f, 5, 0.f}, {"ground", 0.f, 0.9f, 5, 0.f}, {"mud", 0.f, 0.95f, 5, 0.f},
	{"dirt", 0.f, 0.9f, 5, 0.f}, {"sand", 0.f, 0.9f, 5, 0.f}, {"zemlya", 0.f, 0.9f, 5, 0.f}, {"musor", 0.f, 0.8f, 5, 0.f},
	{"act\\", 0.f, 0.5f, 7, 0.f}, {"cloth", 0.f, 0.7f, 7, 0.f}, {"fabric", 0.f, 0.7f, 7, 0.f}, {"skin", 0.f, 0.4f, 7, 0.f},
	{"monster", 0.f, 0.4f, 7, 0.f}, {"mutant", 0.f, 0.4f, 7, 0.f}, {"mattress", 0.f, 0.8f, 7, 0.f}, {"sheet", 0.f, 0.8f, 7, 0.f},
	{"paper", 0.f, 0.9f, 7, 0.f}, {"_bag", 0.f, 0.7f, 7, 0.f}, {"_bed", 0.f, 0.7f, 7, 0.f},
};

Fvector4 xrn_material_of(const char* name)
{
	string_path lower;
	xr_strcpy(lower, name);
	xr_strlwr(lower);
	for (const xrn_material_rule& r : xrn_material_rules)
		if (strstr(lower, r.part))
			return Fvector4().set(r.metal, r.porosity, float(r.cls) / 7.f, r.transmission);
	return Fvector4().set(0.f, 0.5f, 1.f / 7.f, 0.f);
}

// the base texture of a pass: the first real texture (not a render target, lightmap, bump or detail map)
const CTexture* xrn_base_texture(const STextureList* list)
{
	if (!list)
		return nullptr;
	for (const auto& slot : *list)
	{
		const CTexture* t = &*slot.second;
		if (!t || !t->cName.size())
			continue;
		const char* n = t->cName.c_str();
		if (n[0] == '$' || strstr(n, "_bump") || strstr(n, "lmap") || strstr(n, "detail\\") || strstr(n, "terrain_mask"))
			continue;
		return t;
	}
	return nullptr;
}

class cl_xrn_material : public R_constant_setup
{
	xrCriticalSection lock;
	// keyed by name: a shared_str keeps its entry alive, a texture pointer could be reused by another texture
	xr_map<shared_str, Fvector4> cache;

public:
	virtual void setup(R_constant* C) { RCache.set_c(C, material_of(xrn_base_texture(RCache.pass_textures))); }

	Fvector4 material_of(const CTexture* base)
	{
		Fvector4 v;
		if (!base)
			v.set(0.f, 0.5f, 1.f / 7.f, 0.f);
		else
		{
			xrCriticalSectionGuard guard(lock);
			auto it = cache.find(base->cName);
			if (it == cache.end())
			{
				it = cache.emplace(base->cName, xrn_material_of(base->cName.c_str())).first;
				// XR_XRN_MATERIAL_LOG=1: every base texture and its class once, to tune the rules
				static const bool log = getenv("XR_XRN_MATERIAL_LOG") != nullptr;
				if (log)
					Msg("[xrn material] %s -> class %d metal %.2f porosity %.2f", base->cName.c_str(),
					    int(it->second.z * 7.f + .5f), it->second.x, it->second.y);
			}
			v = it->second;
		}
		return v;
	}
};
cl_xrn_material binder_xrn_material;

// realistic set: what the names of the weathers in the sky tell, blended as the sky itself is. env.CurrentWeatherName
// is not enough: a script announces the next weather long before the sky begins to turn into it.
class xrn_sky_value
{
	typedef float (*of_name_fn)(const char* name);
	const of_name_fn of_name;
	const CEnvDescriptor* known[2] = {};
	float values[2] = {};

	float of(const CEnvironment& env, const CEnvDescriptor* D, u32 slot)
	{
		if (D == known[slot])
			return values[slot];
		for (const CEnvironment::EnvsMap* cycles : {&env.WeatherCycles, &env.WeatherFXs})
			for (const auto& cycle : *cycles)
				for (const CEnvDescriptor* it : cycle.second)
					if (it == D)
					{
						known[slot] = D;
						return values[slot] = of_name(cycle.first.size() ? cycle.first.c_str() : "");
					}
		return values[slot]; // not in a list (a script's own descriptor): as before
	}

public:
	explicit xrn_sky_value(of_name_fn fn) : of_name(fn) {}

	float get(const CEnvironment& env)
	{
		if (!env.Current[0] || !env.Current[1])
			return 0.f;
		const float a = of(env, env.Current[0], 0), b = of(env, env.Current[1], 1);
		return a + (b - a) * clampr(env.CurrentEnv->weight, 0.f, 1.f);
	}
};

// realistic set, cloud shadows (shaders_realistic/r3/xrn_sun.h): x = strength (r__realistic_cloud_shadows, times the
// dome clouds' intensity when the weather has them), y = cloud cover 0..1 for procedural shapes, or -1 - blend
// weight when the weather's dome cloud textures shape the shadows
class cl_xrn_clouds : public R_constant_setup
{
	// GAMMA's weathers draw clouds into the skybox (clouds_color 0, no clouds texture): the cover comes from the
	// weather's name, the only description of its sky; rain, storm and fog dim the sun themselves
	static float cover_for(const char* n)
	{
		if (strstr(n, "rain") || strstr(n, "storm") || strstr(n, "fog"))
			return 0.f;
		if (strstr(n, "cloudy"))
			return strstr(n, "dark") ? 0.85f : 0.7f;
		if (strstr(n, "partly"))
			return 0.45f;
		return strstr(n, "clear") ? 0.15f : 0.3f;
	}
	xrn_sky_value cover{cover_for};

	virtual void setup(R_constant* C)
	{
		CEnvironment& env = g_pGamePersistent->Environment();
		const CEnvDescriptorMixer& E = *env.CurrentEnv;
		float strength = ps_r__realistic_cloud_shadows, shape;
		if (E.clouds_color.w > 0.f)
		{
			strength *= E.clouds_color.w;
			shape = -1.f - E.weight;
		}
		else
			shape = cover.get(env);
		RCache.set_c(C, strength, shape, 0.f, 0.f);
	}
};
static cl_xrn_clouds binder_xrn_clouds;

// The real day sky (r4_rendertarget_xrn_sky.cpp) for a weather, by its name like the shadows above. A weather's clouds are
// painted into its sky box; only their kind is taken over
class xrn_sky_kind
{
	static bool has(const char* n, const char* what) { return strstr(n, what) != nullptr; }
	static float cover_for(const char* n)
	{
		if (has(n, "storm"))
			return 1.f;
		if (has(n, "rain"))
			return .97f;
		if (has(n, "cloudy"))
			return has(n, "dark") ? .9f : .72f;
		if (has(n, "fog"))
			return .8f;
		return has(n, "partly") ? .45f : has(n, "clear") ? .14f : .3f;
	}
	static float sheet_for(const char* n)
	{
		if (has(n, "storm"))
			return .5f;
		if (has(n, "rain") || has(n, "fog"))
			return .9f;
		if (has(n, "cloudy"))
			return has(n, "dark") ? .75f : .4f;
		return has(n, "partly") ? .1f : 0.f;
	}
	static float tower_for(const char* n) { return has(n, "storm") ? 1.f : 0.f; }
	// emissions, psi storms and cellars keep their own sky
	static float shown_for(const char* n)
	{
		return has(n, "blowout") || has(n, "psi") || has(n, "indoor") || has(n, "surge") ? 0.f : 1.f;
	}
	xrn_sky_value cover{cover_for}, sheet{sheet_for}, tower{tower_for}, shown{shown_for};
	Fvector2 carried = {0.f, 0.f};
	float seconds = 0.f;
	u32 frame = u32(-1);

public:
	Fvector4 sky, move;

	void update()
	{
		if (frame == Device.dwFrame)
			return;
		frame = Device.dwFrame;
		const CEnvironment& env = g_pGamePersistent->Environment();
		const CEnvDescriptorMixer& E = *env.CurrentEnv;
		sky.set(cover.get(env), sheet.get(env), tower.get(env), 0.f);
		sky.w = 1300.f - 500.f * sky.y + 3200.f * sky.z;
		// a kilometre up the wind is stronger than on the ground; summed up, a turn of it does not throw the clouds about
		const float speed = clampr(4.f + E.wind_velocity * .02f, 4.f, 25.f); // the weathers count in cm/s
		const float dt = _min(Device.fTimeDelta, .1f);
		carried.x += _sin(E.wind_direction) * speed * dt;
		carried.y += _cos(E.wind_direction) * speed * dt;
		seconds += dt;
		// all or nothing except while the weather or the day changes
		const float s = clampr(shown.get(env) * 2.f - 1.f, 0.f, 1.f);
		move.set(carried.x, carried.y, seconds, s * xrn_daylight());
	}
};
static xrn_sky_kind sky_kind;
class cl_xrn_cloud_sky : public R_constant_setup
{
	virtual void setup(R_constant* C) { sky_kind.update(); RCache.set_c(C, sky_kind.sky); }
};
static cl_xrn_cloud_sky binder_xrn_cloud_sky;
class cl_xrn_cloud_move : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		sky_kind.update();
		const Fvector4& m = sky_kind.move;
		RCache.set_c(C, m.x, m.y, m.z, xrn_sky_drawn() ? m.w : 0.f);
	}
};
static cl_xrn_cloud_move binder_xrn_cloud_move;

// realistic set (shaders_realistic/r3/xrn_overcast.h): x = how much of the sky is shut by clouds or fog, 0..1. An
// overcast sky sends the sun's light from everywhere. The weather's name decides: the sun and sky colours of the
// weathers do not tell (their ratio jumps from hour to hour).
class cl_xrn_overcast : public R_constant_setup
{
public:
	static float overcast_for(const char* n)
	{
		if (strstr(n, "storm") || strstr(n, "blowout")) // psi storms too: their sky is shut
			return 1.f;
		if (strstr(n, "rain"))
			return .95f;
		if (strstr(n, "cloudy"))
			return strstr(n, "dark") ? .9f : .75f;
		if (strstr(n, "fog"))
			return .7f;
		return strstr(n, "partly") ? .15f : 0.f;
	}
	static float indoor_for(const char* n) { return strstr(n, "indoor") ? 1.f : 0.f; }
	xrn_sky_value overcast{overcast_for}, indoor{indoor_for};

	// The night emissions' skies burn at the horizon, but the small copies of them that light the ground
	// (sky\af3_blowout\*_night#small) were made five times darker: how much of the sky is one of those, 0..1
	static float burning_night(const CEnvironment& env)
	{
		if (!env.Current[0] || !env.Current[1])
			return 0.f;
		const auto is = [](const CEnvDescriptor* D) {
			const char* n = D->sky_texture_name.c_str();
			return n && strstr(n, "blowout") && strstr(n, "_night") ? 1.f : 0.f;
		};
		const float a = is(env.Current[0]), b = is(env.Current[1]);
		return a + (b - a) * clampr(env.CurrentEnv->weight, 0.f, 1.f);
	}

	virtual void setup(R_constant* C)
	{
		CEnvironment& env = g_pGamePersistent->Environment();
		const float day = xrn_daylight();
		// at night lightning takes the moon's place for a moment and is far brighter than any moon of the weathers (0.1)
		const Fvector3& sun = env.CurrentEnv->sun_color;
		const float moon = (1.f - day) * clampr((.2f - _max(sun.x, _max(sun.y, sun.z))) / .08f, 0.f, 1.f);
		// y: the "sun" is the moon; z: day under the open sky (cellars have no time of day)
		RCache.set_c(C, _max(overcast.get(env), _min(env.CurrentEnv->rain_density * 1.5f, .95f)), moon,
			day * (1.f - indoor.get(env)), burning_night(env));
	}
};
static cl_xrn_overcast binder_xrn_overcast;

}

// realistic shader set: day by the clock, 0..1. Under rain and storm clouds the weathers' sun is as weak as their moon, or
// zero, all day. Their night begins at 21:00 and ends at 5:00.
void xrn_sky_weather(Fvector4& sky, Fvector4& move)
{
	sky_kind.update();
	sky = sky_kind.sky;
	move = sky_kind.move;
}

float xrn_daylight()
{
	const float hour = g_pGamePersistent->Environment().GetGameTime() / 3600.f;
	return clampr(_min(hour - 4.5f, (21.f - hour) * 2.f), 0.f, 1.f);
}

// realistic shader set: what soil, brick and asphalt have soaked up. Films and puddles dry with the engine's wetness, the
// dark damp in the pores goes three times slower and faster by day than at night. 0..1
extern Fvector3 ssfx_wetness_multiplier; // y: speed of drying
float xrn_damp()
{
	static float damp = 0.f;
	static u32 frame = u32(-1);
	const CEnvironment& env = g_pGamePersistent->Environment();
	if (!ShaderSet::active())
		return env.wetness_factor;
	if (frame != Device.dwFrame)
	{
		frame = Device.dwFrame;
		const float h = g_pGamePersistent->Environment().GetGameTime() / 3600.f;
		const float day = clampr(_sin((h - 6.f) / 14.f * PI), 0.f, 1.f);
		damp = _max(env.wetness_factor, damp - Device.fTimeDelta * ssfx_wetness_multiplier.y * (.2f + .25f * day) / 166.f);
	}
	return damp;
}

namespace
{
// x: dew, y: hoarfrost on what lies under the open sky, z: damp in the pores after rain, 0..1
class cl_xrn_frost : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		const CEnvironment& env = g_pGamePersistent->Environment();
		const float rain = clampr(env.CurrentEnv->rain_density * 3.f, 0.f, 1.f);
		const float t = xrn_air_temperature();
		const float cooling = xrn_night_cooling() * (1.f - .8f * binder_xrn_overcast.overcast.get(env)) * (1.f - rain);
		// the ground under a clear sky is some degrees colder than the air; in a hard frost it stays white all day
		const float frost = clampr((2.5f - t) / 4.f, 0.f, 1.f);
		RCache.set_c(C, cooling * (1.f - frost), _max(cooling * frost, .5f * clampr((-3.f - t) / 4.f, 0.f, 1.f)), xrn_damp(), 0.f);
	}
};
static cl_xrn_frost binder_xrn_frost;

// lightning (xrEngine/thunderbolt.cpp)
class cl_xrn_flash : public R_constant_setup
{
	virtual void setup(R_constant* C) { RCache.set_c(C, g_xrn_flash); }
};
static cl_xrn_flash binder_xrn_flash;

// samples of a pixel of the scene (xrn_msaa.h)
class cl_xrn_msaa : public R_constant_setup
{
	virtual void setup(R_constant* C) { RCache.set_c(C, xrn_msaa_on() ? float(g_xrn_msaa) : 1.f, 0.f, 0.f, 0.f); }
};
static cl_xrn_msaa binder_xrn_msaa;

#ifdef USE_DX11
class cl_xrn_quality : public R_constant_setup
{
	virtual void setup(R_constant* C) { RCache.set_c(C, (ps_r__realistic_quality - 1) * .5f, 0.f, 0.f, 0.f); }
};
static cl_xrn_quality binder_xrn_quality;

// xrn_noise.h
class cl_xrn_frame : public R_constant_setup
{
	virtual void setup(R_constant* C) { RCache.set_c(C, float(Device.dwFrame & 1023), g_xrn_load, float(Device.dwFrame & 1),
		(dlss::Active() || (!dlss::Configured() && ps_ssfx_taa.x > 0 && RImplementation.o.ssfx_taa)) && !Device.m_SecondViewport.IsSVPFrame() ? 1.f : 0.f); }
};
static cl_xrn_frame binder_xrn_frame;

// light probes (r4_rendertarget_xrn_probes.cpp)
class cl_xrn_probe_on : public R_constant_setup
{
	virtual void setup(R_constant* C) { RCache.set_c(C, xrn_probes_on() ? 1.f : 0.f, 0.f, 0.f, 0.f); }
};
static cl_xrn_probe_on binder_xrn_probe_on;
class cl_xrn_probe_grid : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_ca(C, 0, xrn_probe_grid(0));
		RCache.set_ca(C, 1, xrn_probe_grid(1));
	}
};
static cl_xrn_probe_grid binder_xrn_probe_grid;
// steps (shaders_realistic/r3/xrn_steps.h): the newest rings that are still running
struct xrn_rings
{
	Fvector4 ring[8];
	u32 count = 0, frame = u32(-1);
	void update()
	{
		if (frame == Device.dwFrame)
			return;
		frame = Device.dwFrame;
		count = 0;
		const u32 last = g_xrn_step_next, all = _min(last, xrn_step_count);
		for (u32 i = 0; i < all && count < 8; ++i)
		{
			const xrn_footstep& s = g_xrn_steps[(last - 1 - i) % xrn_step_count];
			const float age = Device.fTimeGlobal - s.born;
			if (age > 4.f)
				break;
			if (age >= 0.f && s.ring > 0.f && s.position.distance_to_sqr(Device.vCameraPosition) < 400.f)
				ring[count++].set(s.position.x, s.position.z, age, s.ring);
		}
	}
};
static xrn_rings rings;
class cl_xrn_steps_on : public R_constant_setup
{
	virtual void setup(R_constant* C) { rings.update(); RCache.set_c(C, xrn_steps_on() ? 1.f : 0.f, float(rings.count), 0.f, 0.f); }
};
static cl_xrn_steps_on binder_xrn_steps_on;
class cl_xrn_rings : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		rings.update();
		for (u32 i = 0; i < rings.count; ++i)
			RCache.set_ca(C, i, rings.ring[i]);
	}
};
static cl_xrn_rings binder_xrn_rings;
// 1 for all that is no tree or a near one; FTreeVisual::Render writes its own
class cl_xrn_tree_shown : public R_constant_setup
{
	virtual void setup(R_constant* C) { RCache.set_c(C, 1.f, 0.f, 0.f, 0.f); }
};
static cl_xrn_tree_shown binder_xrn_tree_shown;
class cl_xrn_volume_on : public R_constant_setup
{
	virtual void setup(R_constant* C) { RCache.set_c(C, xrn_volume_on() ? 1.f : 0.f, 0.f, 0.f, 0.f); }
};
static cl_xrn_volume_on binder_xrn_volume_on;
#endif
shared_str xrn_material_name;
}

// sorted draws set the constants before the textures and only when the program changes: the engine calls this
// after every texture change instead (CRender::apply_lmaterial); no-op for shaders without xrn_material
void xrn_apply_material(const CTexture* base)
{
	if (!xrn_material_name.size())
		xrn_material_name = "xrn_material";
	R_constant* C = RCache.get_c(xrn_material_name);
	if (!C)
		return;
	RCache.set_c(C, binder_xrn_material.material_of(base));
}

class cl_texgen : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		Fmatrix mTexgen;

#if defined(USE_DX10) || defined(USE_DX11)
		Fmatrix mTexelAdjust =
		{
			0.5f, 0.0f, 0.0f, 0.0f,
			0.0f, -0.5f, 0.0f, 0.0f,
			0.0f, 0.0f, 1.0f, 0.0f,
			0.5f, 0.5f, 0.0f, 1.0f
		};
#else	//	USE_DX10
		float _w = float(RDEVICE.dwWidth);
		float _h = float(RDEVICE.dwHeight);
		float o_w = (.5f / _w);
		float o_h = (.5f / _h);
		Fmatrix mTexelAdjust =
		{
			0.5f, 0.0f, 0.0f, 0.0f,
			0.0f, -0.5f, 0.0f, 0.0f,
			0.0f, 0.0f, 1.0f, 0.0f,
			0.5f + o_w, 0.5f + o_h, 0.0f, 1.0f
		};
#endif	//	USE_DX10

#if defined(USE_DX11)
		if (dlss::Active())
		{
			const auto jitter = dlss::RasterJitter();
			mTexelAdjust._41 += jitter.x / RenderScreenWidth();
			mTexelAdjust._42 += jitter.y / RenderScreenHeight();
		}
#endif
		mTexgen.mul(mTexelAdjust, RCache.xforms.m_wvp);

		RCache.set_c(C, mTexgen);
	}
};

static cl_texgen binder_texgen;

class cl_VPtexgen : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		Fmatrix mTexgen;

#if defined(USE_DX10) || defined(USE_DX11)
		Fmatrix mTexelAdjust =
		{
			0.5f, 0.0f, 0.0f, 0.0f,
			0.0f, -0.5f, 0.0f, 0.0f,
			0.0f, 0.0f, 1.0f, 0.0f,
			0.5f, 0.5f, 0.0f, 1.0f
		};
#else	//	USE_DX10
		float _w = float(RDEVICE.dwWidth);
		float _h = float(RDEVICE.dwHeight);
		float o_w = (.5f / _w);
		float o_h = (.5f / _h);
		Fmatrix mTexelAdjust =
		{
			0.5f, 0.0f, 0.0f, 0.0f,
			0.0f, -0.5f, 0.0f, 0.0f,
			0.0f, 0.0f, 1.0f, 0.0f,
			0.5f + o_w, 0.5f + o_h, 0.0f, 1.0f
		};
#endif	//	USE_DX10

#if defined(USE_DX11)
		if (dlss::Active())
		{
			const auto jitter = dlss::RasterJitter();
			mTexelAdjust._41 += jitter.x / RenderScreenWidth();
			mTexelAdjust._42 += jitter.y / RenderScreenHeight();
		}
#endif
		mTexgen.mul(mTexelAdjust, RCache.xforms.m_vp);

		RCache.set_c(C, mTexgen);
	}
};

static cl_VPtexgen binder_VPtexgen;

// fog
#ifndef _EDITOR
class cl_fog_plane : public R_constant_setup
{
	u32 marker;
	Fvector4 result;

	virtual void setup(R_constant* C)
	{
		if (marker != Device.dwFrame)
		{
			// Plane
			Fvector4 plane;
			Fmatrix& M = Device.mFullTransform;
			plane.x = -(M._14 + M._13);
			plane.y = -(M._24 + M._23);
			plane.z = -(M._34 + M._33);
			plane.w = -(M._44 + M._43);
			float denom = -1.0f / _sqrt(_sqr(plane.x) + _sqr(plane.y) + _sqr(plane.z));
			plane.mul(denom);

			// Near/Far
			float A = g_pGamePersistent->Environment().CurrentEnv->fog_near;
			float B = 1 / (g_pGamePersistent->Environment().CurrentEnv->fog_far - A);
			result.set(-plane.x * B, -plane.y * B, -plane.z * B, 1 - (plane.w - A) * B); // view-plane
		}
		RCache.set_c(C, result);
	}
};

static cl_fog_plane binder_fog_plane;

// fog-params
class cl_fog_params : public R_constant_setup
{
	u32 marker;
	Fvector4 result;

	virtual void setup(R_constant* C)
	{
		if (marker != Device.dwFrame)
		{
			// Near/Far
			float n = g_pGamePersistent->Environment().CurrentEnv->fog_near;
			float f = g_pGamePersistent->Environment().CurrentEnv->fog_far;
			float r = 1 / (f - n);
			result.set(-n * r, n, f, r);
		}
		RCache.set_c(C, result);
	}
};

static cl_fog_params binder_fog_params;

// fog-color
class cl_fog_color : public R_constant_setup
{
	u32 marker;
	Fvector4 result;

	virtual void setup(R_constant* C)
	{
		if (marker != Device.dwFrame)
		{
			CEnvDescriptor& desc = *g_pGamePersistent->Environment().CurrentEnv;
			result.set(desc.fog_color.x, desc.fog_color.y, desc.fog_color.z, desc.fog_density);
		}
		RCache.set_c(C, result);
	}
};

static cl_fog_color binder_fog_color;

// realistic shader set: wind comes in gusts, some seconds long with calmer air between them; the strength of the weather
// stays the mean
static float xrn_gust()
{
	if (!ShaderSet::active())
		return 1.f;
	static u32 frame = u32(-1);
	static float gust = 1.f;
	if (frame != Device.dwFrame)
	{
		frame = Device.dwFrame;
		const float t = Device.fTimeGlobal;
		const float n = _sin(t * .43f) * .45f + _sin(t * .71f + 1.3f) * .3f + _sin(t * .197f + 4.1f) * .25f;
		gust = 1.f + .55f * n + .25f * _max(n, 0.f);
	}
	return gust;
}

static class cl_wind_params : public R_constant_setup
{
	u32 marker;
	Fvector4 result;

	virtual void setup(R_constant* C)
	{
		if (marker != Device.dwFrame)
		{
			CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
			result.set(E.wind_direction, E.wind_velocity * xrn_gust(), 0.0f, 0.0f);
		}
		RCache.set_c(C, result);
	}
} binder_wind_params;

#endif


// times
class cl_times : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		float t = RDEVICE.fTimeGlobal;
		RCache.set_c(C, t, t * 10, t / 10, _sin(t));
	}
};

static cl_times binder_times;

// game time
class cl_game_times : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		float t = g_pGamePersistent->Environment().GetGameTime();
		RCache.set_c(C, t, t / DAY_LENGTH, t / (DAY_LENGTH / 24), floor(t / (DAY_LENGTH / 24)));
	}
};

static cl_game_times binder_game_times;

// eye-params
class cl_eye_P : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		Fvector& V = RDEVICE.vCameraPosition;
		RCache.set_c(C, V.x, V.y, V.z, 1);
	}
};
static cl_eye_P binder_eye_P;

// interpolated eye position (crookr scope parallax)
// We can improve this by clamping the magnitude of the travel here instead of in-shader. 
// it would fix the issue with the fog "sticking" when moving too far off center
extern float scope_fog_interp;
extern float scope_fog_travel;
class cl_eye_PL : public R_constant_setup
{
	Fvector tV;
	virtual void setup(R_constant* C)
	{
		Fvector& V = RDEVICE.vCameraPosition;
		tV = tV.lerp(tV, V, scope_fog_interp);

		RCache.set_c(C, tV.x, tV.y, tV.z, 1);
	}
};
static cl_eye_PL binder_eye_PL;

// eye-params
class cl_eye_D : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		Fvector& V = RDEVICE.vCameraDirection;
		RCache.set_c(C, V.x, V.y, V.z, 0);
	}
};
static cl_eye_D binder_eye_D;

// interpolated eye direction (crookr scope parallax)
class cl_eye_DL : public R_constant_setup
{
	Fvector tV;
	virtual void setup(R_constant* C)
	{
		Fvector& V = RDEVICE.vCameraDirection;
		tV = tV.lerp(tV, V, scope_fog_interp);

		RCache.set_c(C, tV.x, tV.y, tV.z, 0);
	}
};
static cl_eye_DL binder_eye_DL;

// eye-params
class cl_eye_N : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		Fvector& V = RDEVICE.vCameraTop;
		RCache.set_c(C, V.x, V.y, V.z, 0);
	}
};

static cl_eye_N binder_eye_N;


// fake scope params (crookr)
extern float scope_outerblur;
extern float scope_innerblur;
extern float scope_scrollpower;
extern float scope_brightness;
class cl_fakescope_params : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, scope_scrollpower, scope_innerblur, scope_outerblur, scope_brightness);
	}
};
static cl_fakescope_params binder_fakescope_params;

extern float scope_ca;
extern float scope_fog_attack;
extern float scope_fog_mattack;
//extern float scope_fog_travel;
class cl_fakescope_ca : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, scope_ca, scope_fog_attack, scope_fog_mattack, scope_fog_travel);
	}
};
static cl_fakescope_ca binder_fakescope_ca;

extern float scope_radius;
extern float scope_fog_radius;
extern float scope_fog_sharp;
//extern float scope_drift_amount;
class cl_fakescope_params3 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, scope_radius, scope_fog_radius, scope_fog_sharp, 0.0f);
	}
};
static cl_fakescope_params3 binder_fakescope_params3;

// Mark Switch
extern int ps_markswitch_current;
extern int ps_markswitch_count;
extern Fvector4 ps_markswitch_color;

static class markswitch_current : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_markswitch_current, 0, 0, 0);
	}
}    markswitch_current;

static class markswitch_count : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_markswitch_count, 0, 0, 0);
	}
}    markswitch_count;

static class markswitch_color : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_markswitch_color.x, ps_markswitch_color.y, ps_markswitch_color.z, ps_markswitch_color.w);
	}
}    markswitch_color;

// Shader 3D Scopes
extern Fvector4 ps_s3ds_param_1;
extern Fvector4 ps_s3ds_param_2;
extern Fvector4 ps_s3ds_param_3;
extern Fvector4 ps_s3ds_param_4;

static class s3ds_param_1 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_s3ds_param_1.x, ps_s3ds_param_1.y, ps_s3ds_param_1.z, ps_s3ds_param_1.w);
	}
}    s3ds_param_1;

static class s3ds_param_2 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_s3ds_param_2.x, ps_s3ds_param_2.y, ps_s3ds_param_2.z, ps_s3ds_param_2.w);
	}
}    s3ds_param_2;

static class s3ds_param_3 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_s3ds_param_3.x, ps_s3ds_param_3.y, ps_s3ds_param_3.z, ps_s3ds_param_3.w);
	}
}    s3ds_param_3;

static class s3ds_param_4 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_s3ds_param_4.x, ps_s3ds_param_4.y, ps_s3ds_param_4.z, ps_s3ds_param_4.w);
	}
}    s3ds_param_4;

// Reflex Sights
extern Fvector4 ps_reflex_param;

static class reflex_param : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_reflex_param.x, ps_reflex_param.y, ps_reflex_param.z, ps_reflex_param.w);
	}
}    reflex_param;

//--DSR-- SilencerOverheat_start
static class cl_silencer_glowing : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.hemi.set_c_glowing(C);
	}
} binder_silencer_glowing;
//--DSR-- SilencerOverheat_end

//--DSR-- HeatVision_start
extern float heat_vision_mode;
extern Fvector4 heat_vision_steps;
extern Fvector4 heat_vision_blurring;
extern Fvector4 heat_vision_args_1;
extern Fvector4 heat_vision_args_2;

static class cl_heatvision_hotness : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.hemi.set_c_hotness(C);
	}
} binder_heatvision_hotness;

static class cl_heatvision_steps : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_r2_heatvision, heat_vision_steps.x, heat_vision_steps.y, heat_vision_steps.z);
	}
} binder_heatvision_params1;

static class cl_heatvision_blurring : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, heat_vision_blurring.x, heat_vision_blurring.y, heat_vision_blurring.z, heat_vision_mode);
	}
} binder_heatvision_params2;

static class cl_heatvision_args1 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, heat_vision_args_1.x, heat_vision_args_1.y, heat_vision_args_1.z, heat_vision_args_1.w);
	}
} binder_heatvision_args1;

static class cl_heatvision_args2 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, heat_vision_args_2.x, heat_vision_args_2.y, heat_vision_args_2.z, heat_vision_args_2.w);
	}
} binder_heatvision_args2;

//--DSR-- HeatVision_end


#ifndef _EDITOR
// D-Light0
class cl_sun0_color : public R_constant_setup
{
	u32 marker;
	Fvector4 result;

	virtual void setup(R_constant* C)
	{
		if (marker != Device.dwFrame)
		{
			CEnvDescriptor& desc = *g_pGamePersistent->Environment().CurrentEnv;
			#if RENDER==R_R1 //Lumscale control for R1
				result.set(desc.sun_color.x * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.x, desc.sun_color.y * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.y, desc.sun_color.z * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.z, 0);
			#else
				extern float xrn_moonlight(); // dxEnvironmentRender.cpp
				const float k = xrn_moonlight();
				result.set(desc.sun_color.x * k, desc.sun_color.y * k, desc.sun_color.z * k, 0);
			#endif
		}
		RCache.set_c(C, result);
	}
};

static cl_sun0_color binder_sun0_color;

class cl_sun0_dir_w : public R_constant_setup
{
	u32 marker;
	Fvector4 result;

	virtual void setup(R_constant* C)
	{
		if (marker != Device.dwFrame)
		{
			CEnvDescriptor& desc = *g_pGamePersistent->Environment().CurrentEnv;
			result.set(desc.sun_dir.x, desc.sun_dir.y, desc.sun_dir.z, 0);
		}
		RCache.set_c(C, result);
	}
};

static cl_sun0_dir_w binder_sun0_dir_w;

class cl_sun0_dir_e : public R_constant_setup
{
	u32 marker;
	Fvector4 result;

	virtual void setup(R_constant* C)
	{
		if (marker != Device.dwFrame)
		{
			Fvector D;
			CEnvDescriptor& desc = *g_pGamePersistent->Environment().CurrentEnv;
			Device.mView.transform_dir(D, desc.sun_dir);
			D.normalize();
			result.set(D.x, D.y, D.z, 0);
		}
		RCache.set_c(C, result);
	}
};

static cl_sun0_dir_e binder_sun0_dir_e;

//
class cl_amb_color : public R_constant_setup
{
	u32 marker;
	Fvector4 result;

	virtual void setup(R_constant* C)
	{
		if (marker != Device.dwFrame)
		{
			CEnvDescriptorMixer& desc = *g_pGamePersistent->Environment().CurrentEnv;
			result.set(desc.ambient.x, desc.ambient.y, desc.ambient.z, desc.weight);
		}
		RCache.set_c(C, result);
	}
};

static cl_amb_color binder_amb_color;

class cl_hemi_color : public R_constant_setup
{
	u32 marker;
	Fvector4 result;

	virtual void setup(R_constant* C)
	{
		if (marker != Device.dwFrame)
		{
			CEnvDescriptor& desc = *g_pGamePersistent->Environment().CurrentEnv;
			result.set(desc.hemi_color.x, desc.hemi_color.y, desc.hemi_color.z, desc.hemi_color.w);
		}
		RCache.set_c(C, result);
	}
};

static cl_hemi_color binder_hemi_color;

class cl_sky_color : public R_constant_setup
{
	u32 marker;
	Fvector4 result;

	virtual void setup(R_constant* C)
	{
		if (marker != Device.dwFrame)
		{
			CEnvDescriptor& desc = *g_pGamePersistent->Environment().CurrentEnv;
			result.set(desc.sky_color.x, desc.sky_color.y, desc.sky_color.z, desc.sky_rotation);
		}
		RCache.set_c(C, result);
	}
};
static cl_sky_color binder_sky_color;
#endif

static class cl_screen_res : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, (float)RenderScreenWidth(), (float)RenderScreenHeight(), 1.0f / (float)RenderScreenWidth(),
		             1.0f / (float)RenderScreenHeight());
	}
} binder_screen_res;

static class cl_screen_params : public R_constant_setup
{
	Fvector4 result;

	virtual void setup(R_constant* C)
	{
		float fov = float(Device.fFOV);
		float aspect = float(Device.fASPECT);
		result.set(fov, aspect, tan(deg2rad(fov) / 2), g_pGamePersistent->Environment().CurrentEnv->far_plane * 0.75f);
		RCache.set_c(C, result);
	}
};

static cl_screen_params binder_screen_params;

static class cl_hud_params : public R_constant_setup //--#SM+#--
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, g_pGamePersistent->m_pGShaderConstants->hud_params);
	}
}	binder_hud_params;

static class cl_hud_fov_params : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, g_pGamePersistent->m_pGShaderConstants->hud_fov_params);
	}
}	binder_hud_fov_params;

static class cl_script_params : public R_constant_setup //--#SM+#--
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, g_pGamePersistent->m_pGShaderConstants->m_script_params);
	}
}	binder_script_params;

static class cl_blend_mode : public R_constant_setup //--#SM+#--
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, g_pGamePersistent->m_pGShaderConstants->m_blender_mode);
	}
}	binder_blend_mode;

static class cl_rain_params : public R_constant_setup
{
	u32 marker;
	Fvector4 result;

	virtual void setup(R_constant* C)
	{
		float rainDensity = g_pGamePersistent->Environment().CurrentEnv->rain_density;
		float rainWetness = g_pGamePersistent->Environment().wetness_factor;

		RCache.set_c(C, rainDensity, rainWetness, 0.0f, 0.0f);
	}
} binder_rain_params;

static class cl_actor_params : public R_constant_setup
{
	u32 marker;
	Fvector4 result;

	virtual void setup(R_constant* C)
	{
		float actorHealth = g_pGamePersistent->actor_data.health;
		float actorStamina = g_pGamePersistent->actor_data.stamina;
		float actorBleeding = g_pGamePersistent->actor_data.bleeding;
		int actorHelmet = g_pGamePersistent->actor_data.helmet;

		RCache.set_c(C, actorHealth, actorStamina, actorBleeding, actorHelmet);
	}
} binder_actor_data;

static class cl_inv_v : public R_constant_setup
{
	u32	marker;

	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, Device.mInvView);
	}
} binder_inv_v;

// SSS 24 temporal AO/IL/SSS (screenspace_docc.h): previous view space -> current view space, to find pixels the
// reprojection uncovered. Bound by the SSS 24 engines (CnRJay's); without it the matrix reads 0.
static class cl_prev_to_curr : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		Fmatrix inv_prev;
		inv_prev.invert(Device.mView_prev);
		Fmatrix prev_to_curr;
		prev_to_curr.mul_43(RCache.xforms.m_v, inv_prev);
		RCache.set_c(C, prev_to_curr);
	}
} binder_prev_to_curr;

static class pp_image_corrections : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_r2_img_exposure, ps_r2_img_gamma, ps_r2_img_saturation, 1);
	}
} pp_image_corrections;

static class pp_color_grading : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_r2_img_cg.x, ps_r2_img_cg.y, ps_r2_img_cg.z, 1);
	}
} pp_color_grading;

static class cl_pda_params : public R_constant_setup
{
	u32 marker;
	Fvector4 result;

	virtual void setup(R_constant* C)
	{
		float pda_factor = g_pGamePersistent->pda_shader_data.pda_display_factor;
		float pda_psy_factor = g_pGamePersistent->pda_shader_data.pda_psy_influence;
		float pda_display_brightness = g_pGamePersistent->pda_shader_data.pda_displaybrightness;
		RCache.set_c(C, pda_factor, pda_psy_factor, pda_display_brightness, 0.0f);
	}

} binder_pda_params;

static class cl_near_far_plane : public R_constant_setup
{
	Fvector4 result;

	virtual void setup(R_constant* C)
	{
		float nearPlane = float(VIEWPORT_NEAR);
		float farPlane = g_pGamePersistent->Environment().CurrentEnv->far_plane;
		result.set(nearPlane, farPlane, 0, 0);
		RCache.set_c(C, result);
	}
} binder_near_far_plane;

// Screen Space Shaders Stuff
extern Fvector4 ps_ssfx_floravariation;
extern Fvector4 ps_ssfx_fog;
extern Fvector4 ps_ssfx_motionblur;

extern Fvector4 ps_ssfx_pom;
extern Fvector4 ps_ssfx_terrain_pom;
extern float ps_r4_puddle_level_scale;

extern Fvector4 ps_ssfx_bloom_1;
extern Fvector4 ps_ssfx_bloom_2;
extern Fvector4 ps_ssfx_il_setup1;

extern float ps_ssfx_hud_hemi;
extern Fvector4 ps_ssfx_il;
extern Fvector4 ps_ssfx_il_setup1;
extern Fvector4 ps_ssfx_ao;
extern Fvector4 ps_ssfx_ao_setup1;
extern Fvector4 ps_ssfx_water;
extern Fvector4 ps_ssfx_water_setup1;
extern Fvector4 ps_ssfx_water_setup2;

extern Fvector4 ps_ssfx_volumetric;
extern Fvector4 ps_ssfx_ssr_2;
extern Fvector4 ps_ssfx_terrain_offset;

extern Fvector3 ps_ssfx_shadow_bias;
extern Fvector4 ps_ssfx_lut;
extern Fvector4 ps_ssfx_wind_grass;
extern Fvector4 ps_ssfx_wind_trees;

extern Fvector4 ps_ssfx_florafixes_1;
extern Fvector4 ps_ssfx_florafixes_2;

extern float ps_ssfx_gloss_factor;
extern Fvector3 ps_ssfx_gloss_minmax;

extern Fvector4 ps_ssfx_wetsurfaces_1;
extern Fvector4 ps_ssfx_wetsurfaces_2;

extern int ps_ssfx_is_underground;
extern Fvector4 ps_ssfx_lightsetup_1;
extern Fvector4 ps_ssfx_hud_drops_1;
extern Fvector4 ps_ssfx_hud_drops_2;
extern Fvector4 ps_ssfx_blood_decals;
extern Fvector4 ps_ssfx_wpn_dof_1;
extern float ps_ssfx_wpn_dof_2;
extern Fvector4 ps_ssfx_flowmap_setup;

//Sneaky debug stuff
extern Fvector4 ps_dev_param_1;
extern Fvector4 ps_dev_param_2;
extern Fvector4 ps_dev_param_3;
extern Fvector4 ps_dev_param_4;
extern Fvector4 ps_dev_param_5;
extern Fvector4 ps_dev_param_6;
extern Fvector4 ps_dev_param_7;
extern Fvector4 ps_dev_param_8;

static class dev_param_1 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_dev_param_1.x, ps_dev_param_1.y, ps_dev_param_1.z, ps_dev_param_1.w);
	}
}    dev_param_1;

static class dev_param_2 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_dev_param_2.x, ps_dev_param_2.y, ps_dev_param_2.z, ps_dev_param_2.w);
	}
}    dev_param_2;

static class dev_param_3 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_dev_param_3.x, ps_dev_param_3.y, ps_dev_param_3.z, ps_dev_param_3.w);
	}
}    dev_param_3;

static class dev_param_4 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_dev_param_4.x, ps_dev_param_4.y, ps_dev_param_4.z, ps_dev_param_4.w);
	}
}    dev_param_4;

static class dev_param_5 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_dev_param_5.x, ps_dev_param_5.y, ps_dev_param_5.z, ps_dev_param_5.w);
	}
}    dev_param_5;

static class dev_param_6 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_dev_param_6.x, ps_dev_param_6.y, ps_dev_param_6.z, ps_dev_param_6.w);
	}
}    dev_param_6;

static class dev_param_7 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_dev_param_7.x, ps_dev_param_7.y, ps_dev_param_7.z, ps_dev_param_7.w);
	}
}    dev_param_7;

static class dev_param_8 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_dev_param_8.x, ps_dev_param_8.y, ps_dev_param_8.z, ps_dev_param_8.w);
	}
}    dev_param_8;

static class ssfx_wpn_dof_1 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_wpn_dof_1.x, ps_ssfx_wpn_dof_1.y, ps_ssfx_wpn_dof_1.z, ps_ssfx_wpn_dof_1.w);
	}
}    ssfx_wpn_dof_1;

static class ssfx_wpn_dof_2 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_wpn_dof_2, 0, 0, 0);
	}
}    ssfx_wpn_dof_2;

static class ssfx_flowmap_setup : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_flowmap_setup);
	}
}    ssfx_flowmap_setup;

static class ssfx_blood_decals : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_blood_decals);
	}
}    ssfx_blood_decals;

static class ssfx_hud_drops_1 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_hud_drops_1);
	}
}    ssfx_hud_drops_1;

static class ssfx_hud_drops_2 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_hud_drops_2);
	}
}    ssfx_hud_drops_2;

static class ssfx_lightsetup_1 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_lightsetup_1);
	}
}    ssfx_lightsetup_1;

static class ssfx_is_underground : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_is_underground, 0, 0, 0);
	}
}    ssfx_is_underground;

static class ssfx_wetsurfaces_1 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_wetsurfaces_1);
	}
}    ssfx_wetsurfaces_1;

static class ssfx_wetsurfaces_2 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_wetsurfaces_2);
	}
}    ssfx_wetsurfaces_2;

static class ssfx_gloss : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_gloss_minmax.x, ps_ssfx_gloss_minmax.y, ps_ssfx_gloss_factor, 0);
	}
}    ssfx_gloss;

static class ssfx_florafixes_1 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_florafixes_1);
	}
}    ssfx_florafixes_1;

static class ssfx_florafixes_2 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_florafixes_2);
	}
}    ssfx_florafixes_2;

static class ssfx_wind_grass : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_wind_grass);
	}
}    ssfx_wind_grass;

static class ssfx_wind_trees : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_wind_trees);
	}
}    ssfx_wind_trees;

static class ssfx_wind_anim : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, g_pGamePersistent->Environment().wind_anim);
	}
}    ssfx_wind_anim;

static class ssfx_wind_anim_prev : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, Device.wind_anim_prev);
	}
}    ssfx_wind_anim_prev;

static class ssfx_lut : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_lut);
	}
}    ssfx_lut;

static class ssfx_shadow_bias : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_shadow_bias.x, ps_ssfx_shadow_bias.y, 0, 0);
	}
}    ssfx_shadow_bias;

// SSS 24's shadow.h reads the shadow map size here instead of the SMAP_size define, so that cascades can
// have their own sizes (ssfx_cascades_resolution in its engine). Without per-cascade sizes every shadow
// map of this renderer has the size the shaders are compiled for.
static class ssfx_smap_res : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		const float size = float(RImplementation.o.smapsize);
		RCache.set_c(C, size, size, 1.f / size, 1.f / size);
	}
}    ssfx_smap_res;

static class ssfx_terrain_offset : public R_constant_setup
{
	virtual void setup(R_constant * C)
	{
		RCache.set_c(C, ps_ssfx_terrain_offset);
	}
}    ssfx_terrain_offset;

static class ssfx_ssr_2 : public R_constant_setup
{
	virtual void setup(R_constant * C)
	{
		RCache.set_c(C, ps_ssfx_ssr_2);
	}
}    ssfx_ssr_2;

static class ssfx_volumetric : public R_constant_setup
{
	virtual void setup(R_constant * C)
	{
		RCache.set_c(C, ps_ssfx_volumetric);
	}
}    ssfx_volumetric;

static class ssfx_water : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		// the water passes clamp the resolution scale to 1 (a scale below 1 would need a target larger than the
		// screen): the shaders scale their texture coordinates by the same value, so they get the clamped one
		Fvector4 water = ps_ssfx_water;
		water.x = _max(water.x, 1.0f);
		RCache.set_c(C, water);
	}
}    ssfx_water;

static class ssfx_water_setup1 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_water_setup1);
	}
}    ssfx_water_setup1;

static class ssfx_water_setup2 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_water_setup2);
	}
}    ssfx_water_setup2;

static class ssfx_ao : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		// .x is the AO res divisor; match the [1, 8] clamp phase_ssfx_ao renders with
		Fvector4 v = ps_ssfx_ao;
		v.x = clampr(v.x, 1.0f, 8.0f);
		RCache.set_c(C, v);
	}
}    ssfx_ao;

static class ssfx_ao_setup1 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_ao_setup1);
	}
}    ssfx_ao_setup1;

static class ssfx_il : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		// .x is the IL res divisor; match the [1, 8] clamp phase_ssfx_il renders with
		Fvector4 v = ps_ssfx_il;
		v.x = clampr(v.x, 1.0f, 8.0f);
		RCache.set_c(C, v);
	}
}    ssfx_il;

static class ssfx_il_setup1 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_il_setup1);
	}
}    ssfx_il_setup1;

static class ssfx_hud_hemi : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_hud_hemi, 0, 0, 0);
	}
}    ssfx_hud_hemi;

static class ssfx_issvp : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, Device.m_SecondViewport.IsSVPFrame(), 0, 0, 0);
	}
}    ssfx_issvp;

static class ssfx_bloom_1 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		Fvector4 BloomSetup = { 0,0,0,0 };
		if (ps_ssfx_bloom_use_presets)
		{
			BloomSetup.x = g_pGamePersistent->Environment().CurrentEnv->bloom_threshold;
			BloomSetup.y = g_pGamePersistent->Environment().CurrentEnv->bloom_exposure;
			BloomSetup.w = g_pGamePersistent->Environment().CurrentEnv->bloom_sky_intensity;
		}
		else
		{
			BloomSetup.x = ps_ssfx_bloom_1.x;
			BloomSetup.y = ps_ssfx_bloom_1.y;
			BloomSetup.w = ps_ssfx_bloom_1.w;
		}

		RCache.set_c(C, BloomSetup);
	}
}    ssfx_bloom_1;

static class ssfx_bloom_2 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_bloom_2);
	}
}    ssfx_bloom_2;

static class ssfx_terrain_pom : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_terrain_pom.x, ps_ssfx_terrain_pom.y, ps_ssfx_terrain_pom.z,
			ps_ssfx_terrain_pom.w * ps_r4_puddle_level_scale);
	}
}    ssfx_terrain_pom;

static class ssfx_pom : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_pom);
	}
}    ssfx_pom;

static class ssfx_jitter : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		float JitterX = 0;
		float JitterY = 0;

#if defined(USE_DX11)
		if (ps_ssfx_taa.x > 0 && RImplementation.o.ssfx_taa)
		{
			static Fvector2 TAA_Offset[4] = 
			{
				{  0.0f, -1.0f },
				{ -1.0f,  0.0f },
				{  1.0f,  0.0f },
				{  0.0f,  1.0f }
			};

			JitterX = TAA_Offset[ Device.dwFrame % 4 ].x / Device.dwWidth;
			JitterY = TAA_Offset[ Device.dwFrame % 4 ].y / Device.dwHeight;
		}
		if (dlss::Configured())
		{
			const auto jitter = dlss::ClipJitter(dlss::RasterJitter(), {dlss::RenderWidth(), dlss::RenderHeight()});
			RCache.set_c(C, jitter.x, jitter.y, 0.0f, 0.0f);
			return;
		}
#endif

		RCache.set_c(C, JitterX * ps_ssfx_taa.y, JitterY * ps_ssfx_taa.y, ps_ssfx_taa.x, ps_ssfx_taa.w);

	}
}    ssfx_jitter;

#if defined(USE_DX11)
static class dlss_params : public R_constant_setup
{
    void setup(R_constant* C) override
    {
        RCache.set_c(C, dlss::Active() ? 1.0f : 0.0f, float(dlss::RenderWidth()), float(dlss::RenderHeight()), 0.0f);
    }
} binder_dlss_params;
// SSS 24's constant, read by Atmospherics RC8.1 to pick temporal dither:
// upscaler (0 none, 1 FSR, 2 DLSS), render scale.
static class ssfx_upscaling_setup : public R_constant_setup
{
    void setup(R_constant* C) override
    {
        const unsigned kind = dlss::UpscalerKind();
        const float scale = kind ? float(dlss::RenderWidth()) / float(Device.dwWidth) : 1.0f;
        RCache.set_c(C, float(kind), scale, 0.0f, 0.0f);
    }
} binder_ssfx_upscaling_setup;
static class dlss_temporal_jitter : public R_constant_setup
{
    void setup(R_constant* C) override
    {
        const auto current = dlss::RasterJitter();
        const auto previous = dlss::PreviousRasterJitter();
        const float width = float(dlss::RenderWidth()), height = float(dlss::RenderHeight());
        RCache.set_c(C, current.x / width, current.y / height, previous.x / width, previous.y / height);
    }
} binder_dlss_temporal_jitter;
#endif

static class ssfx_fTimeDelta : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, Device.fTimeDelta, (float)Device.dwFrame, 0, 0);
	}
}    ssfx_fTimeDelta;

static class ssfx_motionblur : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_motionblur);
	}
}    ssfx_motionblur;

static class ssfx_fog : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_fog);
	}
}    ssfx_fog;

static class ssfx_floravariation : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, ps_ssfx_floravariation);
	}
}    ssfx_floravariation;

/* --- HDR10 parameters --- */
extern float ps_r4_hdr10_whitepoint_nits;
extern float ps_r4_hdr10_ui_nits;
extern float ps_r4_hdr10_pda_intensity;
extern int   ps_r4_hdr10_pda;
extern int   ps_r4_hdr10_on;

extern int   ps_r4_hdr10_colorspace;
extern int   ps_r4_hdr10_tonemapper;
extern int   ps_r4_hdr10_tonemap_mode;
extern float ps_r4_hdr10_exposure;
extern float ps_r4_hdr10_contrast;
extern float ps_r4_hdr10_contrast_middle_gray;
extern float ps_r4_hdr10_saturation;
extern float ps_r4_hdr10_brightness;
extern float ps_r4_hdr10_gamma;
extern float ps_r4_hdr10_ui_saturation;

extern int   ps_r4_hdr10_bloom_on;
extern float ps_r4_hdr10_bloom_blur_scale;
extern float ps_r4_hdr10_bloom_intensity;

extern float    ps_r4_hdr10_flare_threshold;
extern float    ps_r4_hdr10_flare_power;
extern int      ps_r4_hdr10_flare_ghosts;
extern float    ps_r4_hdr10_flare_ghost_dispersal;
extern float    ps_r4_hdr10_flare_center_falloff;
extern float    ps_r4_hdr10_flare_halo_scale;
extern float    ps_r4_hdr10_flare_halo_ca;
extern float    ps_r4_hdr10_flare_ghost_ca;
extern float    ps_r4_hdr10_flare_blur_scale;
extern float    ps_r4_hdr10_flare_ghost_intensity;
extern float    ps_r4_hdr10_flare_halo_intensity;
extern Fvector3 ps_r4_hdr10_flare_lens_color;

extern int   ps_r4_hdr10_sun_on;
extern float ps_r4_hdr10_sun_intensity;
extern float ps_r4_hdr10_sun_inner_radius;
extern float ps_r4_hdr10_sun_outer_radius;
extern float ps_r4_hdr10_sun_dawn_begin;
extern float ps_r4_hdr10_sun_dawn_end;
extern float ps_r4_hdr10_sun_dusk_begin;
extern float ps_r4_hdr10_sun_dusk_end;

#define DECL_BINDER4F(name, x, y, z, w) \
	static class cl_##name : public R_constant_setup \
	{ \
		virtual void setup(R_constant* C) \
		{ \
			RCache.set_c( \
				C, \
				(float)(x), (float)(y), (float)(z), (float)(w) \
			); \
		} \
	} name

#if RENDER == R_R4
#define HDR10_ON (RImplementation.o.dx11_hdr10)
#else
#define HDR10_ON (0)
#endif

DECL_BINDER4F( binder_hdr10_parameters1,
	ps_r4_hdr10_whitepoint_nits,
	ps_r4_hdr10_ui_nits / ps_r4_hdr10_whitepoint_nits,
	HDR10_ON,
	ps_r4_hdr10_pda
);

DECL_BINDER4F( binder_hdr10_parameters2,
	ps_r4_hdr10_colorspace,
	ps_r4_hdr10_pda_intensity,
	1u << ps_r4_hdr10_tonemapper,
	ps_r4_hdr10_tonemap_mode
);

DECL_BINDER4F( binder_hdr10_parameters3,
	ps_r4_hdr10_exposure,
	ps_r4_hdr10_contrast + 1.0f,
	ps_r4_hdr10_saturation + 1.0f,
	ps_r4_hdr10_contrast_middle_gray
);

DECL_BINDER4F( binder_hdr10_parameters4,
	ps_r4_hdr10_bloom_on,
	ps_r4_hdr10_bloom_blur_scale,
	ps_r4_hdr10_bloom_intensity,
	ps_r4_hdr10_sun_intensity
);

DECL_BINDER4F( binder_hdr10_parameters5,
	ps_r4_hdr10_sun_dawn_begin,
	ps_r4_hdr10_sun_dawn_end,
	ps_r4_hdr10_sun_dusk_begin,
	ps_r4_hdr10_sun_dusk_end
);

DECL_BINDER4F( binder_hdr10_parameters6,
	ps_r4_hdr10_brightness,
	1.0f / ps_r4_hdr10_gamma,
	ps_r4_hdr10_flare_threshold,
	ps_r4_hdr10_flare_power
);

DECL_BINDER4F( binder_hdr10_parameters7,
	ps_r4_hdr10_flare_ghosts,
	ps_r4_hdr10_flare_ghost_dispersal,
	ps_r4_hdr10_flare_center_falloff,
	ps_r4_hdr10_flare_halo_scale
);

DECL_BINDER4F( binder_hdr10_parameters8,
	ps_r4_hdr10_flare_halo_ca,
	ps_r4_hdr10_flare_ghost_ca,
	ps_r4_hdr10_flare_blur_scale,
	ps_r4_hdr10_ui_saturation + 1.0f
);

DECL_BINDER4F( binder_hdr10_parameters9,
	ps_r4_hdr10_flare_ghost_intensity,
	ps_r4_hdr10_flare_halo_intensity,
	ps_r4_hdr10_sun_inner_radius,
	ps_r4_hdr10_sun_outer_radius
);

DECL_BINDER4F( binder_hdr10_parameters10,
	ps_r4_hdr10_flare_lens_color.x,
	ps_r4_hdr10_flare_lens_color.y,
	ps_r4_hdr10_flare_lens_color.z,
	ps_r4_hdr10_sun_on
);
/* --- HDR10 Parameters --- */

extern Fvector4 ps_vignette_control;
static class vignette_control : public R_constant_setup
{
	virtual void setup(R_constant *C)
	{
		RCache.set_c(C, ps_vignette_control.x, ps_vignette_control.y, ps_vignette_control.z, ps_vignette_control.w);
	}
} vignette_control;

class bus_binder : public R_constant_setup
{
	ShaderBus::lane* lane;

public:
	bus_binder(ShaderBus::lane* l) : lane(l)
	{
	}

	virtual void setup(R_constant* C)
	{
		lane->bound_frame = Device.dwFrame;
		RCache.set_c(C, lane->bound.x, lane->bound.y, lane->bound.z, lane->bound.w);
	}
};

// one binder per lane so the pass table dedup, which compares handler pointers, still matches
static xr_vector<bus_binder*> bus_binders;

// writes the lane's value on a table switch, each drawn object then writes its own
class bus_object_binder : public R_constant_setup
{
	ShaderBus::lane* lane;

public:
	bus_object_binder(ShaderBus::lane* l) : lane(l)
	{
	}

	virtual void setup(R_constant* C)
	{
		lane->bound_frame = Device.dwFrame;
		RCache.bus_object.map(C, lane);
	}
};

static xr_vector<bus_object_binder*> bus_object_binders;

#if defined(USE_DX10) || defined(USE_DX11)
// copies every bound row, the setter zeroes declared rows past the last one set
class bus_row_binder : public R_constant_setup
{
	ShaderBus::lane* lane;

public:
	bus_row_binder(ShaderBus::lane* l) : lane(l)
	{
	}

	virtual void setup(R_constant* C)
	{
		lane->bound_frame = Device.dwFrame;
		if (lane->rows_bound.empty())
			RCache.set_c_bytes(C, &lane->bound, sizeof(Fvector4));
		else
			RCache.set_c_bytes(C, &lane->rows_bound.front(), u32(lane->rows_bound.size() * sizeof(Fvector4)));
	}
};

static xr_vector<bus_row_binder*> bus_row_binders;
#endif

static const u32 bus_stages[] = { RC_dest_pixel, RC_dest_vertex, RC_dest_geometry, RC_dest_hull, RC_dest_domain, RC_dest_compute };

// declared size in 16 byte rows, the largest over every stage
static u32 bus_rows(R_constant* C)
{
	u32 rows = 1;
	for (u32 i = 0; i < sizeof(bus_stages) / sizeof(bus_stages[0]); ++i)
		if (C->destination & bus_stages[i])
			rows = _max(rows, (C->get_load(bus_stages[i]).size + 15) / 16);
	return rows;
}

// the vector binder serves a constant only where every stage declares one float to float4
static bool bus_fits_vector(R_constant* C)
{
	for (u32 i = 0; i < sizeof(bus_stages) / sizeof(bus_stages[0]); ++i)
	{
		if (!(C->destination & bus_stages[i]))
			continue;

		const R_constant_load& L = C->get_load(bus_stages[i]);
		if (L.cls != RC_1x1 && L.cls != RC_1x2 && L.cls != RC_1x3 && L.cls != RC_1x4)
			return false;
		if (L.size > sizeof(Fvector4))
			return false;
	}
	return true;
}

#if defined(USE_DX10) || defined(USE_DX11)
void bus_alias(LPSTR out, u32 size, LPCSTR id, bool buffer, bool uint_rows);

// a slot past its stage's texture count would write past the backend's per-stage arrays
bool bus_slot_fits(u32 slot)
{
	if (slot < CTexture::rstVertex)
		return slot < CBackend::mtMaxPixelShaderTextures;
	if (slot < CTexture::rstGeometry)
		return slot - CTexture::rstVertex < CBackend::mtMaxVertexShaderTextures;
#ifdef USE_DX11
	if (slot >= CTexture::rstCompute)
		return slot - CTexture::rstCompute < CBackend::mtMaxComputeShaderTextures;
#endif
	return (slot - CTexture::rstGeometry) % 256 < CBackend::mtMaxGeometryShaderTextures;
}
#endif

// Standart constant-binding
void CBlender_Compile::SetMapping()
{
	// matrices
	r_Constant("m_W", &binder_w);
	r_Constant("m_invW", &binder_invw);
	r_Constant("m_V", &binder_v);
	r_Constant("m_P", &binder_p);
	r_Constant("m_WV", &binder_wv);
	r_Constant("m_VP", &binder_vp);
	r_Constant("m_WVP", &binder_wvp);
	r_Constant("m_inv_V", &binder_inv_v);

	r_Constant("m_v_prev", &binder_v_prev);
	r_Constant("m_prev_to_curr", &binder_prev_to_curr);
	r_Constant("m_p_prev", &binder_p_prev);
	r_Constant("m_wv_prev", &binder_wv_prev);
	r_Constant("m_vp_prev", &binder_vp_prev);
	r_Constant("m_wvp_prev", &binder_wvp_prev);

	r_Constant("m_xform_v", &tree_binder_m_xform_v);
	r_Constant("m_xform", &tree_binder_m_xform);
	r_Constant("consts", &tree_binder_consts);
	r_Constant("wave", &tree_binder_wave);
	r_Constant("wind", &tree_binder_wind);
	r_Constant("c_scale", &tree_binder_c_scale);
	r_Constant("c_bias", &tree_binder_c_bias);
	r_Constant("c_sun", &tree_binder_c_sun);

	//hemi cube
	r_Constant("L_material", &binder_material);
	r_Constant("xrn_material", &binder_xrn_material);
	r_Constant("xrn_clouds", &binder_xrn_clouds);
	r_Constant("xrn_cloud_sky", &binder_xrn_cloud_sky);
	r_Constant("xrn_cloud_move", &binder_xrn_cloud_move);
	r_Constant("xrn_overcast", &binder_xrn_overcast);
	r_Constant("xrn_frost", &binder_xrn_frost);
	r_Constant("xrn_flash", &binder_xrn_flash);
	r_Constant("xrn_msaa", &binder_xrn_msaa);
#ifdef USE_DX11
	r_Constant("xrn_quality", &binder_xrn_quality);
	r_Constant("xrn_frame", &binder_xrn_frame);
	r_Constant("xrn_probe_on", &binder_xrn_probe_on);
	r_Constant("xrn_volume_on", &binder_xrn_volume_on);
	r_Constant("xrn_tree_shown", &binder_xrn_tree_shown);
	r_Constant("xrn_steps_on", &binder_xrn_steps_on);
	r_Constant("xrn_rings", &binder_xrn_rings);
	r_Constant("xrn_probe_grid", &binder_xrn_probe_grid);
#endif
	xrn_material_name = "xrn_material"; // before any draw thread asks for it
	r_Constant("hemi_cube_pos_faces", &binder_hemi_cube_pos_faces);
	r_Constant("hemi_cube_neg_faces", &binder_hemi_cube_neg_faces);

	//	Igor	temp solution for the texgen functionality in the shader
	r_Constant("m_texgen", &binder_texgen);
	r_Constant("mVPTexgen", &binder_VPtexgen);

#ifndef _EDITOR
	// fog-params
	r_Constant("fog_plane", &binder_fog_plane);
	r_Constant("fog_params", &binder_fog_params);
	r_Constant("fog_color", &binder_fog_color);
	r_Constant("wind_params", &binder_wind_params);
#endif
	// time
	r_Constant("timers", &binder_times);
	r_Constant("timers_game", &binder_game_times);

	// eye-params
	r_Constant("eye_position", &binder_eye_P);
	r_Constant("eye_position_lerp", &binder_eye_PL); // crookr
	r_Constant("eye_direction", &binder_eye_D);
	r_Constant("eye_direction_lerp", &binder_eye_DL); // crookr
	r_Constant("eye_normal", &binder_eye_N);

#ifndef _EDITOR
	// global-lighting (env params)
	r_Constant("L_sun_color", &binder_sun0_color);
	r_Constant("L_sun_dir_w", &binder_sun0_dir_w);
	r_Constant("L_sun_dir_e", &binder_sun0_dir_e);
	//	r_Constant				("L_lmap_color",	&binder_lm_color);
	r_Constant("L_hemi_color", &binder_hemi_color);
	r_Constant("L_ambient", &binder_amb_color);
#endif

	r_Constant("screen_res", &binder_screen_res);
	r_Constant("ogse_c_screen", &binder_screen_params);
	r_Constant("near_far_plane", &binder_near_far_plane);
	// misc
	r_Constant("m_hud_params", &binder_hud_params);	//--#SM+#--
	r_Constant("m_hud_fov_params", &binder_hud_fov_params);
	r_Constant("m_script_params", &binder_script_params); //--#SM+#--
	r_Constant("m_blender_mode", &binder_blend_mode);	//--#SM+#--
	
	// Rain
	r_Constant("rain_params", &binder_rain_params);
	//Actor data
	r_Constant("actor_data", &binder_actor_data);
	//Image corrections
	r_Constant("pp_img_corrections", &pp_image_corrections);
	//Image corrections
	r_Constant("pp_img_cg", &pp_color_grading);
	
	// detail
	//if (bDetail	&& detail_scaler)
	//	Igor: bDetail can be overridden by no_detail_texture option.
	//	But shader can be deatiled implicitly, so try to set this parameter
	//	anyway.
	if (detail_scaler)
		r_Constant("dt_params", detail_scaler);

	// PDA
	r_Constant("pda_params", &binder_pda_params);

	// Screen Space Shaders	
	r_Constant("ssfx_floravariation", &ssfx_floravariation);
	r_Constant("ssfx_fog", &ssfx_fog);
	r_Constant("ssfx_timedelta", &ssfx_fTimeDelta);
	r_Constant("ssfx_motionblur", &ssfx_motionblur);
	r_Constant("ssfx_jitter", &ssfx_jitter);
#if defined(USE_DX11)
	r_Constant("dlss_params", &binder_dlss_params);
	r_Constant("dlss_temporal_jitter", &binder_dlss_temporal_jitter);
	r_Constant("ssfx_upscaling_setup", &binder_ssfx_upscaling_setup);
#endif
	r_Constant("ssfx_pom", &ssfx_pom);

	r_Constant("ssfx_terrain_pom", &ssfx_terrain_pom);
	r_Constant("ssfx_bloom_1", &ssfx_bloom_1);
	r_Constant("ssfx_bloom_2", &ssfx_bloom_2);

	r_Constant("ssfx_issvp", &ssfx_issvp);
	r_Constant("ssfx_hud_hemi", &ssfx_hud_hemi);
	r_Constant("ssfx_il_setup", &ssfx_il);
	r_Constant("ssfx_il_setup2", &ssfx_il_setup1);
	r_Constant("ssfx_ao_setup", &ssfx_ao);
	r_Constant("ssfx_ao_setup2", &ssfx_ao_setup1);
	r_Constant("ssfx_water", &ssfx_water);
	r_Constant("ssfx_water_setup1", &ssfx_water_setup1);
	r_Constant("ssfx_water_setup2", &ssfx_water_setup2);

	r_Constant("ssfx_volumetric", &ssfx_volumetric);
	r_Constant("ssfx_ssr_2", &ssfx_ssr_2);
	r_Constant("ssfx_terrain_offset", &ssfx_terrain_offset);
	r_Constant("ssfx_shadow_bias", &ssfx_shadow_bias);
	r_Constant("m_SMAP_res", &ssfx_smap_res);
	r_Constant("ssfx_wind_anim", &ssfx_wind_anim);
	r_Constant("ssfx_wind_anim_prev", &ssfx_wind_anim_prev);
	r_Constant("sky_color", &binder_sky_color);
	r_Constant("ssfx_wpn_dof_1", &ssfx_wpn_dof_1);
	r_Constant("ssfx_wpn_dof_2", &ssfx_wpn_dof_2);
	r_Constant("ssfx_flowmap_setup", &ssfx_flowmap_setup);
	r_Constant("ssfx_blood_decals", &ssfx_blood_decals);
	r_Constant("ssfx_hud_drops_1", &ssfx_hud_drops_1);
	r_Constant("ssfx_hud_drops_2", &ssfx_hud_drops_2);
	r_Constant("ssfx_lightsetup_1", &ssfx_lightsetup_1);
	r_Constant("ssfx_is_underground", &ssfx_is_underground);
	r_Constant("ssfx_wetsurfaces_1", &ssfx_wetsurfaces_1);
	r_Constant("ssfx_wetsurfaces_2", &ssfx_wetsurfaces_2);
	r_Constant("ssfx_gloss", &ssfx_gloss);
	r_Constant("ssfx_florafixes_1", &ssfx_florafixes_1);
	r_Constant("ssfx_florafixes_2", &ssfx_florafixes_2);
	r_Constant("ssfx_wsetup_grass", &ssfx_wind_grass);
	r_Constant("ssfx_wsetup_trees", &ssfx_wind_trees);
	r_Constant("ssfx_lut", &ssfx_lut);

	// Shader stuff
	r_Constant("shader_param_1", &dev_param_1);
	r_Constant("shader_param_2", &dev_param_2);
	r_Constant("shader_param_3", &dev_param_3);
	r_Constant("shader_param_4", &dev_param_4);
	r_Constant("shader_param_5", &dev_param_5);
	r_Constant("shader_param_6", &dev_param_6);
	r_Constant("shader_param_7", &dev_param_7);
	r_Constant("shader_param_8", &dev_param_8);
	
	// Mark Switch
	r_Constant("markswitch_current", &markswitch_current);
	r_Constant("markswitch_count", &markswitch_count);
	r_Constant("markswitch_color", &markswitch_color);

	// Shader 3D Scopes
	r_Constant("s3ds_param_1", &s3ds_param_1);
	r_Constant("s3ds_param_2", &s3ds_param_2);
	r_Constant("s3ds_param_3", &s3ds_param_3);
	r_Constant("s3ds_param_4", &s3ds_param_4);

	// Reflex Sights
	r_Constant("reflex_param", &reflex_param);

	// crookr
	r_Constant("fakescope_params1", &binder_fakescope_params);
	r_Constant("fakescope_params2", &binder_fakescope_ca);
	r_Constant("fakescope_params3", &binder_fakescope_params3);

	// other common
	for (u32 it = 0; it < DEV->v_constant_setup.size(); it++)
	{
		std::pair<shared_str, R_constant_setup*> cs = DEV->v_constant_setup[it];
		r_Constant(*cs.first, cs.second);
	}

	u32 object_lanes = 0;
	for (u32 it = 0; it < ctable.table.size(); it++)
	{
		R_constant* C = &*ctable.table[it];
		LPCSTR cname = C->name.c_str();
		if (!cname || 0 != strncmp(cname, "bus_", 4))
			continue;

#if defined(USE_DX10) || defined(USE_DX11)
		// a bus_ resource binds its lane's buffer or texture unless the .s binds that slot
		if (C->type == RC_dx10texture)
		{
			const u32 slot = C->samp.index;
			if (!bus_slot_fits(slot))
			{
				ShaderBus::refuse(cname, "is bound past the texture slots its shader stage has");
				continue;
			}

			bool taken = false;
			for (u32 i = 0; i < passTextures.size() && !taken; ++i)
				taken = passTextures[i].first == slot;
			if (taken)
				continue;

			string256 alias;
			if (C->dimension == D3D_SRV_DIMENSION_BUFFER)
			{
				const bool uint_rows = C->return_type == D3D_RETURN_TYPE_UINT;
				if (!uint_rows && C->return_type != D3D_RETURN_TYPE_FLOAT)
				{
					ShaderBus::refuse(cname, "is a buffer of a type other than float4 or uint4");
					continue;
				}
				if (!ShaderBus::declare(cname, 1, uint_rows ? ShaderBus::kind_uint : ShaderBus::kind_float))
					continue;
				bus_alias(alias, sizeof(alias), cname + 4, true, uint_rows);
			}
			else
				xr_sprintf(alias, "$user$%s", cname);

			passTextures.push_back(mk_pair(slot, ref_texture(DEV->_CreateTexture(alias))));
			continue;
		}
#endif

		// a constant no stage reads declares no lane
		if (!C->used)
			continue;

		if (C->type != RC_float && C->type != RC_uint)
		{
			if (C->type == RC_int || C->type == RC_bool)
				ShaderBus::refuse(cname, "is an int or bool, a lane binds float or uint only");
			continue;
		}
		// uint lanes always take the byte copy so the raw bits arrive unchanged
		const bool fits = C->type == RC_float && bus_fits_vector(C);
		const u32 rows = bus_rows(C);

		// an obj_ lane takes its value from the drawn object
		const bool object = 0 == strncmp(cname, "bus_obj_", 8);
		if (object && !fits)
		{
			ShaderBus::refuse(cname, "is an object lane, which binds one float to float4 only");
			continue;
		}
		if (object && object_lanes == ShaderBus::max_object_lanes)
		{
			ShaderBus::refuse(cname, "is past the 16 object lanes one pass binds");
			continue;
		}
#if defined(USE_DX10) || defined(USE_DX11)
		if (rows > ShaderBus::max_rows)
		{
			ShaderBus::refuse(cname, "is larger than the 4096 rows a lane allows");
			continue;
		}
#else
		if (!fits)
		{
			ShaderBus::refuse(cname, "is an array or matrix, a lane binds one float to float4 only on this renderer");
			continue;
		}
#endif

		ShaderBus::lane* lane = ShaderBus::declare(cname, rows,
			C->type == RC_uint ? ShaderBus::kind_uint : ShaderBus::kind_float);
		if (!lane)
			continue;

		if (object)
		{
			++object_lanes;
			if (bus_object_binders.size() <= lane->index)
				bus_object_binders.resize(lane->index + 1, nullptr);
			if (!bus_object_binders[lane->index])
				bus_object_binders[lane->index] = xr_new<bus_object_binder>(lane);

			C->handler = bus_object_binders[lane->index];
			continue;
		}

#if defined(USE_DX10) || defined(USE_DX11)
		if (!fits)
		{
			if (bus_row_binders.size() <= lane->index)
				bus_row_binders.resize(lane->index + 1, nullptr);
			if (!bus_row_binders[lane->index])
				bus_row_binders[lane->index] = xr_new<bus_row_binder>(lane);

			C->handler = bus_row_binders[lane->index];
			continue;
		}
#endif

		if (bus_binders.size() <= lane->index)
			bus_binders.resize(lane->index + 1, nullptr);
		if (!bus_binders[lane->index])
			bus_binders[lane->index] = xr_new<bus_binder>(lane);

		C->handler = bus_binders[lane->index];
	}


	r_Constant("L_glowing", &binder_silencer_glowing);		//--DSR-- SilencerOverheat
	//--DSR-- HeatVision_start
	r_Constant("L_hotness", &binder_heatvision_hotness);
	r_Constant("heatvision_params1", &binder_heatvision_params1);
	r_Constant("heatvision_params2", &binder_heatvision_params2);
	r_Constant("heatvision_params3", &binder_heatvision_args1);
	r_Constant("heatvision_params4", &binder_heatvision_args2);
	//--DSR-- HeatVision_end

	// HDR10 parameters
    r_Constant("hdr10_parameters1",  &binder_hdr10_parameters1);
    r_Constant("hdr10_parameters2",  &binder_hdr10_parameters2);
    r_Constant("hdr10_parameters3",  &binder_hdr10_parameters3);
	r_Constant("hdr10_parameters4",  &binder_hdr10_parameters4);
	r_Constant("hdr10_parameters5",  &binder_hdr10_parameters5);
	r_Constant("hdr10_parameters6",  &binder_hdr10_parameters6);
	r_Constant("hdr10_parameters7",  &binder_hdr10_parameters7);
	r_Constant("hdr10_parameters8",  &binder_hdr10_parameters8);
	r_Constant("hdr10_parameters9",  &binder_hdr10_parameters9);
	r_Constant("hdr10_parameters10", &binder_hdr10_parameters10);

	r_Constant("vignette_control", &vignette_control);
}
