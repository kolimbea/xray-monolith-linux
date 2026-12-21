#ifndef	dx10ConstantBuffer_included
#define	dx10ConstantBuffer_included
#pragma once

struct R_constant;
struct R_constant_load;

class dx10ConstantBuffer : public xr_resource_named
{
public:
	dx10ConstantBuffer(ID3DShaderReflectionConstantBuffer* pTable);
	~dx10ConstantBuffer();

	bool Similar(dx10ConstantBuffer& _in);
	ID3DBuffer* GetBuffer() { return m_pBuffer; }

	void Flush();

	//	Set copy data into constant buffer
	//	Plain buffer member
	void set(R_constant* C, R_constant_load& L, const Fmatrix& A);
	void set(R_constant* C, R_constant_load& L, const Fvector4& A);
	void set(R_constant* C, R_constant_load& L, float A);
	void set(R_constant* C, R_constant_load& L, int A);
	//	Array buffer member
	void seta(R_constant* C, R_constant_load& L, u32 e, const Fmatrix& A);
	void seta(R_constant* C, R_constant_load& L, u32 e, const Fvector4& A);
	//	T-0092: float4 array rows [first, first + rows) in one Write, the same bytes as rows seta(e) calls
	void seta_rows(R_constant* C, R_constant_load& L, u32 first, const Fvector4* src, u32 rows);
	//	Raw bytes over the declared size, the tail past the data is zeroed
	void set_bytes(R_constant_load& L, const void* data, u32 bytes);

	void* AccessDirect(R_constant_load& L, u32 DataSize);

	// XR_CB_DEDUP=1: writers compare with the CPU shadow and only mark the buffer changed when the bytes differ
	// (with XR_VK_AB only in variant B windows). s_dedup is the gate of the current frame, refreshed by DedupFrame
	// from R_constants::flush_cache once per frame. Render thread only (the single RCache).
	static bool s_dedup;
	static u32 s_dedup_frame;
	static void DedupFrame();

private:
	void Write(u32 offset, const void* src, u32 size);

	static u32 s_writes, s_skipped, s_uploads, s_would;

private:
	shared_str m_strBufferName;
	D3D_CBUFFER_TYPE m_eBufferType;

	//	Buffer data description
	u32 m_uiMembersCRC;
	xr_vector<D3D_SHADER_TYPE_DESC> m_MembersList;
	xr_vector<shared_str> m_MembersNames;

	ID3DBuffer* m_pBuffer;
	u32 m_uiBufferSize; //	Cache buffer size for debug validation
	void* m_pBufferData;
	bool m_bChanged;
	bool m_bTouched = false; // written (changed or not) since the last Flush while dedup was on: counter only

	static const u32 lineSize = sizeof(Fvector4);

	//	Never try to copy objects of this class due to the pointer and autoptr members
	dx10ConstantBuffer(const dx10ConstantBuffer&);
	dx10ConstantBuffer& operator=(dx10ConstantBuffer&);
};

typedef resptr_core<dx10ConstantBuffer, resptr_base<dx10ConstantBuffer>> ref_cbuffer;

#endif	//	dx10ConstantBuffer_included
