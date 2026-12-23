#include "stdafx.h"
#include "DetailManager.h"

void CDetailManager::cache_Initialize()
{
	// Centroid
	cache_cx = 0;
	cache_cz = 0;

	// Initialize cache-grid
	Slot* slt = cache_pool;
	for (u32 i = 0; i < dm_cache_line; i++)
		for (u32 j = 0; j < dm_cache_line; j++, slt++)
		{
			cache[i][j] = slt;
			cache_Task(j, i, slt);
		}
	VERIFY(cache_Validate());

	for (u32 _mz1 = 0; _mz1 < dm_cache1_line; _mz1++)
	{
		for (u32 _mx1 = 0; _mx1 < dm_cache1_line; _mx1++)
		{
			CacheSlot1& MS = cache_level1[_mz1][_mx1];
			for (int _z = 0; _z < dm_cache1_count; _z++)
				for (int _x = 0; _x < dm_cache1_count; _x++)
					MS.slots[_z * dm_cache1_count + _x] = &cache[_mz1 * dm_cache1_count + _z][_mx1 * dm_cache1_count +
						_x];
		}
	}
}

CDetailManager::Slot* CDetailManager::cache_Query(int r_x, int r_z)
{
	int gx = w2cg_X(r_x + cache_cx);
	VERIFY(gx>=0 && gx<dm_cache_line);
	int gz = w2cg_Z(r_z + cache_cz);
	VERIFY(gz>=0 && gz<dm_cache_line);
	return cache[gz][gx];
}

void CDetailManager::cache_Task(int gx, int gz, Slot* D)
{
	int sx = cg2w_X(gx);
	int sz = cg2w_Z(gz);
	DetailSlot& DS = QueryDB(sx, sz);

	D->empty = (DS.id0 == DetailSlot::ID_Empty) &&
		(DS.id1 == DetailSlot::ID_Empty) &&
		(DS.id2 == DetailSlot::ID_Empty) &&
		(DS.id3 == DetailSlot::ID_Empty);

	// Unpacking
	u32 old_type = D->type;
	D->type = stPending;
	D->sx = sx;
	D->sz = sz;

	D->vis.box.min.set(sx * dm_slot_size, DS.r_ybase(), sz * dm_slot_size);
	D->vis.box.max.set(D->vis.box.min.x + dm_slot_size, DS.r_ybase() + DS.r_yheight(), D->vis.box.min.z + dm_slot_size);
	D->vis.box.grow(EPS_L);

	for (u32 i = 0; i < dm_obj_in_slot; i++)
	{
		D->G[i].id = DS.r_id(i);
		for (u32 clr = 0; clr < D->G[i].items.size(); clr++)
			poolSI.destroy(D->G[i].items[clr]);
		D->G[i].items.clear();
		// the blades of the old place could be drawn until 'frame' came
		for (BladeVec& blades : D->G[i].r_items) blades.clear_and_free();
	}
	D->frame = 0;

	if (old_type != stPending) cache_pending++;
}

extern ECORE_API float r_ssaDISCARD;
// Cells from the eye beyond which UpdateVisibleM drops every blade as too small on the screen. Such cells stay packed:
// with a radius of 250 m they are most of the cache, and unpacking them cost time and memory for blades never drawn.
static xr_vector<int> model_reach; // the same for every model: a bush is seen much farther than grass
int CDetailManager::CellReach() const
{
	model_reach.assign(objects.size(), int(dm_size));
	if (psDeviceFlags2.test(rsNoScale) || r_ssaDISCARD <= 0.f) return int(dm_size); // the size test ignores the distance
	// aiming narrows the field of view and brings far blades closer: be ready for that down to 30 degrees
	const float aim = _max(1.f, Device.fFOV / 30.f);
	const float reach = ps_current_detail_height / _sqrt(r_ssaDISCARD) * aim / dm_slot_size;
	int farthest = 0;
	for (u32 i = 0; i < objects.size(); i++)
	{
		const CDetail& O = *objects[i];
		const float cells = reach * O.bv_sphere.R * _max(O.m_fMinScale * 0.5f, O.m_fMaxScale * 0.9f);
		// + 3: the test measures to the middle of the blades of a cell, the eye moves on before new cells are unpacked
		if (cells < float(dm_size))
			model_reach[i] = _min(int(dm_size), iCeil(cells) + 3);
		farthest = _max(farthest, model_reach[i]);
	}
	return farthest;
}


BOOL CDetailManager::cache_Validate()
{
	for (u32 z = 0; z < dm_cache_line; z++)
	{
		for (u32 x = 0; x < dm_cache_line; x++)
		{
			int w_x = cg2w_X(x);
			int w_z = cg2w_Z(z);
			Slot* D = cache[z][x];

			if (D->sx != w_x) return FALSE;
			if (D->sz != w_z) return FALSE;
		}
	}
	return TRUE;
}

void CDetailManager::cache_Update(int v_x, int v_z, Fvector& view, int limit)
{
	bool bNeedMegaUpdate = (cache_cx != v_x) || (cache_cz != v_z);

	// *****	Large shift (teleport): |d| >= cache line makes the step loops below re-task every
	// cell several times (|d| * line cache_Task calls). Task each cell once instead, same end
	// state: same rotation (by d mod line), every slot tasked for its final cell, and slots
	// queued into cache_task in the order the step loop first touches them.
	const int cl = int(dm_cache_line);
	const int dx = v_x - cache_cx;
	if (dx >= cl || dx <= -cl)
	{
		const int r = ((dx % cl) + cl) % cl; // new[z][x] = old[z][(x + r) % cl]
		cache_cx = v_x;
		xr_vector<Slot*> row(cl);
		for (int z = 0; z < cl; z++)
		{
			for (int x = 0; x < cl; x++) row[x] = cache[z][(x + r) % cl];
			for (int x = 0; x < cl; x++) cache[z][x] = row[x];
		}
		// step loop first touches old columns 0..cl-1 (dx > 0) or cl-1..0 (dx < 0), rows 0..cl-1 inside
		for (int i = 0; i < cl; i++)
		{
			const int c = dx > 0 ? i : cl - 1 - i;
			const int gx = (c - r + cl) % cl;
			for (int z = 0; z < cl; z++)
				cache_Task(gx, z, cache[z][gx]);
		}
	}

	// *****	Cache shift
	while (cache_cx != v_x)
	{
		if (v_x > cache_cx)
		{
			// shift matrix to left
			cache_cx ++;
			for (u32 z = 0; z < dm_cache_line; z++)
			{
				Slot* S = cache[z][0];
				for (u32 x = 1; x < dm_cache_line; x++) cache[z][x - 1] = cache[z][x];
				cache[z][dm_cache_line - 1] = S;
				cache_Task(dm_cache_line - 1, z, S);
			}
			// R_ASSERT	(cache_Validate());
		}
		else
		{
			// shift matrix to right
			cache_cx --;
			for (u32 z = 0; z < dm_cache_line; z++)
			{
				Slot* S = cache[z][dm_cache_line - 1];
				for (u32 x = dm_cache_line - 1; x > 0; x--) cache[z][x] = cache[z][x - 1];
				cache[z][0] = S;
				cache_Task(0, z, S);
			}
			// R_ASSERT	(cache_Validate());
		}
	}
	// z after the x step loop: same order as the step loops
	const int dz = v_z - cache_cz;
	if (dz >= cl || dz <= -cl)
	{
		const int r = (((-dz) % cl) + cl) % cl; // new[z][x] = old[(z + r) % cl][x]
		cache_cz = v_z;
		xr_vector<Slot*> col(cl);
		for (int x = 0; x < cl; x++)
		{
			for (int z = 0; z < cl; z++) col[z] = cache[(z + r) % cl][x];
			for (int z = 0; z < cl; z++) cache[z][x] = col[z];
		}
		// step loop first touches old rows cl-1..0 (dz > 0) or 0..cl-1 (dz < 0), columns 0..cl-1 inside
		for (int i = 0; i < cl; i++)
		{
			const int c = dz > 0 ? cl - 1 - i : i;
			const int gz = (c - r + cl) % cl;
			for (int x = 0; x < cl; x++)
				cache_Task(x, gz, cache[gz][x]);
		}
	}

	while (cache_cz != v_z)
	{
		if (v_z > cache_cz)
		{
			// shift matrix down a bit
			cache_cz ++;
			for (u32 x = 0; x < dm_cache_line; x++)
			{
				Slot* S = cache[dm_cache_line - 1][x];
				for (u32 z = dm_cache_line - 1; z > 0; z--) cache[z][x] = cache[z - 1][x];
				cache[0][x] = S;
				cache_Task(x, 0, S);
			}
			// R_ASSERT	(cache_Validate());
		}
		else
		{
			// shift matrix up
			cache_cz --;
			for (u32 x = 0; x < dm_cache_line; x++)
			{
				Slot* S = cache[0][x];
				for (u32 z = 1; z < dm_cache_line; z++) cache[z - 1][x] = cache[z][x];
				cache[dm_cache_line - 1][x] = S;
				cache_Task(x, dm_cache_line - 1, S);
			}
			// R_ASSERT	(cache_Validate());
		}
	}

	// Queue the packed cells within reach
	const int reach = CellReach();
	static xr_vector<int> queued_reach;
	if (bNeedMegaUpdate || reach != cache_reach || queued_reach != model_reach)
	{
		cache_reach = reach;
		queued_reach = model_reach;
		cache_task.clear();
		const int mid = int(dm_size);
		for (int z = mid - reach; z <= mid + reach; z++)
			for (int x = mid - reach; x <= mid + reach; x++)
			{
				Slot* S = cache[z][x];
				if (S->type != stPending) continue;
				const int away = _max(_abs(x - mid), _abs(z - mid));
				for (const SlotPart& G : S->G)
				{
					if (G.id != DetailSlot::ID_Empty && G.id < model_reach.size() && away <= model_reach[G.id])
					{
						cache_task.push_back(S);
						break;
					}
				}
			}
	}

	// Task performer
	if(ps_r2_ls_flags.test(R2FLAG_FAST_DETAILS_UPDATE))
	{
		for (Slot* S : cache_task) cache_Decompress(S);
		cache_task.clear();
	}
	else
	{
		BOOL bFullUnpack = FALSE;
		if (cache_pending == dm_cache_size && !cache_task.empty()) // the first fill or a teleport
		{
			limit = dm_cache_size;
			bFullUnpack = TRUE;
		}

		for (int iteration = 0; cache_task.size() && (iteration < limit); iteration++)
		{
			u32 best_id = 0;
			float best_dist = flt_max;

			if (bFullUnpack)
			{
				best_id = cache_task.size() - 1;
			}
			else
			{
				for (u32 entry = 0; entry < cache_task.size(); entry++)
				{
					// Gain access to data
					Slot* S = cache_task[entry];
					VERIFY(stPending == S->type);

					// Estimate
					Fvector C;
					S->vis.box.getcenter(C);
					float D = view.distance_to_sqr(C);

					// Select
					if (D < best_dist)
					{
						best_dist = D;
						best_id = entry;
					}
				}
			}

			// Decompress and remove task
			cache_Decompress(cache_task[best_id]);
			cache_task.erase(best_id);
		}
		if (bFullUnpack)
		{
			u32 blades = 0;
			for (u32 i = 0; i < dm_cache_size; i++)
				for (const SlotPart& G : cache_pool[i].G) blades += G.items.size();
			string1024 reaches = "";
			for (u32 i = 0; i < model_reach.size() && i < 60; i++)
			{
				string16 one;
				xr_sprintf(one, " %d", model_reach[i]);
				xr_strcat(reaches, one);
			}
			Msg("* [DETAILS] reach of the models in cells:%s", reaches);
			Msg("* [DETAILS] unpacked %u of %u cells (reach %d of %u): %u blades, %u MB", dm_cache_size - cache_pending,
				dm_cache_size, reach, dm_size, blades, u32(u64(blades) * sizeof(SlotItem) >> 20));
		}
	}

	if (bNeedMegaUpdate)
	{
		for (u32 _mz1 = 0; _mz1 < dm_cache1_line; _mz1++)
		{
			for (u32 _mx1 = 0; _mx1 < dm_cache1_line; _mx1++)
			{
				CacheSlot1& MS = cache_level1[_mz1][_mx1];
				MS.empty = TRUE;
				MS.vis.clear();
				for (int _i = 0; _i < dm_cache1_count * dm_cache1_count; _i++)
				{
					Slot* PS = *MS.slots[_i];
					Slot& S = *PS;
					MS.vis.box.merge(S.vis.box);
					if (!S.empty) MS.empty = FALSE;
				}
				MS.vis.box.getsphere(MS.vis.sphere.P, MS.vis.sphere.R);
			}
		}
	}
}

DetailSlot& CDetailManager::QueryDB(int sx, int sz)
{
	int db_x = sx + dtH.offs_x;
	int db_z = sz + dtH.offs_z;
	if ((db_x >= 0) && (db_x < int(dtH.size_x)) && (db_z >= 0) && (db_z < int(dtH.size_z)))
	{
		u32 linear_id = db_z * dtH.size_x + db_x;
		return dtSlots[linear_id];
	}
	else
	{
		// Empty slot
		DS_empty.w_id(0, DetailSlot::ID_Empty);
		DS_empty.w_id(1, DetailSlot::ID_Empty);
		DS_empty.w_id(2, DetailSlot::ID_Empty);
		DS_empty.w_id(3, DetailSlot::ID_Empty);
		return DS_empty;
	}
}
