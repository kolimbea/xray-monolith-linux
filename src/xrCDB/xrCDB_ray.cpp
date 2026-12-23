#include "StdAfx.h"
#pragma hdrstop
#pragma warning(push)
#pragma warning(disable:4995)
#include <xmmintrin.h>
#pragma warning(pop)

#include "xrCDB.h"
#include "sse_intersect.h"

using namespace CDB;
using namespace Opcode;

// The options are template arguments: they were tested again in every node of the tree
template <bool bCull, bool bFirst, bool bNearest>
class _MM_ALIGN16 cform_ray_collider
{
public:
	COLLIDER* dest;
	TRI* tris;
	Fvector* verts;

	ray_t ray;
	float rRange;

	IC void _init(COLLIDER* CL, Fvector* V, TRI* T, const Fvector& C, const Fvector& D, float R)
	{
		dest = CL;
		tris = T;
		verts = V;
		ray.pos.set(C);
		ray.inv_dir.set(1.f, 1.f, 1.f).div(D);
		ray.fwd_dir.set(D);
		rRange = R;
	}

	// sse
	ICF BOOL _box_sse(const Fvector& bCenter, const Fvector& bExtents, float& dist)
	{
		aabb_t box;
		/*
			box.min.sub (bCenter,bExtents);	box.min.pad = 0;
			box.max.add	(bCenter,bExtents); box.max.pad = 0;
		*/
		__m128 CN = _mm_unpacklo_ps(_mm_load_ss((float*)&bCenter.x), _mm_load_ss((float*)&bCenter.y));
		CN = _mm_movelh_ps(CN, _mm_load_ss((float*)&bCenter.z));
		__m128 EX = _mm_unpacklo_ps(_mm_load_ss((float*)&bExtents.x), _mm_load_ss((float*)&bExtents.y));
		EX = _mm_movelh_ps(EX, _mm_load_ss((float*)&bExtents.z));

		_mm_store_ps((float*)&box.min, _mm_sub_ps(CN, EX));
		_mm_store_ps((float*)&box.max, _mm_add_ps(CN, EX));

		return isect_sse(box, ray, dist);
	}

	IC bool _tri(u32* p, float& u, float& v, float& range)
	{
		Fvector edge1, edge2, tvec, pvec, qvec;
		float det, inv_det;

		// find vectors for two edges sharing vert0
		Fvector& p0 = verts[p[0]];
		Fvector& p1 = verts[p[1]];
		Fvector& p2 = verts[p[2]];
		edge1.sub(p1, p0);
		edge2.sub(p2, p0);
		// begin calculating determinant - also used to calculate U parameter
		// if determinant is near zero, ray lies in plane of triangle
		pvec.crossproduct(ray.fwd_dir, edge2);
		det = edge1.dotproduct(pvec);
		if (bCull)
		{
			if (det < EPS) return false;
			tvec.sub(ray.pos, p0); // calculate distance from vert0 to ray origin
			u = tvec.dotproduct(pvec); // calculate U parameter and test bounds
			if (u < 0.f || u > det) return false;
			qvec.crossproduct(tvec, edge1); // prepare to test V parameter
			v = ray.fwd_dir.dotproduct(qvec); // calculate V parameter and test bounds
			if (v < 0.f || u + v > det) return false;
			range = edge2.dotproduct(qvec); // calculate t, scale parameters, ray intersects triangle
			inv_det = 1.0f / det;
			range *= inv_det;
			u *= inv_det;
			v *= inv_det;
		}
		else
		{
			if (det > -EPS && det < EPS) return false;
			inv_det = 1.0f / det;
			tvec.sub(ray.pos, p0); // calculate distance from vert0 to ray origin
			u = tvec.dotproduct(pvec) * inv_det; // calculate U parameter and test bounds
			if (u < 0.0f || u > 1.0f) return false;
			qvec.crossproduct(tvec, edge1); // prepare to test V parameter
			v = ray.fwd_dir.dotproduct(qvec) * inv_det; // calculate V parameter and test bounds
			if (v < 0.0f || u + v > 1.0f) return false;
			range = edge2.dotproduct(qvec) * inv_det; // calculate t, ray intersects triangle
		}
		return true;
	}

	void _prim(DWORD prim)
	{
		float u, v, r;
		if (!_tri(tris[prim].verts, u, v, r)) return;
		if (r <= 0 || r > rRange) return;

		if (bNearest)
		{
			if (dest->r_count())
			{
				RESULT& R = *dest->r_begin();
				if (r < R.range)
				{
					R.id = prim;
					R.range = r;
					R.u = u;
					R.v = v;
					R.verts[0] = verts[tris[prim].verts[0]];
					R.verts[1] = verts[tris[prim].verts[1]];
					R.verts[2] = verts[tris[prim].verts[2]];
					R.dummy = tris[prim].dummy;
					rRange = r;
				}
			}
			else
			{
				RESULT& R = dest->r_add();
				R.id = prim;
				R.range = r;
				R.u = u;
				R.v = v;
				R.verts[0] = verts[tris[prim].verts[0]];
				R.verts[1] = verts[tris[prim].verts[1]];
				R.verts[2] = verts[tris[prim].verts[2]];
				R.dummy = tris[prim].dummy;
				rRange = r;
			}
		}
		else
		{
			RESULT& R = dest->r_add();
			R.id = prim;
			R.range = r;
			R.u = u;
			R.v = v;
			R.verts[0] = verts[tris[prim].verts[0]];
			R.verts[1] = verts[tris[prim].verts[1]];
			R.verts[2] = verts[tris[prim].verts[2]];
			R.dummy = tris[prim].dummy;
		}
	}

	// does the ray reach the node's box within the range; dist: where it enters
	ICF bool _reached(const AABBNoLeafNode* node, float& dist)
	{
		return _box_sse((Fvector&)node->mAABB.mCenter, (Fvector&)node->mAABB.mExtents, dist) && !(dist > rRange);
	}

	// the box of the node was tested by the caller
	void _stab(const AABBNoLeafNode* node)
	{
		_mm_prefetch((char*)node->GetNeg(), _MM_HINT_NTA);

		if (bNearest && !bFirst) // with 'first' any hit is the answer, and which one depends on the order
		{
			// Triangles first, then the nearer child: each hit shortens the ray, and what is behind it is never entered
			const AABBNoLeafNode* child[2] = {};
			float dist[2] = {};
			if (node->HasLeaf()) _prim(node->GetPrimitive());
			else child[0] = node->GetPos();
			if (node->HasLeaf2()) _prim(node->GetPrimitive2());
			else child[1] = node->GetNeg();
			for (int i = 0; i < 2; ++i)
				if (child[i] && !_reached(child[i], dist[i])) child[i] = nullptr;
			const int nearer = child[0] && child[1] && dist[1] < dist[0] ? 1 : 0;
			if (child[nearer]) _stab(child[nearer]);
			if (child[nearer ^ 1] && !(dist[nearer ^ 1] > rRange)) _stab(child[nearer ^ 1]);
			return;
		}

		float dist;
		// 1st chield
		if (node->HasLeaf()) _prim(node->GetPrimitive());
		else if (_reached(node->GetPos(), dist)) _stab(node->GetPos());

		// Early exit for "only first"
		if (bFirst && dest->r_count()) return;

		// 2nd chield
		if (node->HasLeaf2()) _prim(node->GetPrimitive2());
		else if (_reached(node->GetNeg(), dist)) _stab(node->GetNeg());
	}

	void _run(const AABBNoLeafNode* root)
	{
		float dist;
		if (_reached(root, dist)) _stab(root);
	}
};

void COLLIDER::ray_query(const MODEL* m_def, const Fvector& r_start, const Fvector& r_dir, float r_range)
{
	PROF_EVENT("COLLIDER::ray_query", PROF_CAT(Physics));
	if (!m_def)
		return;

    if (!_finite(r_start.x) || !_finite(r_start.y) || !_finite(r_start.z))
    {
        VERIFY("![COLLIDER::ray_query] r_start has NaN members, abort ray_query");
        return;
    }

	const_cast<MODEL*>(m_def)->syncronize();

	// Get nodes
	const AABBNoLeafTree* T = (const AABBNoLeafTree*)m_def->tree->GetTree();
	const AABBNoLeafNode* N = T->GetNodes();
	r_clear();

	auto run = [&](auto RC)
	{
		RC._init(this, m_def->verts, m_def->tris, r_start, r_dir, r_range);
		RC._run(N);
	};
	switch ((ray_mode & OPT_CULL ? 1 : 0) | (ray_mode & OPT_ONLYFIRST ? 2 : 0) | (ray_mode & OPT_ONLYNEAREST ? 4 : 0))
	{
	case 0: run(cform_ray_collider<false, false, false>()); break;
	case 1: run(cform_ray_collider<true, false, false>()); break;
	case 2: run(cform_ray_collider<false, true, false>()); break;
	case 3: run(cform_ray_collider<true, true, false>()); break;
	case 4: run(cform_ray_collider<false, false, true>()); break;
	case 5: run(cform_ray_collider<true, false, true>()); break;
	case 6: run(cform_ray_collider<false, true, true>()); break;
	default: run(cform_ray_collider<true, true, true>()); break;
	}
}
