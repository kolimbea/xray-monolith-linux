#include "stdafx.h"
#include "dxWallMarkArray.h"

#include "dxUIShader.h"

#ifdef USE_DX11
#include "blenders/Blender.h"
#include "blenders/Blender_Recorder.h"
#include "../../xrCore/ShaderSet.h"

namespace
{
// realistic shader set: blood (shaders_realistic/r3/xrn_blood.ps) over the colour of the surface
class CBlender_xrn_blood : public IBlender
{
public:
	virtual LPCSTR getComment() { return "INTERNAL: blood"; }
	virtual BOOL canBeDetailed() { return FALSE; }
	virtual BOOL canBeLMAPped() { return FALSE; }
	virtual void Compile(CBlender_Compile& C)
	{
		IBlender::Compile(C);
		if (C.iElement)
			return;
		C.r_Pass("xrn_blood", "xrn_blood", FALSE, TRUE, FALSE, TRUE, D3DBLEND_SRCALPHA, D3DBLEND_INVSRCALPHA);
		C.r_dx10Texture("s_base", C.L_textures[0]);
		C.r_dx10Sampler("smp_base");
		C.r_End();
	}
};
CBlender_xrn_blood b_blood;
}
#endif

void dxWallMarkArray::Copy(IWallMarkArray& _in)
{
	*this = *(dxWallMarkArray*)&_in;
}

dxWallMarkArray::~dxWallMarkArray()
{
	for (ShaderIt it = m_CollideMarks.begin(); it != m_CollideMarks.end(); ++it)
		it->destroy();
}

void dxWallMarkArray::AppendMark(LPCSTR s_textures)
{
	ref_shader s;

#if defined(USE_DX11)

	LPCSTR sh_name = "effects\\wallmark";

	if (ShaderSet::active() && strstr(s_textures, "wm_blood"))
	{
		s.create(&b_blood, "xrn_blood", s_textures);
		m_CollideMarks.push_back(s);
		return;
	}

	if (RImplementation.o.ssfx_blood)
	{
		// Use the blood shader for any texture with the name wm_blood_*
		if (strstr(s_textures, "wm_blood_"))
			sh_name = "effects\\wallmark_blood";
	}

	s.create(sh_name, s_textures);

#else
	s.create("effects\\wallmark", s_textures);
#endif

	m_CollideMarks.push_back(s);
}

void dxWallMarkArray::clear()
{
	return m_CollideMarks.clear();
}

bool dxWallMarkArray::empty()
{
	return m_CollideMarks.empty();
}

wm_shader dxWallMarkArray::GenerateWallmark()
{
	wm_shader res;
	if (!m_CollideMarks.empty())
		((dxUIShader*)&*res)->hShader = m_CollideMarks[::Random.randI(0, m_CollideMarks.size())];
	return res;
}

ref_shader* dxWallMarkArray::dxGenerateWallmark()
{
	return m_CollideMarks.empty() ? NULL : &m_CollideMarks[::Random.randI(0, m_CollideMarks.size())];
}
