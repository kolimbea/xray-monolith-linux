#include "stdafx.h"
#include "dx10ConstantBuffer.h"

#include "dx10BufferUtils.h"
#include "../xrRender/dxRenderDeviceRender.h"
#if defined(USE_VK)
#include "../xrRenderVK/vkCore.h"
#include "../xrRender/ab_select.h"
#endif

// T-0082 constant buffer dedup (see dx10ConstantBuffer.h). All of it runs on the render thread: every write goes
// through the single global RCache (R_constants::GetCBuffer), so the counters are plain integers.
bool dx10ConstantBuffer::s_dedup = false;
u32 dx10ConstantBuffer::s_dedup_frame = u32(-1);
u32 dx10ConstantBuffer::s_writes = 0;
u32 dx10ConstantBuffer::s_skipped = 0;
u32 dx10ConstantBuffer::s_uploads = 0;
u32 dx10ConstantBuffer::s_would = 0;

void dx10ConstantBuffer::DedupFrame()
{
	s_dedup_frame = Device.dwFrame;
	static const bool env = [] {
		const char* v = getenv("XR_CB_DEDUP");
		return v && *v && *v != '0';
	}();
	if (!env)
		return;
	bool on = true;
#if defined(USE_VK)
	if (xrvk::ab_old_path("cb_dedup"))
		on = false;
#endif
	s_dedup = on;
	if (!on)
		return;
	// counted frames are the ones with dedup on (only variant B windows under XR_VK_AB)
	static u32 frames = 0;
	if (++frames < 3000)
		return;
	const double n = frames;
	Msg("* cb dedup: %u frames, uploads %.0f/frame (was %.0f), writes %.0f/frame, skipped %.1f%%", frames,
	    s_uploads / n, s_would / n, s_writes / n, s_writes ? 100.0 * s_skipped / s_writes : 0.0);
	frames = 0;
	s_writes = s_skipped = s_uploads = s_would = 0;
}

dx10ConstantBuffer::~dx10ConstantBuffer()
{
	if (Device.m_pRender && DEV)
		DEV->_DeleteConstantBuffer(this);
	//	Flush();
	_RELEASE(m_pBuffer);
	xr_free(m_pBufferData);
}

dx10ConstantBuffer::dx10ConstantBuffer(ID3DShaderReflectionConstantBuffer* pTable)
	: m_bChanged(true)
{
	D3D_SHADER_BUFFER_DESC Desc;

	CHK_DX(pTable->GetDesc(&Desc));

	m_strBufferName._set(Desc.Name);
	m_eBufferType = Desc.Type;
	m_uiBufferSize = Desc.Size;

	//	Fill member list with variable descriptions
	m_MembersList.resize(Desc.Variables);
	m_MembersNames.resize(Desc.Variables);
	for (u32 i = 0; i < Desc.Variables; ++i)
	{
		ID3DShaderReflectionVariable* pVar;
		ID3DShaderReflectionType* pType;

		D3D_SHADER_VARIABLE_DESC var_desc;

		pVar = pTable->GetVariableByIndex(i);
		VERIFY(pVar);
		pType = pVar->GetType();
		VERIFY(pType);
		pType->GetDesc(&m_MembersList[i]);
		//	Buffers with the same layout can contain totally different members
		CHK_DX(pVar->GetDesc(&var_desc));
		m_MembersNames[i] = var_desc.Name;
	}

	m_uiMembersCRC = crc32(&m_MembersList[0], Desc.Variables * sizeof(m_MembersList[0]));

	R_CHK(dx10BufferUtils::CreateConstantBuffer(&m_pBuffer, Desc.Size));
	VERIFY(m_pBuffer);
	m_pBufferData = xr_malloc(Desc.Size);
	VERIFY(m_pBufferData);
}

bool dx10ConstantBuffer::Similar(dx10ConstantBuffer& _in)
{
	if (m_strBufferName._get() != _in.m_strBufferName._get())
		return false;

	if (m_eBufferType != _in.m_eBufferType)
		return false;

	if (m_uiMembersCRC != _in.m_uiMembersCRC)
		return false;

	if (m_MembersList.size() != _in.m_MembersList.size())
		return false;

	if (memcmp(&m_MembersList[0], &_in.m_MembersList[0], m_MembersList.size() * sizeof(m_MembersList[0])))
		return false;

	VERIFY(m_MembersNames.size() == _in.m_MembersNames.size());

	int iMemberNum = m_MembersNames.size();
	for (int i = 0; i < iMemberNum; ++i)
	{
		if (m_MembersNames[i].c_str() != _in.m_MembersNames[i].c_str())
			return false;
	}

	return true;
}

void dx10ConstantBuffer::Flush()
{
    if (m_bTouched) // set only while dedup is on: one branch more than before when it is off
    {
        m_bTouched = false;
        ++s_would; // written since the last Flush: an upload without dedup
        if (m_bChanged)
            ++s_uploads;
    }
    if (m_bChanged)
    {
        void    *pData;
#ifdef USE_DX11
        D3D11_MAPPED_SUBRESOURCE    pSubRes;
        CHK_DX(HW.pContext->Map(m_pBuffer, 0, D3D_MAP_WRITE_DISCARD, 0, &pSubRes));
        pData = pSubRes.pData;
#else
        CHK_DX(m_pBuffer->Map(D3D_MAP_WRITE_DISCARD, 0, &pData));
#endif
        VERIFY(pData);
        VERIFY(m_pBufferData);
        CopyMemory(pData, m_pBufferData, m_uiBufferSize);
#ifdef USE_DX11
        HW.pContext->Unmap(m_pBuffer, 0);
#else
        m_pBuffer->Unmap();
#endif
        m_bChanged = false;
    }
}
