#ifndef	dx10ConstantBuffer_impl_included
#define	dx10ConstantBuffer_impl_included
#pragma once

IC void dx10ConstantBuffer::Write(u32 offset, const void* src, u32 size)
{
	//	Check buffer size in client code: don't know if actual data will cross
	//	buffer boundaries.
	VERIFY(offset<m_uiBufferSize);
	BYTE* dst = ((BYTE*)m_pBufferData) + offset;
	if (s_dedup)
	{
		// the shadow always holds what the next Flush uploads (whole buffer, fresh DISCARD slice), and the GPU
		// copy equals it whenever m_bChanged is clear: equal bytes need neither a write nor an upload
		m_bTouched = true;
		++s_writes;
		if (!memcmp(dst, src, size))
		{
			++s_skipped;
			return;
		}
	}
	CopyMemory(dst, src, size);
	m_bChanged = true;
}

IC void dx10ConstantBuffer::set(R_constant* C, R_constant_load& L, const Fmatrix& A)
{
	VERIFY(RC_float == C->type);
	Fvector4 it[4];
	u32 rows;
	switch (L.cls)
	{
	case RC_2x4: rows = 2;
		break;
	case RC_3x4: rows = 3;
		break;
	case RC_4x4: rows = 4;
		break;
	default:
#ifdef DEBUG
		Debug.fatal		(DEBUG_INFO,"Invalid constant run-time-type for '%s'",*C->name);
#else
		NODEFAULT;
#endif
		return;
	}
	VERIFY(u32((u32)L.index+rows*lineSize) <= m_uiBufferSize);
	it[0].set(A._11, A._21, A._31, A._41);
	it[1].set(A._12, A._22, A._32, A._42);
	if (rows > 2)
		it[2].set(A._13, A._23, A._33, A._43);
	if (rows > 3)
		it[3].set(A._14, A._24, A._34, A._44);
	Write(L.index, it, rows * lineSize);
}

IC void dx10ConstantBuffer::set(R_constant* C, R_constant_load& L, const Fvector4& A)
{
	VERIFY(RC_float == C->type);
	VERIFY(RC_1x4 == L.cls || RC_1x3 == L.cls || RC_1x2 == L.cls || RC_1x1 == L.cls);

	size_t count = 4;
	switch (L.cls)
	{
	case RC_1x1:
		count = 1;
		break;
	case RC_1x2:
		count = 2;
		break;
	case RC_1x3:
		count = 3;
		break;
	case RC_1x4:
		count = 4;
		break;
	default:
		break;
	}

	VERIFY(u32((u32)L.index+count*sizeof(float)) <= m_uiBufferSize);
	Write(L.index, &A[0], u32(count * sizeof(float)));
}

IC void dx10ConstantBuffer::set(R_constant* C, R_constant_load& L, float A)
{
	VERIFY(RC_float == C->type);
	VERIFY(RC_1x1 == L.cls);
	VERIFY(u32((u32)L.index+sizeof(float)) <= m_uiBufferSize);
	Write(L.index, &A, sizeof(float));
}

IC void dx10ConstantBuffer::set(R_constant* C, R_constant_load& L, int A)
{
	VERIFY(RC_int == C->type);
	VERIFY(RC_1x1 == L.cls);
	VERIFY(u32((u32)L.index+sizeof(int)) <= m_uiBufferSize);
	Write(L.index, &A, sizeof(int));
}

IC void dx10ConstantBuffer::seta(R_constant* C, R_constant_load& L, u32 e, const Fmatrix& A)
{
	VERIFY(RC_float == C->type);
	Fvector4 it[4];
	u32 rows;
	switch (L.cls)
	{
	case RC_2x4: rows = 2;
		break;
	case RC_3x4: rows = 3;
		break;
	case RC_4x4: rows = 4;
		break;
	default:
#ifdef DEBUG
		Debug.fatal		(DEBUG_INFO,"Invalid constant run-time-type for '%s'",*C->name);
#else
		NODEFAULT;
#endif
		return;
	}
	const u32 base = (u32)L.index + rows * lineSize * e;
	VERIFY((base+rows*lineSize) <= m_uiBufferSize);
	it[0].set(A._11, A._21, A._31, A._41);
	it[1].set(A._12, A._22, A._32, A._42);
	if (rows > 2)
		it[2].set(A._13, A._23, A._33, A._43);
	if (rows > 3)
		it[3].set(A._14, A._24, A._34, A._44);
	Write((u16)base, it, rows * lineSize); // (u16): the offset type the old Access took
}

IC void dx10ConstantBuffer::seta(R_constant* C, R_constant_load& L, u32 e, const Fvector4& A)
{
	VERIFY(RC_float == C->type);
	VERIFY(RC_1x4 == L.cls || RC_1x3 == L.cls || RC_1x2 == L.cls);

	const u32 base = (u32)L.index + lineSize * e;
	VERIFY((base+lineSize) <= m_uiBufferSize);
	Write((u16)base, &A, lineSize);
}

IC void dx10ConstantBuffer::seta_rows(R_constant* C, R_constant_load& L, u32 first, const Fvector4* src, u32 rows)
{
	VERIFY(RC_float == C->type);
	VERIFY(RC_1x4 == L.cls || RC_1x3 == L.cls || RC_1x2 == L.cls);

	// row e of seta(Fvector4) lands at L.index + lineSize * e: consecutive rows are one contiguous range
	const u32 base = (u32)L.index + lineSize * first;
	VERIFY((base+lineSize*rows) <= m_uiBufferSize);
	Write(base, src, rows * lineSize);
}

IC void dx10ConstantBuffer::set_bytes(R_constant_load& L, const void* data, u32 bytes)
{
	VERIFY((u32)L.index + L.size <= m_uiBufferSize);
	BYTE* it = ((BYTE*)m_pBufferData) + L.index;
	const u32 copied = _min(bytes, L.size);
	if (s_dedup)
	{
		m_bTouched = true;
		++s_writes;
		bool same = !memcmp(it, data, copied);
		for (u32 i = copied; same && i < L.size; ++i)
			same = !it[i];
		if (same)
		{
			++s_skipped;
			return;
		}
	}
	CopyMemory(it, data, copied);
	ZeroMemory(it + copied, L.size - copied);
	m_bChanged = true;
}

IC void* dx10ConstantBuffer::AccessDirect(R_constant_load& L, u32 DataSize)
{
	//	Check buffer size in client code: don't know if actual data will cross
	//	buffer boundaries.
	VERIFY(L.index<(int)m_uiBufferSize);
	BYTE* res = ((BYTE*)m_pBufferData) + L.index;

	if ((u32)L.index + DataSize <= m_uiBufferSize)
	{
		m_bChanged = true;
		return res;
	}
	else return 0;
}

#endif	//	dx10ConstantBuffer_impl_included
