#include "stdafx.h"
#include "dxEnvironmentRender.h"

#include "dxRenderDeviceRender.h"

#include "../../xrEngine/Environment.h"
#include "../../Layers/xrRender/ResourceManager.h"
#include "../../xrCore/ShaderSet.h"
#ifdef USE_DX11
#include "../xrRenderDX10/dx10BufferUtils.h"
#endif

#include "../../xrEngine/xr_efflensflare.h"

static Fmatrix mSky_prev = Fidentity;

// day of the game's calendar, 1 = January 1st (xrGame/Level.cpp): which stars the season's night shows
extern int g_game_day_of_year;
extern float g_game_moon_age; // 0 new moon, .5 full moon
extern Fvector4 g_xrn_flash; // lightning (xrEngine/thunderbolt.cpp)
bool xrn_sky_drawn(); // xrRenderPC_R4/r4_rendertarget_xrn_sky.cpp

#ifdef USE_DX11
// realistic shader set: the real night sky (shaders_realistic/r3/xrn_stars.*, xrn_night_sky.*). The skyboxes' nights are
// black pictures with patches of painted dots.
namespace
{
struct catalogue_star
{
	u16 ra;
	s16 dec;
	u8 r, g, b, mag;
};
const catalogue_star star_table[] =
{
#include "xrn_stars.inl"
};
constexpr u32 star_count = sizeof(star_table) / sizeof(star_table[0]);

#pragma pack(push,1)
struct v_star
{
	Fvector3 p; // unit vector: x to the vernal equinox, z to the celestial pole
	u32 color; // rgb: linear colour, a: magnitude
	Fvector2 corner;
};
#pragma pack(pop)
const u32 v_star_fvf = D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1 | D3DFVF_TEXCOORDSIZE2(0);

class CBlender_night_sky : public IBlender
{
public:
	virtual LPCSTR getComment() { return "INTERNAL: night sky"; }
	virtual BOOL canBeDetailed() { return FALSE; }
	virtual BOOL canBeLMAPped() { return FALSE; }

	virtual void Compile(CBlender_Compile& C)
	{
		LPCSTR name = C.iElement == 0 ? "xrn_night_sky" : "xrn_stars";
		if (C.iElement > 1)
			return;
		C.r_Pass(name, name, FALSE, FALSE, FALSE, TRUE, D3DBLEND_ONE, D3DBLEND_ONE);
		C.r_dx10Texture("s_sky0", "$user$sky0");
		C.r_dx10Texture("s_sky1", "$user$sky1");
		C.r_dx10Sampler("smp_rtlinear");
		C.PassSET_ZB(FALSE, FALSE);
		C.r_End();
	}
};

CBlender_night_sky b_night_sky;

class CBlender_real_sky : public IBlender
{
public:
	virtual LPCSTR getComment() { return "INTERNAL: day sky"; }
	virtual BOOL canBeDetailed() { return FALSE; }
	virtual BOOL canBeLMAPped() { return FALSE; }

	virtual void Compile(CBlender_Compile& C)
	{
		if (C.iElement)
			return;
		C.r_Pass("xrn_real_sky", "xrn_real_sky", FALSE, FALSE, FALSE, TRUE, D3DBLEND_SRCALPHA, D3DBLEND_INVSRCALPHA);
		C.r_dx10Texture("s_tonemap", "$user$tonemap");
		C.r_dx10Texture("s_sky0", "$user$sky0");
		C.r_dx10Texture("s_sky1", "$user$sky1");
		C.r_dx10Sampler("smp_linear");
		C.r_dx10Sampler("smp_rtlinear");
		C.PassSET_ZB(FALSE, FALSE);
		C.r_End();
	}
};

CBlender_real_sky b_real_sky;
ref_shader sh_real_sky;

class CBlender_moon : public IBlender
{
public:
	virtual LPCSTR getComment() { return "INTERNAL: moon"; }
	virtual BOOL canBeDetailed() { return FALSE; }
	virtual BOOL canBeLMAPped() { return FALSE; }

	virtual void Compile(CBlender_Compile& C)
	{
		if (C.iElement)
			return;
		C.r_Pass("xrn_moon", "xrn_moon", FALSE, FALSE, FALSE, TRUE, D3DBLEND_ONE, D3DBLEND_INVSRCALPHA);
		C.r_dx10Texture("s_sky0", "$user$sky0");
		C.r_dx10Texture("s_sky1", "$user$sky1");
		C.r_dx10Texture("s_moon", "fx\\fx_moon");
		C.r_dx10Sampler("smp_rtlinear");
		C.PassSET_ZB(FALSE, FALSE);
		C.r_End();
	}
};

CBlender_moon b_moon;
ref_shader sh_moon;
ref_shader sh_night_sky;
ref_geom geom_stars;
ID3DVertexBuffer* vb_stars = nullptr;

void create_stars()
{
	sh_night_sky.create(&b_night_sky, "xrn_night_sky");
	xr_vector<v_star> v(star_count * 4);
	for (u32 i = 0; i < star_count; ++i)
	{
		const catalogue_star& s = star_table[i];
		const float ra = float(s.ra) / 65536.f * PI_MUL_2, dec = float(s.dec) / 32767.f * PI_DIV_2;
		// the corners in the order of the quad index buffer
		static const Fvector2 corners[4] = {{-1.f, -1.f}, {-1.f, 1.f}, {1.f, -1.f}, {1.f, 1.f}};
		for (u32 c = 0; c < 4; ++c)
		{
			v_star& o = v[i * 4 + c];
			o.p.set(_cos(dec) * _cos(ra), _cos(dec) * _sin(ra), _sin(dec));
			o.color = u32(s.r) | u32(s.g) << 8 | u32(s.b) << 16 | u32(s.mag) << 24;
			o.corner = corners[c];
		}
	}
	R_CHK(dx10BufferUtils::CreateVertexBuffer(&vb_stars, v.data(), u32(v.size() * sizeof(v_star))));
	HW.stats_manager.increment_stats_vb(vb_stars);
	geom_stars.create(v_star_fvf, vb_stars, RCache.QuadIB);
}

void destroy_stars()
{
	sh_night_sky.destroy();
	sh_real_sky.destroy();
	sh_moon.destroy();
	geom_stars.destroy();
	if (vb_stars)
		HW.stats_manager.decrement_stats_vb(vb_stars);
	_RELEASE(vb_stars);
}

// 0 by day .. 1 at night: the weathers have dark skies from about 21:00 to 4:45
float night_strength(float seconds)
{
	const float h = seconds / 3600.f;
	const float k = h > 12.f ? (h - 20.4f) / 0.9f : (4.75f - h) / 0.75f;
	return clampr(k, 0.f, 1.f);
}

// from the equatorial frame of the catalogue to the world (x east, y up, z north) at the latitude of the Zone
void celestial_matrix(Fmatrix& M, float seconds)
{
	const float latitude = deg2rad(51.3f);
	const float sidereal_hours = 6.6f + 0.0657098f * float(g_game_day_of_year) + seconds / 3600.f * 1.0027379f;
	const float L = fmodf(sidereal_hours, 24.f) / 24.f * PI_MUL_2;
	const float sl = _sin(L), cl = _cos(L), sp = _sin(latitude), cp = _cos(latitude);
	M.identity();
	M.i.set(-sl, cp * cl, -sp * cl);
	M.j.set(cl, cp * sl, -sp * sl);
	M.k.set(0.f, sp, cp);
	M.translate_over(Device.vCameraPosition);
}

// where the sun really is, below the horizon at night (x east, y up, z north)
Fvector sun_position(float seconds)
{
	const float latitude = deg2rad(51.3f);
	const float dec = deg2rad(-23.44f) * _cos(PI_MUL_2 * float(g_game_day_of_year + 10) / 365.f);
	const float H = (seconds / 3600.f - 12.f) / 24.f * PI_MUL_2;
	const float sp = _sin(latitude), cp = _cos(latitude), sd = _sin(dec), cd = _cos(dec);
	return Fvector().set(-cd * _sin(H), sp * sd + cp * cd * _cos(H), cp * sd - sp * cd * _cos(H));
}

// a meteor now and then, about every four minutes: where it is (xyz, w: brightness) and where it came from
void meteor(Fvector4& head, Fvector4& tail)
{
	static float start = 0.f, length = 0.f;
	static Fvector from, to;
	const float now = Device.fTimeGlobal;
	head.set(0.f, 1.f, 0.f, 0.f);
	tail = head;
	if (start == 0.f || now < start - 1000.f)
		start = now + ::Random.randF(20.f, 240.f);
	if (now < start)
		return;
	if (length == 0.f)
	{
		length = ::Random.randF(.3f, .9f);
		const float a = ::Random.randF(0.f, PI_MUL_2), up = ::Random.randF(.3f, 1.2f);
		from.set(_cos(a) * _cos(up), _sin(up), _sin(a) * _cos(up));
		to.set(from).add(Fvector().random_dir().mul(.35f)).normalize();
	}
	const float k = (now - start) / length;
	if (k >= 1.f)
	{
		start = now + ::Random.randF(60.f, 420.f);
		length = 0.f;
		return;
	}
	Fvector h, b;
	h.lerp(from, to, k).normalize();
	b.lerp(from, to, _max(k - .3f, 0.f)).normalize();
	head.set(h.x, h.y, h.z, _sin(PI * k));
	tail.set(b.x, b.y, b.z, 0.f);
}

Fvector4 moon_at = {0.f, 1.f, 0.f, 0.f}; // where the moon was drawn last
u32 moon_frame = 0;
float moon_lit_share() { return .5f - .5f * _cos(g_game_moon_age * PI_MUL_2); }
}

// 0 day .. 1 night
float xrn_night_strength() { return night_strength(g_pGamePersistent->Environment().GetGameTime()); }

// true: the weather's flare is the moon and we draw it (dxLensFlareRender.cpp)
bool xrn_moon_drawn(LPCSTR flare)
{
	if (!flare || !strstr(flare, "moon") || !ShaderSet::active())
		return false;
	if (night_strength(g_pGamePersistent->Environment().GetGameTime()) <= 0.f)
		return false;
	static const bool picture = []
	{
		string_path fn;
		return !!FS.exist(fn, "$game_textures$", "fx\\fx_moon", ".dds");
	}();
	return picture;
}

// dir: from the viewer to the moon; right, up: the axes of the square
void xrn_moon_shader(const Fvector& dir, const Fvector& right, const Fvector& up)
{
	if (!sh_moon)
		sh_moon.create(&b_moon, "xrn_moon");
	CEnvironment& env = g_pGamePersistent->Environment();
	const Fvector sun = sun_position(env.GetGameTime());
	// the lit side points to the sun, how much of it we see comes from the date
	Fvector2 side = {sun.dotproduct(right), sun.dotproduct(up)};
	const float l = _max(_sqrt(side.x * side.x + side.y * side.y), 1e-3f);
	const float s = _abs(_sin(g_game_moon_age * PI_MUL_2)), c = _cos(g_game_moon_age * PI_MUL_2);
	moon_at.set(dir.x, dir.y, dir.z, 1.f);
	moon_frame = Device.dwFrame;
	RCache.set_Shader(sh_moon);
	RCache.set_CullMode(CULL_NONE);
	RCache.set_c("xrn_moon", side.x / l * s, side.y / l * s, -c, moon_lit_share());
	RCache.set_c("xrn_night", _cos(env.CurrentEnv->sky_rotation), _sin(env.CurrentEnv->sky_rotation),
	             env.CurrentEnv->weight, night_strength(env.GetGameTime()));
}
#endif

// realistic shader set: how bright the night's light is with this phase of the moon, 1 by day and with a full moon. Real
// moonlight falls off faster (a half moon gives a tenth); the nights stay playable.
float xrn_moonlight()
{
#ifdef USE_DX11
	if (ShaderSet::active())
	{
		CEnvironment& env = g_pGamePersistent->Environment();
		// lightning takes the moon's place for a moment and is far brighter than any moon of the weathers (0.1)
		const Fvector3& c = env.CurrentEnv->sun_color;
		const float moon = clampr((.2f - _max(c.x, _max(c.y, c.z))) / .08f, 0.f, 1.f);
		const float lit = moon_lit_share();
		return 1.f - .7f * (1.f - lit * lit) * night_strength(env.GetGameTime()) * moon;
	}
#endif
	return 1.f;
}

//////////////////////////////////////////////////////////////////////////
// half box def
static Fvector3 hbox_verts[24] =
{
	{-1.f, -1.f, -1.f}, {-1.f, -1.01f, -1.f}, // down
	{1.f, -1.f, -1.f}, {1.f, -1.01f, -1.f}, // down
	{-1.f, -1.f, 1.f}, {-1.f, -1.01f, 1.f}, // down
	{1.f, -1.f, 1.f}, {1.f, -1.01f, 1.f}, // down
	/* AVO: sky box stretch fix
	{-1.f,	 2.f,	-1.f}, {-1.f,	 1.f,	-1.f},
	{ 1.f,	 2.f,	-1.f}, { 1.f,	 1.f,	-1.f},
	{-1.f,	 2.f,	 1.f}, {-1.f,	 1.f,	 1.f},
	{ 1.f,	 2.f,	 1.f}, { 1.f,	 1.f,	 1.f},
	*/
	{-1.f, 1.f, -1.f}, {-1.f, 1.f, -1.f},
	{1.f, 1.f, -1.f}, {1.f, 1.f, -1.f},
	{-1.f, 1.f, 1.f}, {-1.f, 1.f, 1.f},
	{1.f, 1.f, 1.f}, {1.f, 1.f, 1.f},
	/* AVO: end */
	{-1.f, 0.f, -1.f}, {-1.f, -1.f, -1.f}, // half
	{1.f, 0.f, -1.f}, {1.f, -1.f, -1.f}, // half
	{1.f, 0.f, 1.f}, {1.f, -1.f, 1.f}, // half
	{-1.f, 0.f, 1.f}, {-1.f, -1.f, 1.f} // half
};
static u16 hbox_faces[20 * 3] =
{
	0, 2, 3,
	3, 1, 0,
	4, 5, 7,
	7, 6, 4,
	0, 1, 9,
	9, 8, 0,
	8, 9, 5,
	5, 4, 8,
	1, 3, 10,
	10, 9, 1,
	9, 10, 7,
	7, 5, 9,
	3, 2, 11,
	11, 10, 3,
	10, 11, 6,
	6, 7, 10,
	2, 0, 8,
	8, 11, 2,
	11, 8, 4,
	4, 6, 11
};

#pragma pack(push,1)
struct v_skybox
{
	Fvector3 p;
	u32 color;
	Fvector3 uv [2];

	void set(Fvector3& _p, u32 _c, Fvector3& _tc)
	{
		p = _p;
		color = _c;
		uv[0] = _tc;
		uv[1] = _tc;
	}
};

const u32 v_skybox_fvf = D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX2 | D3DFVF_TEXCOORDSIZE3(0) | D3DFVF_TEXCOORDSIZE3(1);

struct v_clouds
{
	Fvector3 p;
	u32 color;
	u32 intensity;

	void set(Fvector3& _p, u32 _c, u32 _i)
	{
		p = _p;
		color = _c;
		intensity = _i;
	}
};

const u32 v_clouds_fvf = D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_SPECULAR;
#pragma pack(pop)

void dxEnvDescriptorRender::Copy(IEnvDescriptorRender& _in)
{
	*this = *(dxEnvDescriptorRender*)&_in;
}

void dxEnvDescriptorMixerRender::Copy(IEnvDescriptorMixerRender& _in)
{
	dxEnvDescriptorMixerRender* other = (dxEnvDescriptorMixerRender*)&_in;

	clouds_r_textures.assign(other->clouds_r_textures.begin(), other->clouds_r_textures.end());
	clouds_r_textures.dwReference++;

	sky_r_textures.assign(other->sky_r_textures.begin(), other->sky_r_textures.end());
	sky_r_textures.dwReference++;

	sky_r_textures_env.assign(other->sky_r_textures_env.begin(), other->sky_r_textures_env.end());
	sky_r_textures_env.dwReference++;
}

void dxEnvironmentRender::Copy(IEnvironmentRender& _in)
{
	*this = *(dxEnvironmentRender*)&_in;
}

particles_systems::library_interface const& dxEnvironmentRender::particles_systems_library()
{
	return (RImplementation.PSLibrary);
}

void dxEnvDescriptorMixerRender::Destroy()
{
	sky_r_textures.clear();
	sky_r_textures_env.clear();
	clouds_r_textures.clear();
}

void dxEnvDescriptorMixerRender::Clear()
{
	std::pair<u32, ref_texture> zero = mk_pair(u32(0), ref_texture(0));
	sky_r_textures.clear();
	sky_r_textures.push_back(zero);
	sky_r_textures.push_back(zero);
	sky_r_textures.push_back(zero);

	sky_r_textures_env.clear();
	sky_r_textures_env.push_back(zero);
	sky_r_textures_env.push_back(zero);
	sky_r_textures_env.push_back(zero);

	clouds_r_textures.clear();
	clouds_r_textures.push_back(zero);
	clouds_r_textures.push_back(zero);
	clouds_r_textures.push_back(zero);
}

void dxEnvDescriptorMixerRender::lerp(IEnvDescriptorRender* inA, IEnvDescriptorRender* inB)
{
	dxEnvDescriptorRender* pA = (dxEnvDescriptorRender *)inA;
	dxEnvDescriptorRender* pB = (dxEnvDescriptorRender *)inB;

	sky_r_textures.clear();
	sky_r_textures.push_back(mk_pair(0, pA->sky_texture));
	sky_r_textures.push_back(mk_pair(1, pB->sky_texture));

	sky_r_textures_env.clear();

	sky_r_textures_env.push_back(mk_pair(0, pA->sky_texture_env));
	sky_r_textures_env.push_back(mk_pair(1, pB->sky_texture_env));

	clouds_r_textures.clear();
	clouds_r_textures.push_back(mk_pair(0, pA->clouds_texture));
	clouds_r_textures.push_back(mk_pair(1, pB->clouds_texture));
}

void dxEnvDescriptorRender::OnDeviceCreate(CEnvDescriptor& owner)
{
	dxEnvDescriptorMixerRender& mixRen = *(dxEnvDescriptorMixerRender*)&*g_pGamePersistent
	                                                                     ->Environment().CurrentEnv->m_pDescriptorMixer;

	if (owner.sky_texture_name.size())
	{
		sky_texture.create(owner.sky_texture_name.c_str());
		if (g_pGamePersistent->Environment().m_paused)
		{
			mixRen.sky_r_textures.clear();
			mixRen.sky_r_textures.push_back(mk_pair(0, sky_texture));
			mixRen.sky_r_textures.push_back(mk_pair(1, sky_texture));
		}
	}

	if (owner.sky_texture_env_name.size())
	{
		sky_texture_env.create(owner.sky_texture_env_name.c_str());
		// The combine pass copies this cube with surface_get and never applies it
		sky_texture_env->bNoEvict = true;
		if (g_pGamePersistent->Environment().m_paused)
		{
			mixRen.sky_r_textures_env.clear();
			mixRen.sky_r_textures_env.push_back(mk_pair(0, sky_texture_env));
			mixRen.sky_r_textures_env.push_back(mk_pair(1, sky_texture_env));
		}
	}

	if (owner.clouds_texture_name.size())
	{
		clouds_texture.create(owner.clouds_texture_name.c_str());
		if (g_pGamePersistent->Environment().m_paused)
		{
			mixRen.clouds_r_textures.clear();
			mixRen.clouds_r_textures.push_back(mk_pair(0, clouds_texture));
			mixRen.clouds_r_textures.push_back(mk_pair(1, clouds_texture));
		}
	}
}

void dxEnvDescriptorRender::OnDeviceDestroy()
{
	sky_texture.destroy();
	sky_texture_env.destroy();
	clouds_texture.destroy();
}

dxEnvironmentRender::dxEnvironmentRender()
{
	tsky0 = DEV->_CreateTexture("$user$sky0");
	tsky1 = DEV->_CreateTexture("$user$sky1");
}

// realistic shader set: the current weather's cloud textures for cloud shadows (shaders_realistic/r3/xrn_sun.h)
static ref_texture xrn_clouds[2];

void dxEnvironmentRender::OnFrame(CEnvironment& env)
{
	PROF_EVENT("EnvironmentRender::OnFrame", PROF_CAT(Rendering));
	dxEnvDescriptorMixerRender& mixRen = *(dxEnvDescriptorMixerRender*)&*env.CurrentEnv->m_pDescriptorMixer;

	if (::Render->get_generation() == IRender_interface::GENERATION_R2)
	{
		//. very very ugly hack
		if (HW.Caps.raster_major >= 3 && HW.Caps.geometry.bVTF)
		{
			// tonemapping in VS
			mixRen.sky_r_textures.push_back(mk_pair(u32(D3DVERTEXTEXTURESAMPLER0), tonemap)); //. hack
			mixRen.sky_r_textures_env.push_back(mk_pair(u32(D3DVERTEXTEXTURESAMPLER0), tonemap)); //. hack
			mixRen.clouds_r_textures.push_back(mk_pair(u32(D3DVERTEXTEXTURESAMPLER0), tonemap)); //. hack
		}
		else
		{
			// tonemapping in PS
			mixRen.sky_r_textures.push_back(mk_pair(2, tonemap)); //. hack
			mixRen.sky_r_textures_env.push_back(mk_pair(2, tonemap)); //. hack
			mixRen.clouds_r_textures.push_back(mk_pair(2, tonemap)); //. hack
		}
	}

	//. Setup skybox textures, somewhat ugly
	ID3DBaseTexture* e0 = mixRen.sky_r_textures[0].second->surface_get();
	ID3DBaseTexture* e1 = mixRen.sky_r_textures[1].second->surface_get();

	tsky0->surface_set(e0);
	_RELEASE(e0);
	tsky1->surface_set(e1);
	_RELEASE(e1);

	if (ShaderSet::active())
	{
		for (u32 i = 0; i < 2; ++i)
		{
			if (!xrn_clouds[i])
				xrn_clouds[i] = DEV->_CreateTexture(i ? "$user$xrn_clouds1" : "$user$xrn_clouds0");
			CTexture* src = mixRen.clouds_r_textures.size() > i ? mixRen.clouds_r_textures[i].second._get() : nullptr;
			ID3DBaseTexture* c = src ? src->surface_get() : nullptr;
			xrn_clouds[i]->surface_set(c);
			_RELEASE(c);
		}
	}

	// ******************** Environment params (setting)
#if defined(USE_DX10) || defined(USE_DX11)
	//	TODO: DX10: Implement environment parameters setting for DX10 (if necessary)
#else	//	USE_DX10

#if		RENDER==R_R1
	Fvector3 fog_color = env.CurrentEnv->fog_color;
	fog_color.mul(ps_r1_fog_luminance);
#else	//	RENDER==R_R1
	Fvector3& fog_color = env.CurrentEnv->fog_color;
#endif	//	RENDER==R_R1

	CHK_DX(HW.pDevice->SetRenderState( D3DRS_FOGCOLOR, color_rgba_f(fog_color.x,fog_color.y,fog_color.z,0) ));
	CHK_DX(HW.pDevice->SetRenderState( D3DRS_FOGSTART, *(u32 *)(&env.CurrentEnv->fog_near) ));
	CHK_DX(HW.pDevice->SetRenderState( D3DRS_FOGEND, *(u32 *)(&env.CurrentEnv->fog_far) ));
#endif	//	USE_DX10
}

void dxEnvironmentRender::OnLoad()
{
	tonemap = DEV->_CreateTexture("$user$tonemap"); //. hack
}

void dxEnvironmentRender::OnUnload()
{
	tonemap = 0;
}

void dxEnvironmentRender::RenderSky(CEnvironment& env, bool OnlyMV)
{
	PROF_EVENT("EnvironmentRender::RenderSky", PROF_CAT(Rendering));
	// clouds_sh.create		("clouds","null");
	//. this is the bug-fix for the case when the sky is broken
	//. for some unknown reason the geoms happen to be invalid sometimes
	//. if vTune show this in profile, please add simple cache (move-to-forward last found) 
	//. to the following functions:
	//.		CResourceManager::_CreateDecl
	//.		CResourceManager::CreateGeom
	if (env.bNeed_re_create_env)
	{
		sh_2sky.create(&m_b_skybox, "skybox_2t");
		sh_2geom.create(v_skybox_fvf, RCache.Vertex.Buffer(), RCache.Index.Buffer());
		clouds_sh.create("clouds", "null");
		clouds_geom.create(v_clouds_fvf, RCache.Vertex.Buffer(), RCache.Index.Buffer());
		env.bNeed_re_create_env = FALSE;
	}
	::Render->rmFar();

	dxEnvDescriptorMixerRender& mixRen = *(dxEnvDescriptorMixerRender*)&*env.CurrentEnv->m_pDescriptorMixer;

	// draw sky box
	Fmatrix mSky;
	mSky.rotateY(env.CurrentEnv->sky_rotation);
	mSky.translate_over(Device.vCameraPosition);

	u32 i_offset, v_offset;
	u32 C = color_rgba(iFloor(env.CurrentEnv->sky_color.x * 255.f), iFloor(env.CurrentEnv->sky_color.y * 255.f),
	                   iFloor(env.CurrentEnv->sky_color.z * 255.f), iFloor(env.CurrentEnv->weight * 255.f));

	// Fill index buffer
	u16* pib = RCache.Index.Lock(20 * 3, i_offset);
	CopyMemory(pib, hbox_faces, 20*3*2);
	RCache.Index.Unlock(20 * 3);

	// Fill vertex buffer
	v_skybox* pv = (v_skybox*)RCache.Vertex.Lock(12, sh_2geom.stride(), v_offset);
	for (u32 v = 0; v < 12; v++) pv[v].set(hbox_verts[v * 2], C, hbox_verts[v * 2 + 1]);
	RCache.Vertex.Unlock(12, sh_2geom.stride());

	// Apply skybox matrix
	RCache.set_xform_world(mSky);

	if (OnlyMV)
	{
		RCache.set_xform_world_prev(mSky_prev);
		mSky_prev = mSky;

		RCache.set_Geometry(sh_2geom);
		RCache.set_Shader(sh_2sky);
		RCache.set_Element(sh_2sky->E[1]);
		RCache.Render(D3DPT_TRIANGLELIST, v_offset, 0, 12, i_offset, 20);

		RCache.set_xform_world_prev(Fidentity);
	}
	else
	{
		RCache.set_Geometry(sh_2geom);
		RCache.set_Shader(sh_2sky);
		RCache.set_Element(sh_2sky->E[0]);
		RCache.set_Textures(&mixRen.sky_r_textures);
		RCache.Render(D3DPT_TRIANGLELIST, v_offset, 0, 12, i_offset, 20);

#ifdef USE_DX11
		if (ShaderSet::active() && xrn_sky_drawn())
		{
			if (!sh_real_sky)
				sh_real_sky.create(&b_real_sky, "xrn_real_sky");
			RCache.set_Shader(sh_real_sky);
			RCache.set_CullMode(CULL_NONE);
			RCache.set_c("xrn_night", _cos(env.CurrentEnv->sky_rotation), _sin(env.CurrentEnv->sky_rotation),
			             env.CurrentEnv->weight, 0.f);
			RCache.Render(D3DPT_TRIANGLELIST, v_offset, 0, 12, i_offset, 20);
		}
		const float night = ShaderSet::active() ? night_strength(env.GetGameTime()) : 0.f;
		if (night > 0.f || (ShaderSet::active() && g_xrn_flash.w > 0.f && !xrn_sky_drawn()))
		{
			if (!vb_stars)
				create_stars();
			Fmatrix celestial;
			celestial_matrix(celestial, env.GetGameTime());
			RCache.set_xform_world(celestial);
			const Fvector4 params = {_cos(env.CurrentEnv->sky_rotation), _sin(env.CurrentEnv->sky_rotation),
			                         env.CurrentEnv->weight, night};
			// the glow of the clear night sky and the Milky Way, on the sky box
			RCache.set_Shader(sh_night_sky);
			RCache.set_CullMode(CULL_NONE); // the celestial frame is right-handed: its matrix mirrors the box
			RCache.set_c("xrn_night", params);
			Fvector4 head, tail;
			meteor(head, tail);
			RCache.set_c("xrn_meteor_head", head);
			RCache.set_c("xrn_meteor_tail", tail);
			RCache.Render(D3DPT_TRIANGLELIST, v_offset, 0, 12, i_offset, 20);
			RCache.set_Geometry(geom_stars);
			RCache.set_Element(sh_night_sky->E[1]);
			RCache.set_CullMode(CULL_NONE);
			RCache.set_c("xrn_night", params);
			moon_at.w = Device.dwFrame - moon_frame < 5 ? 1.f : 0.f;
			RCache.set_c("xrn_moon_at", moon_at);
			RCache.Render(D3DPT_TRIANGLELIST, 0, 0, star_count * 4, 0, star_count * 2);
			RCache.set_xform_world(mSky);
		}
#endif
	}

	// Sun
	::Render->rmNormal();

	if (!OnlyMV)
	{
#if	RENDER!=R_R1
		//
		// This hack is done to make sure that the state is set for sure:
		// The state may be not set by RCache if the state is changed using API SetRenderState() function before 
		// and the RCache flag will remain unchanged to it's old value. 
		// 
		RCache.set_Z(FALSE);
		RCache.set_Z(TRUE);
		env.eff_LensFlare->Render(TRUE, FALSE, FALSE);
		RCache.set_Z(FALSE);
#else
		env.eff_LensFlare->Render(TRUE, FALSE, FALSE);
#endif
	}
}

void dxEnvironmentRender::RenderClouds(CEnvironment& env)
{
	PROF_EVENT("EnvironmentRender::RenderClouds", PROF_CAT(Rendering));
	::Render->rmFar();

	Fmatrix mXFORM, mScale;
	mScale.scale(10, 0.4f, 10);
	mXFORM.rotateY(env.CurrentEnv->sky_rotation);
	mXFORM.mulB_43(mScale);
	mXFORM.translate_over(Device.vCameraPosition);

	Fvector wd0, wd1;
	Fvector4 wind_dir;
	wd0.setHP(PI_DIV_4, 0);
	wd1.setHP(PI_DIV_4 + PI_DIV_8, 0);
	wind_dir.set(wd0.x, wd0.z, wd1.x, wd1.z).mul(0.5f).add(0.5f).mul(255.f);
	u32 i_offset, v_offset;
	u32 C0 = color_rgba(iFloor(wind_dir.x), iFloor(wind_dir.y), iFloor(wind_dir.w), iFloor(wind_dir.z));
	u32 C1 = color_rgba(iFloor(env.CurrentEnv->clouds_color.x * 255.f), iFloor(env.CurrentEnv->clouds_color.y * 255.f),
	                    iFloor(env.CurrentEnv->clouds_color.z * 255.f), iFloor(env.CurrentEnv->clouds_color.w * 255.f));

	// Fill index buffer
	u16* pib = RCache.Index.Lock(env.CloudsIndices.size(), i_offset);
	CopyMemory(pib, &env.CloudsIndices.front(), env.CloudsIndices.size()*sizeof(u16));
	RCache.Index.Unlock(env.CloudsIndices.size());

	// Fill vertex buffer
	v_clouds* pv = (v_clouds*)RCache.Vertex.Lock(env.CloudsVerts.size(), clouds_geom.stride(), v_offset);
	for (FvectorIt it = env.CloudsVerts.begin(); it != env.CloudsVerts.end(); it++, pv++)
		pv->set(*it, C0, C1);
	RCache.Vertex.Unlock(env.CloudsVerts.size(), clouds_geom.stride());

	// Render
	RCache.set_xform_world(mXFORM);
	RCache.set_Geometry(clouds_geom);
	RCache.set_Shader(clouds_sh);
	dxEnvDescriptorMixerRender& mixRen = *(dxEnvDescriptorMixerRender*)&*env.CurrentEnv->m_pDescriptorMixer;
	RCache.set_Textures(&mixRen.clouds_r_textures);
	RCache.Render(D3DPT_TRIANGLELIST, v_offset, 0, env.CloudsVerts.size(), i_offset, env.CloudsIndices.size() / 3);

	::Render->rmNormal();
}

void dxEnvironmentRender::OnDeviceCreate()
{
	sh_2sky.create(&m_b_skybox, "skybox_2t");
	sh_2geom.create(v_skybox_fvf, RCache.Vertex.Buffer(), RCache.Index.Buffer());
	clouds_sh.create("clouds", "null");
	clouds_geom.create(v_clouds_fvf, RCache.Vertex.Buffer(), RCache.Index.Buffer());
}

void dxEnvironmentRender::OnDeviceDestroy()
{
	tsky0->surface_set(NULL);
	tsky1->surface_set(NULL);
	for (ref_texture& t : xrn_clouds)
	{
		if (t)
			t->surface_set(NULL);
		t.destroy();
	}

#ifdef USE_DX11
	destroy_stars();
#endif
	sh_2sky.destroy();
	sh_2geom.destroy();
	clouds_sh.destroy();
	clouds_geom.destroy();
}
