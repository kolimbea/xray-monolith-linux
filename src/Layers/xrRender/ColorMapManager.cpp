#include "stdafx.h"
#include "ColorMapManager.h"

#include "dxRenderDeviceRender.h"


ColorMapManager::ColorMapManager()
{
	m_CMap[0] = dxRenderDeviceRender::Instance().Resources->_CreateTexture("$user$cmap0");
	m_CMap[1] = dxRenderDeviceRender::Instance().Resources->_CreateTexture("$user$cmap1");
}

void ColorMapManager::SetTextures(const shared_str& tex0, const shared_str& tex1)
{
	UpdateTexture(tex0, 0);
	UpdateTexture(tex1, 1);
}


void ColorMapManager::UpdateTexture(const shared_str& strTexName, int iTex)
{
	if (strTexName == m_strCMap[iTex]) return;

	ID3DBaseTexture* e0 = nullptr;
	if (strTexName.size())
	{
		map_TexIt I = m_TexCache.find(strTexName);
		if (I == m_TexCache.end())
		{
			ref_texture tmp;
			tmp.create(strTexName.c_str());
			// The cache copies this map with surface_get on later uses and never applies it
			tmp->bNoEvict = true;
			I = m_TexCache.insert(mk_pair(strTexName, tmp)).first;
		}
		e0 = I->second->surface_get();
	}
	const bool missing = strTexName.size() && !e0;
	m_CMap[iTex]->surface_set(e0);
	_RELEASE(e0);
	// A new texture is loaded on a worker thread (_CreateTexture) and has no surface until then: keep the
	// name unset while the surface is missing, so the next frame's call (CCameraManager::ApplyDevice sets
	// the maps every frame) takes it once loaded instead of keeping the empty map for the whole effect.
	m_strCMap[iTex] = missing ? shared_str() : strTexName;
}
