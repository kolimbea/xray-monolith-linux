#include "stdafx.h"
#include "../../xrEngine/IGame_Persistent.h"
#include "../../xrEngine/IGame_Level.h"
#include "../../xrEngine/Environment.h"
#include "../../xrEngine/GameMtlLib.h"
#include "../../xrEngine/xr_object.h"
#include "../../xrCDB/xr_area.h"
#include "../../xrCore/ShaderSet.h"
#include "../xrRender/light.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#ifdef __linux__
#include <pthread.h>
#include <sched.h>
#endif

// Light probes of the realistic set (shaders_realistic/r3/xrn_probes.h): what light walls, floors and ground send back,
// all around the player, seen on the screen or not. Two grids of points move with the eye, 1.5 m and 6 m apart. A thread
// of its own casts 64 rays from each point through the collision model of the level (fixed as long as the level is) and
// keeps what they hit; the light there is worked out again and again as the sun and the lamps change.
// After Z. Majercik et al., "Dynamic diffuse global illumination with ray-traced irradiance fields", 2019; the rays are
// cast by the processor here, so any graphics card will do.
// A point holds shares, not light: how much comes back of the sun and of the sky. Their brightness is put in by the
// shader, so a cloud or a sunset does not have to wait for the thread.

int ps_r__realistic_probes = 1;
extern int ps_r__realistic_quality;

namespace
{
constexpr int NX = 24, NY = 12, NZ = 24, GRIDS = 2, RAYS = 64, LAYERS = 5;
constexpr int COUNT = NX * NY * NZ;
constexpr float SPACING[GRIDS] = {1.5f, 6.f};
constexpr u32 MAX_LAMPS = 48;
const char* const tex_probes = "$user$xrn_probes";

u16 to_half(float f)
{
	u32 x;
	std::memcpy(&x, &f, 4);
	const u32 sign = (x >> 16) & 0x8000u;
	const int e = int((x >> 23) & 255) - 112;
	if (e <= 0)
		return u16(sign);
	if (e >= 31)
		return u16(sign | 0x7bffu);
	return u16(sign | (u32(e) << 10) | ((x >> 13) & 0x3ffu));
}

int wrap(int a, int n)
{
	const int r = a % n;
	return r < 0 ? r + n : r;
}

// lamps as the shaders see them (xrn_local.h)
struct lamp
{
	Fvector position, direction, color;
	float range;
	float cone_cos; // of half the cone; -2: shines all around
};

struct cell
{
	int x = INT_MAX, y = 0, z = 0;
	bool operator==(const cell& o) const { return x == o.x && y == o.y && z == o.z; }
};

struct ray_hit
{
	float range;     // -1: the sky
	s8 nx, ny, nz;
	u8 albedo;       // of the material, / 255
	float warm;      // red over blue
};

struct probe
{
	cell at;
	bool valid = false;
	ray_hit hits[RAYS];
	float sky = 1.f, distance = 0.f;
	Fvector sky_dir = {0.f, 0.f, 0.f}, distance_dir = {0.f, 0.f, 0.f};
	// results
	float sun_back = 0.f, sky_back = 0.f, warm = 0.f;
	Fvector lamps = {0.f, 0.f, 0.f}, dir = {0.f, 0.f, 0.f}; // dir: towards the light, length 0 even .. 1 from one side
};

struct material
{
	float albedo, warm;
	bool through; // bushes, invisible walls
};

// what the walls are made of tells how light they are: the collision model has no pictures
material material_of(const SGameMtl& m)
{
	const char* n = m.m_Name.c_str();
	const auto is = [n](const char* s) { return strstr(n, s) != nullptr; };
	material r = {.25f, .03f, false};
	if (is("fake") || is("clip") || is("occ") || is("bush") || is("tree_leaves") || is("setka"))
		r.through = true;
	if (is("grass")) r = {.16f, .05f, r.through};
	else if (is("earth") || is("dirt") || is("death")) r = {.15f, .09f, r.through};
	else if (is("sand")) r = {.30f, .10f, r.through};
	else if (is("gravel") || is("asphalt") || is("asfalt")) r = {.17f, .02f, r.through};
	else if (is("wood") || is("tree")) r = {.22f, .12f, r.through};
	else if (is("brick")) r = {.24f, .12f, r.through};
	else if (is("concrete") || is("beton") || is("tile") || is("ceramic")) r = {.32f, .03f, r.through};
	else if (is("metal")) r = {.18f, .04f, r.through};
	else if (is("water")) r = {.05f, -.02f, r.through};
	else if (is("cloth") || is("carpet")) r = {.18f, .06f, r.through};
	return r;
}

// The points of the last level stay on disk: after a save is loaded in the same place there is nothing to wait for. One file
// that is written over, some 12 MB
struct store_head
{
	u32 magic = 0x4e525831, version = 2, probe_size = sizeof(probe), count = COUNT * GRIDS;
	int verts = 0, tris = 0;
	char level[64] = {};
	bool operator==(const store_head& o) const { return 0 == std::memcmp(this, &o, sizeof(o)); }
};
const char* const store_name = "realistic_probes.bin";

struct field
{
	// given to the thread under the lock
	std::mutex lock;
	std::condition_variable wake;
	Fvector eye = {0.f, 0.f, 0.f}, to_sun = {0.f, 1.f, 0.f};
	bool sun_up = false;
	xr_vector<lamp> lamps;
	bool stopping = false;
	// given back
	xr_vector<u16> ready;
	cell ready_first[GRIDS];
	bool fresh = false;

	const CDB::MODEL* model = nullptr;
	xr_vector<material> materials;
	xr_vector<probe> probes;
	Fvector rays[RAYS];
	CDB::COLLIDER collider;
	std::thread thread;

	ref_texture texture;
	ID3DTexture3D* surface = nullptr;
	cell shown_first[GRIDS];
	bool shown = false;
	shared_str level;
	u32 lamps_frame = 0;
	// A lamp that flickers must not reach some points while it is on and others while it is off: they get its mean
	// brightness over some seconds
	struct steady { Fvector color; u32 seen; };
	xr_map<const light*, steady> means;

	store_head head() const
	{
		store_head h;
		std::memset(&h, 0, sizeof(h));
		h = store_head();
		h.verts = model->get_verts_count();
		h.tris = model->get_tris_count();
		strncpy_s(h.level, sizeof(h.level), level.c_str(), sizeof(h.level) - 1);
		return h;
	}

	void load()
	{
		string_path path;
		if (!FS.exist(path, "$app_data_root$", store_name))
			return;
		IReader* r = FS.r_open(path);
		if (!r)
			return;
		const store_head want = head();
		store_head h;
		const size_t bytes = probes.size() * sizeof(probe);
		if (size_t(r->length()) == sizeof(h) + bytes)
		{
			r->r(&h, sizeof(h));
			if (h == want)
				r->r(probes.data(), int(bytes));
		}
		FS.r_close(r);
	}

	void save() const
	{
		string_path path;
		FS.update_path(path, "$app_data_root$", store_name);
		IWriter* w = FS.w_open(path);
		if (!w)
			return;
		const store_head h = head();
		w->w(&h, sizeof(h));
		w->w(probes.data(), u32(probes.size() * sizeof(probe)));
		FS.w_close(w);
	}

	void start()
	{
		level = g_pGameLevel->name();
		model = g_pGameLevel->ObjectSpace.GetStaticModel();
		materials.clear();
		for (u32 i = 0; i < GMLib.CountMaterial(); ++i)
			materials.push_back(material_of(*GMLib.GetMaterialByIdx(u16(i))));
		probes.clear();
		probes.resize(COUNT * GRIDS);
		means.clear();
		load();
		// evenly over the sphere (golden angle spiral)
		for (int i = 0; i < RAYS; ++i)
		{
			const float y = 1.f - (2.f * i + 1.f) / RAYS, r = _sqrt(1.f - y * y), a = 2.39996323f * i;
			rays[i].set(r * _cos(a), y, r * _sin(a));
		}
		if (!surface)
		{
			D3D_TEXTURE3D_DESC d = {};
			d.Width = NX;
			d.Height = NY * LAYERS;
			d.Depth = NZ * GRIDS;
			d.MipLevels = 1;
			d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			d.Usage = D3D_USAGE_DEFAULT;
			d.BindFlags = D3D_BIND_SHADER_RESOURCE;
			R_CHK(HW.pDevice->CreateTexture3D(&d, nullptr, &surface));
			texture.create(tex_probes);
			texture->surface_set(surface);
		}
		stopping = fresh = shown = false;
		eye = Device.vCameraPosition;
		thread = std::thread([this] { work(); });
	}

	void stop()
	{
		if (!thread.joinable())
			return;
		{
			std::lock_guard<std::mutex> g(lock);
			stopping = true;
		}
		wake.notify_all();
		thread.join();
		save();
		model = nullptr;
		level = nullptr;
		shown = fresh = false;
	}

	~field()
	{
		stop();
		if (texture)
			texture->surface_set(nullptr);
		_RELEASE(surface);
		texture.destroy();
	}

	// ---- the thread

	// the nearest thing light does not pass; false: nothing within range
	bool cast(Fvector from, const Fvector& dir, float range, CDB::RESULT& r, float& at)
	{
		at = 0.f;
		for (int i = 0; i < 4; ++i)
		{
			collider.ray_options(CDB::OPT_ONLYNEAREST);
			collider.ray_query(model, from, dir, range - at);
			if (!collider.r_count())
				return false;
			r = *collider.r_begin();
			at += r.range;
			if (r.material >= materials.size() || !materials[r.material].through)
				return true;
			from.mad(dir, r.range + .02f);
			at += .02f;
			if (at >= range)
				return false;
		}
		return true;
	}

	// does anything stand in the way: any solid hit will do, the nearest one is looked for only behind a fence or a leaf
	bool blocked(const Fvector& from, const Fvector& dir, float range)
	{
		collider.ray_options(CDB::OPT_ONLYFIRST);
		collider.ray_query(model, from, dir, range);
		if (!collider.r_count())
			return false;
		const u32 material = collider.r_begin()->material;
		if (material >= materials.size() || !materials[material].through)
			return true;
		CDB::RESULT r;
		float at;
		return cast(from, dir, range, r, at);
	}

	void trace(probe& p, int grid)
	{
		const float s = SPACING[grid];
		const Fvector from = {p.at.x * s, p.at.y * s, p.at.z * s};
		int behind = 0;
		float sky = 0.f, distance = 0.f;
		Fvector sky_dir = {0.f, 0.f, 0.f}, distance_dir = {0.f, 0.f, 0.f};
		for (int i = 0; i < RAYS; ++i)
		{
			ray_hit& h = p.hits[i];
			CDB::RESULT r;
			float at;
			float seen = s * 3.f;
			if (cast(from, rays[i], 120.f, r, at))
			{
				Fvector n;
				n.mknormal(r.verts[0], r.verts[1], r.verts[2]);
				if (n.dotproduct(rays[i]) > 0.f)
				{
					++behind;
					n.invert();
				}
				const material m = r.material < materials.size() ? materials[r.material] : material{.25f, .03f, false};
				h.range = at;
				h.nx = s8(n.x * 127.f);
				h.ny = s8(n.y * 127.f);
				h.nz = s8(n.z * 127.f);
				h.albedo = u8(m.albedo * 255.f);
				h.warm = m.warm;
				seen = _min(seen, at);
			}
			else
			{
				h.range = -1.f;
				if (rays[i].y > 0.f) // below the horizon there is no sky, only the end of the level
				{
					sky += 1.f;
					sky_dir.add(rays[i]);
				}
			}
			distance += seen;
			distance_dir.mad(rays[i], seen);
		}
		p.valid = behind < RAYS / 4; // else it is inside a wall or under the ground
		p.sky = sky / RAYS;
		p.sky_dir.mul(sky_dir, 1.f / RAYS);
		p.distance = distance / RAYS;
		p.distance_dir.mul(distance_dir, 1.f / RAYS);
	}

	const probe* near_probe(int grid, const Fvector& at) const
	{
		const float s = SPACING[grid];
		const cell c = {iFloor(at.x / s + .5f), iFloor(at.y / s + .5f), iFloor(at.z / s + .5f)};
		const probe& p = probes[index(grid, c)];
		return p.valid && p.at == c ? &p : nullptr;
	}

	static int index(int grid, const cell& c)
	{
		return grid * COUNT + (wrap(c.z, NZ) * NY + wrap(c.y, NY)) * NX + wrap(c.x, NX);
	}

	float changing = 1.f; // the share of the last points whose light was not the same as before (the thread only)

	void light_up(probe& p, int grid, const Fvector& sun, bool sun_on, const xr_vector<lamp>& all)
	{
		if (!p.valid)
			return;
		const float s = SPACING[grid];
		const Fvector from = {p.at.x * s, p.at.y * s, p.at.z * s};
		float sun_back = 0.f, sky_back = 0.f, warm = 0.f, weight = 0.f;
		Fvector lit = {0.f, 0.f, 0.f}, dir = {0.f, 0.f, 0.f};
		for (int i = 0; i < RAYS; ++i)
		{
			const ray_hit& h = p.hits[i];
			if (h.range < 0.f)
				continue;
			const Fvector n = {h.nx / 127.f, h.ny / 127.f, h.nz / 127.f};
			Fvector at;
			at.mad(from, rays[i], h.range).mad(n, .03f);

			float by_sun = 0.f;
			const float facing = n.dotproduct(sun);
			if (sun_on && facing > 0.f && !blocked(at, sun, 250.f))
				by_sun = facing;

			Fvector by_lamps = {0.f, 0.f, 0.f};
			for (const lamp& l : all)
			{
				Fvector to;
				to.sub(l.position, at);
				const float d2 = to.square_magnitude(), rel = d2 / (l.range * l.range);
				if (rel >= 1.f || d2 < 1e-4f)
					continue;
				const float d = _sqrt(d2);
				to.mul(1.f / d);
				const float c = n.dotproduct(to);
				if (c <= 0.f)
					continue;
				const float window = 1.f - rel * rel;
				float power = .84f * window * window / (1.f + 10.f * rel) * c;
				if (l.cone_cos > -1.5f)
					power *= clampr((-to.dotproduct(l.direction) - l.cone_cos) / _max(.15f * (1.f - l.cone_cos), 1e-3f), 0.f, 1.f);
				if (power < .003f || blocked(at, to, d - .15f))
					continue;
				by_lamps.mad(l.color, power);
			}

			// the sky it sees and what other walls gave it last time, from the point of the grid nearest to it
			float by_sky = 0.f;
			Fvector aside;
			aside.mad(at, n, s * .4f);
			if (const probe* q = near_probe(grid, aside))
			{
				by_sky = _max(q->sky + 2.f * q->sky_dir.dotproduct(n), 0.f) + q->sky_back;
				by_sun += q->sun_back;
				by_lamps.add(q->lamps);
			}
			const float a = h.albedo / 255.f;
			sun_back += a * by_sun;
			sky_back += a * by_sky;
			lit.mad(by_lamps, a);
			// which way most of it comes from: a clear sky gives about a fifth of the light of the sun
			const float all_of_it = a * (by_sun + .2f * by_sky + by_lamps.x * .2126f + by_lamps.y * .7152f + by_lamps.z * .0722f);
			dir.mad(rays[i], all_of_it);
			warm += all_of_it * h.warm;
			weight += all_of_it;
		}
		lit.mul(1.f / RAYS);
		sun_back /= RAYS;
		sky_back /= RAYS;
		// has the light here settled: two percent, or too dark to be seen
		const auto differs = [](float a, float b) { return _abs(a - b) > .002f + .02f * _max(_abs(a), _abs(b)); };
		const bool changed = differs(sun_back, p.sun_back) || differs(sky_back, p.sky_back) || differs(lit.x, p.lamps.x) ||
			differs(lit.y, p.lamps.y) || differs(lit.z, p.lamps.z);
		changing += ((changed ? 1.f : 0.f) - changing) * (1.f / 2048.f);
		p.sun_back = sun_back;
		p.sky_back = sky_back;
		p.lamps = lit;
		p.dir.set(0.f, 0.f, 0.f);
		p.warm = 0.f;
		if (weight > 1e-6f)
		{
			p.dir.mul(dir, 1.f / weight);
			p.warm = warm / weight;
		}
	}

	static cell first_cell(int grid, const Fvector& eye)
	{
		const float s = SPACING[grid];
		return {iFloor(eye.x / s + .5f) - NX / 2, iFloor(eye.y / s + .5f) - NY / 2, iFloor(eye.z / s + .5f) - NZ / 2};
	}

	void publish(const cell (&first)[GRIDS])
	{
		xr_vector<u16> data(size_t(COUNT) * GRIDS * LAYERS * 4);
		for (int g = 0; g < GRIDS; ++g)
			for (int z = 0; z < NZ; ++z)
				for (int y = 0; y < NY; ++y)
					for (int x = 0; x < NX; ++x)
					{
						const probe& p = probes[g * COUNT + (z * NY + y) * NX + x];
						const cell want = {first[g].x + wrap(x - first[g].x, NX), first[g].y + wrap(y - first[g].y, NY),
							first[g].z + wrap(z - first[g].z, NZ)};
						const bool ok = p.valid && p.at == want;
						const float v[LAYERS][4] = {
							{p.sun_back, p.sky_back, p.sky, ok ? p.distance : -1.f},
							{p.lamps.x, p.lamps.y, p.lamps.z, p.warm},
							{p.dir.x, p.dir.y, p.dir.z, 0.f},
							{p.distance_dir.x, p.distance_dir.y, p.distance_dir.z, 0.f},
							{p.sky_dir.x, p.sky_dir.y, p.sky_dir.z, 0.f}};
						for (int l = 0; l < LAYERS; ++l)
						{
							u16* out = &data[(size_t(((g * NZ + z) * LAYERS + l) * NY + y) * NX + x) * 4];
							for (int k = 0; k < 4; ++k)
								out[k] = to_half(v[l][k]);
						}
					}
		std::lock_guard<std::mutex> g(lock);
		ready.swap(data);
		for (int i = 0; i < GRIDS; ++i)
			ready_first[i] = first[i];
		fresh = true;
	}

	void work()
	{
#ifdef __linux__
		sched_param none = {};
		pthread_setschedparam(pthread_self(), SCHED_BATCH, &none); // never before the threads of the game
		pthread_setname_np(pthread_self(), "xrn probes");
#endif
		using clock = std::chrono::steady_clock;
		int next[GRIDS] = {}, near_next = 0;
		bool filled = false;
		auto published = clock::now();
		const auto began = published;
		for (;;)
		{
			Fvector where, sun;
			bool sun_on;
			xr_vector<lamp> all;
			{
				std::lock_guard<std::mutex> g(lock);
				if (stopping)
					return;
				where = eye;
				sun = to_sun;
				sun_on = sun_up;
				all = lamps;
			}
			const auto start = clock::now();
			cell first[GRIDS];
			int moved = 0;
			for (int g = 0; g < GRIDS; ++g)
			{
				first[g] = first_cell(g, where);
				for (int z = 0; z < NZ && moved < 96; ++z)
					for (int y = 0; y < NY && moved < 96; ++y)
						for (int x = 0; x < NX && moved < 96; ++x)
						{
							const cell c = {first[g].x + x, first[g].y + y, first[g].z + z};
							probe& p = probes[index(g, c)];
							if (p.at == c)
								continue;
							p = probe();
							p.at = c;
							trace(p, g);
							light_up(p, g, sun, sun_on, all);
							++moved;
						}
			}
			if (moved < 96)
			{
				if (!filled)
				{
					filled = true;
					Msg("* [realistic] light probes ready in %d ms",
						int(std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - began).count()));
				}
				// what is around the player first (a whole round takes many seconds), then the near grid, then the far one
				for (int i = 0; i < 64; ++i)
				{
					if (i & 1)
					{
						constexpr int BX = 11, BY = 7, BZ = 11;
						const int k = near_next;
						near_next = (near_next + 1) % (BX * BY * BZ);
						const cell c = {first[0].x + (NX - BX) / 2 + k % BX, first[0].y + (NY - BY) / 2 + k / BX % BY,
							first[0].z + (NZ - BZ) / 2 + k / (BX * BY)};
						light_up(probes[index(0, c)], 0, sun, sun_on, all);
						continue;
					}
					const int g = i & 2 ? 0 : 1;
					light_up(probes[g * COUNT + next[g]], g, sun, sun_on, all);
					next[g] = (next[g] + 1) % COUNT;
				}
			}
			const auto now = clock::now();
			if (now - published > std::chrono::milliseconds(120))
			{
				published = now;
				publish(first);
			}
			// a quarter of one core once the first round is done, down to a sixteenth where the light has settled: half of the
			// points are those around the player, so a lamp or a new place brings the pace back at once
			const double pause = filled ? 15. - 12. * _min(changing / .02f, 1.f) : .25;
			const auto rest = std::chrono::duration<double, std::nano>((now - start) * pause);
			std::unique_lock<std::mutex> g(lock);
			wake.wait_for(g, rest, [this] { return stopping; });
		}
	}
};
field* probes = nullptr;

bool installed_linear_colors() // Atmospherics' weathers give light colours as linear values (xrn_light.h)
{
	static const bool linear = []
	{
		string_path path;
		return FS.exist(path, "$game_shaders$", "r3\\atmos_shared.h") != nullptr;
	}();
	return linear;
}

float linear(float c)
{
	c = _max(c, 0.f);
	if (installed_linear_colors())
		return c;
	return c <= .04045f ? c / 12.92f : powf((c + .055f) / 1.055f, 2.4f);
}
} // namespace

bool xrn_probes_on() { return probes && probes->shown; }

// once a frame, before anything reads them (r4_R_render.cpp)
void xrn_probes_update(const xr_set<light*>& lights)
{
	if (!ps_r__realistic_probes || ps_r__realistic_quality < 2 || !ShaderSet::active() || RImplementation.o.dx10_msaa || !g_pGameLevel || !g_pGameLevel->bReady)
	{
		if (probes && probes->thread.joinable())
			probes->stop();
		return;
	}
	if (!probes)
		probes = xr_new<field>();
	field& f = *probes;
	if (f.level != g_pGameLevel->name())
	{
		f.stop();
		f.start();
	}
	const bool new_lamps = Device.dwTimeGlobal - f.lamps_frame > 250;
	xr_vector<lamp> near_lamps;
	if (new_lamps)
	{
		xr_vector<std::pair<float, lamp>> found;
		f.lamps_frame = Device.dwTimeGlobal;
		for (light* L : lights)
		{
			// what moves (torches, shots) lights what is on the screen only
			if (L->flags.bHudMode || L->sss_is_playerlight || L->m_moving_frames || L->range < 1.f)
				continue;
			if (L->flags.type != IRender_Light::POINT && L->flags.type != IRender_Light::SPOT)
				continue;
			// lamps of the old light maps: the game does not draw them (CLight_DB::add_light), so nothing may come back from them
			if (L->flags.bStatic && !ps_r2_ls_flags.test(R2FLAG_R1LIGHTS))
				continue;
			const float d = L->position.distance_to(Device.vCameraPosition);
			if (d > 60.f + L->range)
				continue;
			const auto known = f.means.find(L);
			if (!L->flags.bActive && known == f.means.end())
				continue;
			lamp l;
			l.position = L->position;
			l.direction = L->direction;
			l.range = L->range;
			l.cone_cos = L->flags.type == IRender_Light::SPOT ? _cos(L->cone * .5f) : -2.f;
			Fvector now = {0.f, 0.f, 0.f};
			if (L->flags.bActive)
				now.set(linear(L->color.r), linear(L->color.g), linear(L->color.b));
			field::steady& mean = f.means.emplace(L, field::steady{now, 0}).first->second;
			mean.color.lerp(mean.color, now, .05f); // four times a second: about 5 s
			mean.seen = Device.dwTimeGlobal;
			l.color = mean.color;
			const float y = l.color.x * .2126f + l.color.y * .7152f + l.color.z * .0722f;
			l.color.set(l.color.x * .65f + y * .35f, l.color.y * .65f + y * .35f, l.color.z * .65f + y * .35f);
			if (y > 1e-3f)
				found.emplace_back(d - L->range, l);
		}
		std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
		for (const auto& n : found)
			if (near_lamps.size() < MAX_LAMPS)
				near_lamps.push_back(n.second);
		for (auto it = f.means.begin(); it != f.means.end();) // gone lamps; their addresses are used again
			it = Device.dwTimeGlobal - it->second.seen > 1000 ? f.means.erase(it) : std::next(it);
	}
	const light* sun = (light*)RImplementation.Lights.sun_adapted._get();
	{
		std::lock_guard<std::mutex> g(f.lock);
		f.eye = Device.vCameraPosition;
		if (sun)
		{
			f.to_sun.set(sun->direction).invert();
			f.sun_up = f.to_sun.y > .02f;
		}
		if (new_lamps)
			f.lamps.swap(near_lamps);
		if (!f.fresh)
			return;
		HW.pContext->UpdateSubresource(f.surface, 0, nullptr, f.ready.data(), NX * 8, NX * NY * LAYERS * 8);
		for (int i = 0; i < GRIDS; ++i)
			f.shown_first[i] = f.ready_first[i];
		f.fresh = false;
		f.shown = true;
	}
}

// constants of xrn_probes.h (Blender_Recorder_StandartBinding.cpp)
Fvector4 xrn_probe_grid(u32 i)
{
	Fvector4 v = {0.f, 0.f, 0.f, 0.f};
	if (xrn_probes_on())
		v.set(float(probes->shown_first[i].x), float(probes->shown_first[i].y), float(probes->shown_first[i].z), SPACING[i]);
	return v;
}

// before the level goes: the thread reads its collision model (r4_loader.cpp)
void xrn_probes_stop()
{
	if (probes)
		probes->stop();
}

void xrn_probes_release() { xr_delete(probes); }

// ---- noise for the rays of the passes (xrn_noise.h)
#include "xrn_noise.inc"

void xrn_noise_texture()
{
	static ref_texture* noise = nullptr; // lives as long as the renderer's resources do
	if (noise && (*noise)->surface_peek())
		return;
	D3D_TEXTURE2D_DESC d = {};
	d.Width = d.Height = 256;
	d.MipLevels = d.ArraySize = 1;
	d.Format = DXGI_FORMAT_R8G8_UNORM;
	d.SampleDesc.Count = 1;
	d.Usage = D3D_USAGE_IMMUTABLE;
	d.BindFlags = D3D_BIND_SHADER_RESOURCE;
	D3D_SUBRESOURCE_DATA init = {xrn_noise_data, 512, 0};
	ID3DTexture2D* s = nullptr;
	R_CHK(HW.pDevice->CreateTexture2D(&d, &init, &s));
	if (!noise)
		noise = xr_new<ref_texture>();
	noise->create("$user$xrn_noise");
	(*noise)->surface_set(s);
	_RELEASE(s);
}
