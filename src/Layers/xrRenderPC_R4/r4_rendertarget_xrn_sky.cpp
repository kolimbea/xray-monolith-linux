#include "stdafx.h"
#include "../xrRender/blenders/Blender.h"
#include "../../xrEngine/Environment.h"
#include "../../xrEngine/IGame_Persistent.h"
#include "../../xrCore/ShaderSet.h"
#include "../xrRenderVK/vkCore.h"
#include <algorithm>
#include <numeric>

// The day sky of the realistic shader set: blue of the air and clouds with a body (shaders_realistic/r3/xrn_atmosphere.h,
// xrn_cloud.h). They are walked at a quarter of the size, a quarter of the pixels of the half-size picture each frame;
// dxEnvironmentRender draws that picture over the painted sky.
int ps_r__realistic_sky = 1;

extern int ps_r__realistic_quality;
void xrn_noise_texture(); // r4_rendertarget_xrn_probes.cpp
void xrn_sky_weather(Fvector4& sky, Fvector4& move); // xrRender/Blender_Recorder_StandartBinding.cpp

namespace
{
const char* const rt_raw = "$user$xrn_clouds_raw";
const char* const rt_steady = "$user$xrn_clouds";
const char* const rt_history = "$user$xrn_clouds_history";
const char* const tex_shapes = "$user$xrn_cloud_noise";

class CBlender_xrn_clouds : public IBlender
{
public:
	virtual LPCSTR getComment() { return "xrn_clouds"; }
	virtual BOOL canBeDetailed() { return FALSE; }
	virtual BOOL canBeLMAPped() { return FALSE; }
	virtual void Compile(CBlender_Compile& C)
	{
		IBlender::Compile(C);
		if (C.iElement > 1)
			return;
		C.r_Pass("stub_screen_space", C.iElement ? "xrn_clouds_steady" : "xrn_clouds", FALSE, FALSE, FALSE);
		C.r_dx10Texture("s_position", r2_RT_P);
		if (C.iElement)
		{
			C.r_dx10Texture("s_xrn_clouds_raw", rt_raw);
			C.r_dx10Texture("s_xrn_clouds_history", rt_history);
		}
		C.r_dx10Sampler("smp_nofilter");
		C.r_dx10Sampler("smp_rtlinear");
		C.r_dx10Sampler("smp_linear");
		C.r_End();
	}
};

CBlender_xrn_clouds* blender = nullptr;
ref_shader shader;
ref_rt raw, steady, history;
ref_texture shapes;
u32 drawn_frame = u32(-1); // last frame of the main view with clouds: older pictures are not looked up
bool drawn = false;        // the picture belongs to the view being drawn

// The noise of the clouds: round heaps (F1 cells, S. Worley, 1996) worn by smooth noise (K. Perlin, 2002), three octaves
// each, repeating. The values are spread so that every one is equally frequent: a threshold then covers the share of the
// sky it says.
constexpr int N = 64;

u32 hash(int x, int y, int z, u32 salt)
{
	u32 h = u32(x) * 374761393u + u32(y) * 668265263u + u32(z) * 2147483647u + salt * 1274126177u;
	h = (h ^ (h >> 13)) * 1274126177u;
	h = (h ^ (h >> 16)) * 2246822519u;
	return h ^ (h >> 13);
}

float cells(const Fvector& p, int period, u32 salt)
{
	const int cx = iFloor(p.x), cy = iFloor(p.y), cz = iFloor(p.z);
	float best = 4.f;
	for (int z = -1; z <= 1; ++z)
		for (int y = -1; y <= 1; ++y)
			for (int x = -1; x <= 1; ++x)
			{
				const u32 h = hash((cx + x + period) % period, (cy + y + period) % period, (cz + z + period) % period, salt);
				const float dx = cx + x + float(h & 1023) / 1023.f - p.x;
				const float dy = cy + y + float(h >> 10 & 1023) / 1023.f - p.y;
				const float dz = cz + z + float(h >> 20 & 1023) / 1023.f - p.z;
				best = _min(best, dx * dx + dy * dy + dz * dz);
			}
	return 1.f - _min(_sqrt(best), 1.f);
}

float smooth(const Fvector& p, int period, u32 salt)
{
	const int cx = iFloor(p.x), cy = iFloor(p.y), cz = iFloor(p.z);
	const float fx = p.x - cx, fy = p.y - cy, fz = p.z - cz;
	const auto fade = [](float t) { return t * t * t * (t * (t * 6.f - 15.f) + 10.f); };
	float sum = 0.f;
	for (int i = 0; i < 8; ++i)
	{
		const int x = i & 1, y = i >> 1 & 1, z = i >> 2;
		const u32 h = hash((cx + x) % period, (cy + y) % period, (cz + z) % period, salt) % 12;
		const float dx = fx - x, dy = fy - y, dz = fz - z;
		const float a = h < 8 ? dx : dy, b = h < 4 ? dy : dz;
		const float g = (h & 1 ? -a : a) + (h & 2 ? -b : b);
		sum += g * (x ? fade(fx) : 1.f - fade(fx)) * (y ? fade(fy) : 1.f - fade(fy)) * (z ? fade(fz) : 1.f - fade(fz));
	}
	return .5f + .5f * sum;
}

void create_shapes()
{
	xr_vector<float> v(N * N * N);
	for (int z = 0, i = 0; z < N; ++z)
		for (int y = 0; y < N; ++y)
			for (int x = 0; x < N; ++x, ++i)
			{
				float sum = 0.f;
				for (int o = 0; o < 3; ++o)
				{
					const int period = 4 << o;
					Fvector p;
					p.set(x + .5f, y + .5f, z + .5f).mul(float(period) / N);
					sum += (o == 0 ? .6f : o == 1 ? .27f : .13f) * (cells(p, period, o) * .6f + smooth(p, period, o + 7) * .4f);
				}
				v[i] = sum;
			}
	xr_vector<u32> order(v.size());
	std::iota(order.begin(), order.end(), 0u);
	std::sort(order.begin(), order.end(), [&v](u32 a, u32 b) { return v[a] < v[b]; });
	xr_vector<u8> bytes(v.size());
	for (u32 i = 0; i < order.size(); ++i)
		bytes[order[i]] = u8(u64(i) * 256 / order.size());

	D3D_TEXTURE3D_DESC d = {};
	d.Width = d.Height = d.Depth = N;
	d.MipLevels = 1;
	d.Format = DXGI_FORMAT_R8_UNORM;
	d.Usage = D3D_USAGE_IMMUTABLE;
	d.BindFlags = D3D_BIND_SHADER_RESOURCE;
	D3D_SUBRESOURCE_DATA init = {bytes.data(), N, N * N};
	ID3DTexture3D* s = nullptr;
	R_CHK(HW.pDevice->CreateTexture3D(&d, &init, &s));
	shapes.create(tex_shapes);
	shapes->surface_set(s);
	_RELEASE(s);
}

void prepare()
{
	xrn_noise_texture();
	if (!shapes || !shapes->surface_peek())
		create_shapes();
	const u32 w = _max(RenderScreenWidth() / 4, 1u), h = _max(RenderScreenHeight() / 4, 1u);
	if (!raw || raw->dwWidth != w || raw->dwHeight != h)
	{
		// ref_rt finds a target by its name: the old ones must be gone before a new size
		for (ref_rt* t : {&raw, &steady, &history})
			t->destroy();
		raw.create(rt_raw, w, h, D3DFMT_A16B16G16R16F);
		steady.create(rt_steady, w * 2, h * 2, D3DFMT_A16B16G16R16F);
		history.create(rt_history, w * 2, h * 2, D3DFMT_A16B16G16R16F);
		drawn_frame = u32(-1);
	}
	if (!blender)
	{
		blender = xr_new<CBlender_xrn_clouds>();
		shader.create(blender, "r3\\xrn_clouds");
	}
}

void draw(CRenderTarget& T, u32 element, const ref_rt& to, float shift_x, float shift_y, const ref_rt& walked)
{
	T.u_setrt(to, nullptr, nullptr, nullptr);
	T.set_viewport_size(HW.pContext, float(to->dwWidth), float(to->dwHeight));
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);
	RCache.set_ColorWriteEnable();
	const float w = float(RenderScreenWidth()), h = float(RenderScreenHeight());
	const u32 C = color_rgba(0, 0, 0, 255);
	u32 offset = 0;
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, T.bus_quad()->vb_stride, offset);
	pv->set(0, h, EPS_S, 1.f, C, 0.f, 1.f); pv++;
	pv->set(0, 0, EPS_S, 1.f, C, 0.f, 0.f); pv++;
	pv->set(w, h, EPS_S, 1.f, C, 1.f, 1.f); pv++;
	pv->set(w, 0, EPS_S, 1.f, C, 1.f, 0.f); pv++;
	RCache.Vertex.Unlock(4, T.bus_quad()->vb_stride);
	RCache.set_Element(shader->E[element]);
	RCache.set_c("m_previous", T.Matrix_previous);
	RCache.set_c("xrn_sky_step", shift_x, shift_y, 1.f / walked->dwWidth, 1.f / walked->dwHeight);
	RCache.set_Geometry(T.bus_quad());
	RCache.Render(D3DPT_TRIANGLELIST, offset, 0, 4, 0, 2);
}
}

// the picture for dxEnvironmentRender is there
bool xrn_sky_drawn() { return drawn; }

// before the sky is drawn (r4_rendertarget_phase_combine.cpp)
void xrn_sky_pass(CRenderTarget& T)
{
	drawn = false;
	if (!ps_r__realistic_sky || ps_r__realistic_quality < 2 || !ShaderSet::active() || !T.rt_Material ||
		RImplementation.o.dx10_msaa || !g_pGameLevel)
		return;
	Fvector4 sky, move;
	xrn_sky_weather(sky, move);
	if (move.w <= 0.f)
		return;
	prepare();
	xrvk::GpuPassScope gpu_pass("xrn_sky");
	PIX_EVENT(xrn_sky);
	if (Device.m_SecondViewport.IsSVPFrame())
		draw(T, 0, steady, .5f, .5f, steady); // a scope has its own view and no frames before: all at once
	else
	{
		static const float order[4][2] = {{.25f, .25f}, {.75f, .75f}, {.75f, .25f}, {.25f, .75f}};
		const float* o = order[Device.dwFrame & 3];
		draw(T, 0, raw, o[0], o[1], raw);
		// a scope takes every other frame of the counter
		const bool fresh = drawn_frame != u32(-1) && Device.dwFrame - drawn_frame < 4;
		if (!fresh)
			draw(T, 0, history, .5f, .5f, history);
		draw(T, 1, steady, o[0], o[1], raw);
		HW.pContext->CopyResource(history->pSurface, steady->pSurface);
		drawn_frame = Device.dwFrame;
	}
	T.set_viewport_size(HW.pContext, float(RenderScreenWidth()), float(RenderScreenHeight()));
	drawn = true;
}

void xrn_sky_release()
{
	shader.destroy();
	xr_delete(blender);
	for (ref_rt* t : {&raw, &steady, &history})
		t->destroy();
	if (shapes)
		shapes->surface_set(nullptr);
	shapes.destroy();
	drawn = false;
	drawn_frame = u32(-1);
}
