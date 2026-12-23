#include "stdafx.h"
#include "dxLensFlareRender.h"
#include "../../xrEngine/xr_efflensflare.h"
#include "../../xrEngine/IGame_Persistent.h"
#define MAX_Flares	24

#define FAR_DIST g_pGamePersistent->Environment().CurrentEnv->far_plane

void dxFlareRender::Copy(IFlareRender& _in)
{
	*this = *(dxFlareRender*)&_in;
}

void dxFlareRender::CreateShader(LPCSTR sh_name, LPCSTR tex_name)
{
	if (tex_name && tex_name[0])
		hShader.create(sh_name, tex_name);
}

void dxFlareRender::DestroyShader()
{
	hShader.destroy();
}

void dxLensFlareRender::Copy(ILensFlareRender& _in)
{
	*this = *(dxLensFlareRender*)&_in;
}

#ifdef USE_DX11
// dxEnvironmentRender.cpp: the moon of the realistic shader set
bool xrn_moon_drawn(LPCSTR flare);
void xrn_moon_shader(const Fvector& dir, const Fvector& right, const Fvector& up);
#endif

void dxLensFlareRender::Render(CLensFlare& owner, BOOL bSun, BOOL bFlares, BOOL bGradient)
{
	PROF_EVENT("dxLensFlareRender::Render", PROF_CAT(VFX));
	Fcolor dwLight;
	Fcolor color;
	Fvector vec, vecSx, vecSy;
	Fvector vecDx, vecDy;

	dwLight.set(owner.LightColor);
	svector<ref_shader,MAX_Flares> _2render;

	u32 VS_Offset;
	FVF::LIT* pv = (FVF::LIT*)RCache.Vertex.Lock(MAX_Flares * 4, hGeom.stride(), VS_Offset);

	float fDistance = FAR_DIST * 0.75f;

	bool own_moon = false;
#ifdef USE_DX11
	Fvector moon_dir, moon_right, moon_up;
	if (bSun && xrn_moon_drawn(owner.m_Current->section.c_str()))
	{
		own_moon = true;
		moon_dir.sub(owner.vecLight, Device.vCameraPosition).normalize();
		moon_right.crossproduct(Fvector().set(0.f, 1.f, 0.f), moon_dir).normalize_safe();
		moon_up.crossproduct(moon_dir, moon_right);
		// twice its real size of half a degree: a screen shows the world smaller than the eye sees it
		const float size = fDistance * tanf(deg2rad(.5f)) * 8.f;
		Fvector at;
		at.mad(Device.vCameraPosition, moon_dir, fDistance);
		const u32 c = color_rgba(255, 255, 255, iFloor(owner.m_StateBlend * 255.f));
		static const Fvector2 corners[4] = {{0.f, 0.f}, {0.f, 1.f}, {1.f, 0.f}, {1.f, 1.f}};
		for (const Fvector2& k : corners)
		{
			Fvector p;
			p.mad(at, moon_right, (k.x * 2.f - 1.f) * size).mad(moon_up, (k.y * 2.f - 1.f) * size);
			pv->set(p.x, p.y, p.z, c, k.x, k.y);
			pv++;
		}
		_2render.push_back(ref_shader());
	}
#endif
	if (bSun && !own_moon)
	{
		if (owner.m_Current->m_Flags.is(CLensFlareDescriptor::flSource))
		{
			vecSx.mul(owner.vecX, owner.m_Current->m_Source.fRadius * fDistance);
			vecSy.mul(owner.vecY, owner.m_Current->m_Source.fRadius * fDistance);
			if (owner.m_Current->m_Source.ignore_color) color.set(1.f, 1.f, 1.f, 1.f);
			else color.set(dwLight);
			color.a *= owner.m_StateBlend;
			u32 c = color.get();
			pv->set(owner.vecLight.x + vecSx.x - vecSy.x, owner.vecLight.y + vecSx.y - vecSy.y,
			        owner.vecLight.z + vecSx.z - vecSy.z, c, 0, 0);
			pv++;
			pv->set(owner.vecLight.x + vecSx.x + vecSy.x, owner.vecLight.y + vecSx.y + vecSy.y,
			        owner.vecLight.z + vecSx.z + vecSy.z, c, 0, 1);
			pv++;
			pv->set(owner.vecLight.x - vecSx.x - vecSy.x, owner.vecLight.y - vecSx.y - vecSy.y,
			        owner.vecLight.z - vecSx.z - vecSy.z, c, 1, 0);
			pv++;
			pv->set(owner.vecLight.x - vecSx.x + vecSy.x, owner.vecLight.y - vecSx.y + vecSy.y,
			        owner.vecLight.z - vecSx.z + vecSy.z, c, 1, 1);
			pv++;
			_2render.push_back(((dxFlareRender*)&*owner.m_Current->m_Source.m_pRender)->hShader);
		}
	}
	if (owner.fBlend >= EPS_L)
	{
		if (bFlares)
		{
			vecDx.normalize(owner.vecAxis);
			vecDy.crossproduct(vecDx, owner.vecDir);
			if (owner.m_Current->m_Flags.is(CLensFlareDescriptor::flFlare))
			{
				for (CLensFlareDescriptor::FlareIt it = owner.m_Current->m_Flares.begin(); it != owner
				                                                                                 .m_Current->m_Flares.
				                                                                                 end(); it++)
				{
					CLensFlareDescriptor::SFlare& F = *it;
					vec.mul(owner.vecAxis, F.fPosition);
					vec.add(owner.vecCenter);
					vecSx.mul(vecDx, F.fRadius * fDistance);
					vecSy.mul(vecDy, F.fRadius * fDistance);
					float cl = F.fOpacity * owner.fBlend * owner.m_StateBlend;
					color.set(dwLight);
					color.mul_rgba(cl);
					u32 c = color.get();
					pv->set(vec.x + vecSx.x - vecSy.x, vec.y + vecSx.y - vecSy.y, vec.z + vecSx.z - vecSy.z, c, 0, 0);
					pv++;
					pv->set(vec.x + vecSx.x + vecSy.x, vec.y + vecSx.y + vecSy.y, vec.z + vecSx.z + vecSy.z, c, 0, 1);
					pv++;
					pv->set(vec.x - vecSx.x - vecSy.x, vec.y - vecSx.y - vecSy.y, vec.z - vecSx.z - vecSy.z, c, 1, 0);
					pv++;
					pv->set(vec.x - vecSx.x + vecSy.x, vec.y - vecSx.y + vecSy.y, vec.z - vecSx.z + vecSy.z, c, 1, 1);
					pv++;
					_2render.push_back(((dxFlareRender*)&*it->m_pRender)->hShader);
				}
			}
		}
		// gradient
		if (bGradient && (owner.fGradientValue >= EPS_L))
		{
			if (owner.m_Current->m_Flags.is(CLensFlareDescriptor::flGradient))
			{
				vecSx.mul(owner.vecX, owner.m_Current->m_Gradient.fRadius * owner.fGradientValue * fDistance);
				vecSy.mul(owner.vecY, owner.m_Current->m_Gradient.fRadius * owner.fGradientValue * fDistance);

				color.set(dwLight);
				color.mul_rgba(owner.fGradientValue * owner.m_StateBlend);

				u32 c = color.get();
				pv->set(owner.vecLight.x + vecSx.x - vecSy.x, owner.vecLight.y + vecSx.y - vecSy.y,
				        owner.vecLight.z + vecSx.z - vecSy.z, c, 0, 0);
				pv++;
				pv->set(owner.vecLight.x + vecSx.x + vecSy.x, owner.vecLight.y + vecSx.y + vecSy.y,
				        owner.vecLight.z + vecSx.z + vecSy.z, c, 0, 1);
				pv++;
				pv->set(owner.vecLight.x - vecSx.x - vecSy.x, owner.vecLight.y - vecSx.y - vecSy.y,
				        owner.vecLight.z - vecSx.z - vecSy.z, c, 1, 0);
				pv++;
				pv->set(owner.vecLight.x - vecSx.x + vecSy.x, owner.vecLight.y - vecSx.y + vecSy.y,
				        owner.vecLight.z - vecSx.z + vecSy.z, c, 1, 1);
				pv++;
				_2render.push_back(((dxFlareRender*)&*owner.m_Current->m_Gradient.m_pRender)->hShader);
			}
		}
	}
	RCache.Vertex.Unlock(_2render.size() * 4, hGeom.stride());

	RCache.set_xform_world(Fidentity);
	RCache.set_Geometry(hGeom);
	for (u32 i = 0; i < _2render.size(); i++)
	{
#ifdef USE_DX11
		if (own_moon && i == 0)
		{
			xrn_moon_shader(moon_dir, moon_right, moon_up);
			RCache.Render(D3DPT_TRIANGLELIST, VS_Offset, 0, 4, 0, 2);
			continue;
		}
#endif
		if (_2render[i])
		{
			u32 vBase = i * 4 + VS_Offset;
			RCache.set_Shader(_2render[i]);
			RCache.Render(D3DPT_TRIANGLELIST, vBase, 0, 4, 0, 2);
		}
	}
}

void dxLensFlareRender::OnDeviceCreate()
{
	hGeom.create(FVF::F_LIT, RCache.Vertex.Buffer(), RCache.QuadIB);
}

void dxLensFlareRender::OnDeviceDestroy()
{
	hGeom.destroy();
}
