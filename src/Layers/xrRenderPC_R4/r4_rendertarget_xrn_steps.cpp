#include "stdafx.h"
#include "../../xrEngine/IGame_Level.h"
#include "../../xrEngine/xrn_breath.h"
#include "../../xrCore/ShaderSet.h"

// Footprints of the realistic shader set (shaders_realistic/r3/xrn_steps.h): the ground around the eye from above, 25.6 m
// wide, 1.25 cm a texel. It is kept in tiles that belong to places in the world; a tile whose place changes is drawn again
// from the last steps (xrEngine/Environment.cpp, xrn_step), so nothing has to be moved.
int ps_r__realistic_steps = 1;

namespace
{
constexpr int TILE = 256, TILES = 8;
constexpr float TEXEL = 25.6f / (TILE * TILES);

struct tile
{
	int x = INT_MAX, z = INT_MAX;
	bool stale = true;
	bool empty = false; // on the card too
};

struct steps_map
{
	ref_texture texture;
	ID3DTexture2D* surface = nullptr;
	tile tiles[TILES * TILES];
	u32 seen = 0;
	shared_str level;
	xr_vector<u8> bytes;

	steps_map() : bytes(TILE * TILE)
	{
		D3D_TEXTURE2D_DESC d = {};
		d.Width = d.Height = TILE * TILES;
		d.MipLevels = d.ArraySize = 1;
		d.Format = DXGI_FORMAT_R8_UNORM;
		d.SampleDesc.Count = 1;
		d.Usage = D3D_USAGE_DEFAULT;
		d.BindFlags = D3D_BIND_SHADER_RESOURCE;
		R_CHK(HW.pDevice->CreateTexture2D(&d, nullptr, &surface));
		texture.create("$user$xrn_steps");
		texture->surface_set(surface);
	}
	~steps_map()
	{
		if (texture)
			texture->surface_set(nullptr);
		_RELEASE(surface);
	}

	// height over the untouched ground, -1 (the deepest print) .. 1; p in the frame of the foot: x across, y ahead, metres
	static float boot(float x, float y)
	{
		const float k = clampr((y + .145f) / .29f, 0.f, 1.f); // heel .. toe
		const float half = .036f + .013f * _sin(PI * clampr((k - .38f) / .62f, 0.f, 1.f)) - .006f * _sin(PI * clampr((k - .2f) / .35f, 0.f, 1.f));
		const float out = _max(_abs(x) - half, _abs(y) - .145f);
		if (out > 0.f)
			return .4f * _max(1.f - out / .035f, 0.f) * _min(out / .012f, 1.f); // earth pushed up around it
		const bool bar = fmodf(y + 1.f, .032f) < .012f || _abs(k - .33f) < .03f; // the tread
		return -_min(-out / .012f, 1.f) * (bar ? .65f : 1.f);
	}
	static float paw(float x, float y)
	{
		const auto pad = [](float dx, float dy, float r) { return _max(1.f - (dx * dx + dy * dy) / (r * r), 0.f); };
		float d = pad(x, y + .02f, .042f);
		for (int i = 0; i < 4; ++i)
			d = _max(d, pad(x - (i - 1.5f) * .028f, y - .045f + _abs(i - 1.5f) * .012f, .018f));
		return -_min(d * 2.f, 1.f);
	}

	bool stamp(const xrn_footstep& s, const tile& t)
	{
		constexpr float reach = .19f;
		const float x0 = t.x * TILE * TEXEL, z0 = t.z * TILE * TEXEL;
		const int ax = _max(iFloor((s.position.x - reach - x0) / TEXEL), 0), bx = _min(iFloor((s.position.x + reach - x0) / TEXEL), TILE - 1);
		const int az = _max(iFloor((s.position.z - reach - z0) / TEXEL), 0), bz = _min(iFloor((s.position.z + reach - z0) / TEXEL), TILE - 1);
		if (ax > bx || az > bz)
			return false;
		for (int z = az; z <= bz; ++z)
			for (int x = ax; x <= bx; ++x)
			{
				const float dx = x0 + (x + .5f) * TEXEL - s.position.x, dz = z0 + (z + .5f) * TEXEL - s.position.z;
				const float along = dx * s.ahead.x + dz * s.ahead.y, across = dx * s.ahead.y - dz * s.ahead.x;
				const float h = (s.paw ? paw(across, along) : boot(across, along)) * s.soft;
				if (h == 0.f)
					continue;
				u8& b = bytes[z * TILE + x];
				const float was = (int(b) - 128) / 127.f;
				b = u8(clampr(iFloor(128.5f + 127.f * (h < 0.f ? _min(was, h) : _max(was, was < 0.f ? was : h))), 0, 255));
			}
		return true;
	}

	void draw(tile& t, u32 index)
	{
		std::fill(bytes.begin(), bytes.end(), u8(128));
		bool any = false;
		const u32 last = g_xrn_step_next, count = _min(last, xrn_step_count);
		for (u32 i = last - count; i != last; ++i)
		{
			const xrn_footstep& s = g_xrn_steps[i % xrn_step_count];
			if (s.soft > 0.f)
				any |= stamp(s, t);
		}
		t.stale = false;
		if (!any && t.empty)
			return;
		t.empty = !any;
		D3D_BOX box = {};
		box.left = index % TILES * TILE;
		box.top = index / TILES * TILE;
		box.right = box.left + TILE;
		box.bottom = box.top + TILE;
		box.back = 1;
		HW.pContext->UpdateSubresource(surface, 0, &box, bytes.data(), TILE, 0);
	}

	void update()
	{
		if (level != g_pGameLevel->name())
		{
			level = g_pGameLevel->name();
			xrn_steps_forget();
			seen = 0;
			for (tile& t : tiles)
				t = tile();
		}
		const float size = TILE * TEXEL;
		const u32 last = g_xrn_step_next;
		for (u32 i = _max(seen, last > xrn_step_count ? last - xrn_step_count : 0u); i != last; ++i)
		{
			const xrn_footstep& s = g_xrn_steps[i % xrn_step_count];
			if (s.soft <= 0.f)
				continue;
			for (tile& t : tiles)
				if (t.x != INT_MAX && s.position.x > t.x * size - .2f && s.position.x < (t.x + 1) * size + .2f &&
					s.position.z > t.z * size - .2f && s.position.z < (t.z + 1) * size + .2f)
					t.stale = true;
		}
		seen = last;
		const int cx = iFloor(Device.vCameraPosition.x / size + .5f) - TILES / 2, cz = iFloor(Device.vCameraPosition.z / size + .5f) - TILES / 2;
		for (int z = 0; z < TILES; ++z)
			for (int x = 0; x < TILES; ++x)
			{
				const int wx = cx + x, wz = cz + z;
				const u32 index = u32(((wz % TILES) + TILES) % TILES * TILES + ((wx % TILES) + TILES) % TILES);
				tile& t = tiles[index];
				if (t.x != wx || t.z != wz)
				{
					t.x = wx;
					t.z = wz;
					t.stale = true;
				}
				if (t.stale)
					draw(t, index);
			}
	}
};
steps_map* steps = nullptr;
}

bool xrn_steps_on() { return steps != nullptr; }

// once a frame before anything is drawn (r4_R_render.cpp)
void xrn_steps_update()
{
	if (!ps_r__realistic_steps || !ShaderSet::active() || !g_pGameLevel)
	{
		xr_delete(steps);
		return;
	}
	if (!steps)
		steps = xr_new<steps_map>();
	steps->update();
}

void xrn_steps_release() { xr_delete(steps); }
