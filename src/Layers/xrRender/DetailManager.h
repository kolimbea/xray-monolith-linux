// DetailManager.h: interface for the CDetailManager class.
//
//////////////////////////////////////////////////////////////////////

#ifndef DetailManagerH
#define DetailManagerH
#pragma once

#include "../../xrCore/xrPool.h"
#include "DetailFormat.h"
#include "DetailModel.h"
#include "light.h"

#ifdef _EDITOR
//.	#include	"ESceneClassList.h"
	const int	dm_max_decompress	= 14;
	class CCustomObject;
	typedef u32	ObjClassID;

    typedef xr_list<CCustomObject*> 		ObjectList;
    typedef ObjectList::iterator 			ObjectIt;
    typedef xr_map<ObjClassID,ObjectList> 	ObjectMap;
    typedef ObjectMap::iterator 			ObjectPairIt;

#else
const int dm_max_decompress = 7;
#endif
//const int		dm_size				= 24;								//!
const int dm_cache1_count = 4; // 
//const int 		dm_cache1_line		= dm_size*2/dm_cache1_count;		//! dm_size*2 must be div dm_cache1_count
const int dm_max_objects = 16383; // v4 14-bit id range (0x3FFF reserved for empty)
const int dm_obj_in_slot = 4;
//const int		dm_cache_line		= dm_size+1+dm_size;
//const int		dm_cache_size		= dm_cache_line*dm_cache_line;
//const float		dm_fade				= float(2*dm_size)-.5f;
const float dm_slot_size = DETAIL_SLOT_SIZE;


//AVO: detail radius
#include "../../build_config_defines.h"
#ifdef DETAIL_RADIUS
const u32 dm_max_cache_size = 62001 * 2; // assuming max dm_size = 124
extern u32 dm_size;
extern u32 dm_cache1_line;
extern u32 dm_cache_line;
extern u32 dm_cache_size;
extern float dm_fade;
extern u32 dm_current_size; //				= iFloor((float)ps_r__detail_radius/4)*2;				//!
extern u32 dm_current_cache1_line;
//		= dm_current_size*2/dm_cache1_count;		//! dm_current_size*2 must be div dm_cache1_count
extern u32 dm_current_cache_line; //		= dm_current_size+1+dm_current_size;
extern u32 dm_current_cache_size; //		= dm_current_cache_line*dm_current_cache_line;
extern float dm_current_fade; //				= float(2*dm_current_size)-.5f;
extern float ps_current_detail_density;
extern float ps_current_detail_height;
#else
const int		dm_size = 24;								//!
const int 		dm_cache1_line = dm_size * 2 / dm_cache1_count;		//! dm_size*2 must be div dm_cache1_count
const int		dm_cache_line = dm_size + 1 + dm_size;
const int		dm_cache_size = dm_cache_line * dm_cache_line;
const float		dm_fade = float(2 * dm_size) - .5f;
#endif


class ECORE_API CDetailManager
{
public:

	float fade_distance = 99999;
	Fvector light_position;

	void details_clear();

	// A rotation in 8 bytes: a unit quaternion, off by at most 0.1 mm at the tip of a blade 1 m tall
	struct PackedTurn
	{
		s16 q[4];

		void set(const Fmatrix& M)
		{
			const float w = 1.f + M._11 + M._22 + M._33, x = 1.f + M._11 - M._22 - M._33;
			const float y = 1.f - M._11 + M._22 - M._33, z = 1.f - M._11 - M._22 + M._33;
			float v[4]; // x y z w, from the largest of the four: the others would divide by almost nothing
			if (w >= x && w >= y && w >= z)
				v[0] = M._23 - M._32, v[1] = M._31 - M._13, v[2] = M._12 - M._21, v[3] = w;
			else if (x >= y && x >= z)
				v[0] = x, v[1] = M._12 + M._21, v[2] = M._31 + M._13, v[3] = M._23 - M._32;
			else if (y >= z)
				v[0] = M._12 + M._21, v[1] = y, v[2] = M._23 + M._32, v[3] = M._31 - M._13;
			else
				v[0] = M._31 + M._13, v[1] = M._23 + M._32, v[2] = z, v[3] = M._12 - M._21;
			const float k = 32767.f / _sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2] + v[3] * v[3]);
			for (int i = 0; i < 4; i++)
				q[i] = s16(iFloor(v[i] * k + 0.5f));
		}

		// the rows i, j, k of the matrix
		void get(Fvector& i, Fvector& j, Fvector& k) const
		{
			const float x = q[0], y = q[1], z = q[2], w = q[3];
			const float s = 2.f / (x * x + y * y + z * z + w * w); // takes the rounding of the length out
			i.set(1.f - s * (y * y + z * z), s * (x * y + z * w), s * (x * z - y * w));
			j.set(s * (x * y - z * w), 1.f - s * (x * x + z * z), s * (y * z + x * w));
			k.set(s * (x * z + y * w), s * (y * z - x * w), 1.f - s * (x * x + y * y));
		}
	};

	// There are up to two million of them around the player: every 4 bytes are 8 MB
	struct SlotItem
	{
		// один кустик
		Fvector position;
		float scale;
		float alpha;
		PackedTurn turn;
		s16 normal[3]; // of the ground, 32767 is 1
		u8 vis_ID; // индекс в visibility списке он же тип [не качается, качается1, качается2]
		u8 c_hemi; // 0..15
		u8 c_sun; // 0..15
#if RENDER==R_R1
		Fvector c_rgb;
#endif
	};

#if RENDER!=R_R1
	static_assert(sizeof(SlotItem) == 40);
#endif

	DEFINE_VECTOR(SlotItem*, SlotItemVec, SlotItemVecIt);

	// A blade as the passes draw it. They read the blades of a cell in a row: going through the pointers to the items
	// for every pass was a third of the main thread outdoors.
	struct Blade
	{
		Fvector4 row[3]; // 3x4 matrix with the scale in it
		Fvector4 light; // sun x3, hemi
		Fvector4 ex; // normal of the ground, alpha
		float alpha_target;
		float angles_scale; // of 'angles'; negative: not known yet
		Fvector angles; // for the instanced shaders
		SlotItem* item;
	};

	typedef xr_vector<Blade> BladeVec;

	struct VisibleCell
	{
		BladeVec* blades;
		Fvector center;
		float radius;
		float distance; // squared, from the eye
	};

	struct SlotPart
	{
		// 
		u32 id; // ID модельки
		SlotItemVec items; // список кустиков
		BladeVec r_items[3]; // список кустиков for render
	};

	enum SlotType
	{
		stReady = 0,
		// Ready to use
		stPending,
		// Pending for decompression

		stFORCEDWORD = 0xffffffff
	};

	struct Slot
	{
		// распакованый слот размером DETAIL_SLOT_SIZE
		struct
		{
			u32 empty :1;
			u32 type :1;
			u32 frame :30;
		};

		int sx, sz; // координаты слота X x Y
		vis_data vis; // 
		SlotPart G[dm_obj_in_slot]; // 
		bool hidden;

		Slot()
		{
			frame = 0;
			empty = 1;
			type = stReady;
			sx = sz = 0;
			vis.clear();
		}
	};

	struct CacheSlot1
	{
		u32 empty;
		vis_data vis;
		Slot** slots[dm_cache1_count * dm_cache1_count];

		CacheSlot1()
		{
			empty = 1;
			vis.clear();
		}
	};

	typedef xr_vector<xr_vector<VisibleCell>> vis_list;
	typedef xr_vector<CDetail*> DetailVec; // dynamic; 14-bit id range enforced at Load()
	typedef DetailVec::iterator DetailIt;
	typedef poolSS<SlotItem, 4096> PSS;
public:
	int dither [16][16];
public:
	// swing values
	struct SSwingValue
	{
		float rot1;
		float rot2;
		float amp1;
		float amp2;
		float speed;
		void lerp(const SSwingValue& v1, const SSwingValue& v2, float factor);
	};

	SSwingValue swing_desc[2];
	SSwingValue swing_current;
	float m_time_rot_1;
	float m_time_rot_2;
	float m_time_pos;
	float m_global_time_old;
public:
	IReader* dtFS;
	DetailHeader dtH;
	DetailSlot* dtSlots; // note: pointer into VFS
	DetailSlot DS_empty;

public:
	DetailVec objects;
	vis_list m_visibles [3]; // 0=still, 1=Wave1, 2=Wave2

#ifndef _EDITOR
	xrXRC xrc;
#endif
	//AVO: detail draw raius
	//CacheSlot1 					cache_level1[dm_cache1_line][dm_cache1_line];
	//Slot*							cache		[dm_cache_line][dm_cache_line];	// grid-cache itself
	//svector<Slot*,dm_cache_size>	cache_task;									// non-unpacked slots
	//Slot							cache_pool	[dm_cache_size];				// just memory for slots

#ifdef DETAIL_RADIUS
	CacheSlot1** cache_level1;
	Slot*** cache; // grid-cache itself
	svector<Slot*, dm_max_cache_size> cache_task; // non-unpacked slots
	Slot* cache_pool; // just memory for slots
#else
    CacheSlot1 						cache_level1[dm_cache1_line][dm_cache1_line];
    Slot*							cache[dm_cache_line][dm_cache_line];	// grid-cache itself
    svector<Slot*, dm_cache_size>	cache_task;									// non-unpacked slots
    Slot							cache_pool[dm_cache_size];				// just memory for slots*/
#endif

	int cache_cx;
	int cache_cz;
	u32 cache_pending = 0; // cells that are not unpacked, queued or not
	int cache_reach = -1; // cells from the eye within which the cells were queued

	PSS poolSI; // pool из которого выделяются SlotItem

	int CellReach() const;
	void UpdateVisibleM();
	void UpdateVisibleS();
public:
#ifdef _EDITOR
	virtual ObjectList* 			GetSnapList		()=0;
#endif

	IC bool UseVS() { return HW.Caps.geometry_major >= 1; }

	// Software processor
	ref_geom soft_Geom;
	void soft_Load();
	void soft_Unload();
	void soft_Render();

	// Hardware processor
	ref_geom hw_Geom;
	u32 hw_BatchSize;
	ID3DVertexBuffer* hw_VB;
	ID3DIndexBuffer* hw_IB;
	ref_constant hwc_consts;
	ref_constant hwc_wave;
	ref_constant hwc_wind;
	ref_constant hwc_array;
	ref_constant hwc_s_consts;
	ref_constant hwc_s_xform;
	ref_constant hwc_s_array;
#ifdef USE_DX11
	// Instanced grass (detail shaders that read "StructuredBuffer<InstanceData> detail_buffer : register(t0)"
	// instead of the "array" constants, e.g. SSS 24 "Grass Instancing"): one draw per detail type.
	struct InstanceData // matches the shader's struct, 48 bytes
	{
		Fvector hpb;
		float scale;
		Fvector pos;
		float hemi; // |hemi| = hemisphere light, sign = sun (> 0 lit)
		Fvector4 exdata; // terrain normal, alpha
	};
	// These shaders read a vertex of their own: float4 position (w: height in the model, 0..1) and float2 texture
	// coordinates. One copy of each model; the indices are the first copy in hw_IB.
	ref_geom hw_InstGeom;
	ID3DVertexBuffer* hw_InstVB = nullptr;
	ID3DBuffer* hw_InstBuf = nullptr;
	ID3DShaderResourceView* hw_InstSRV = nullptr;
	u32 hw_InstCapacity = 0; // instances hw_InstBuf holds
	xr_vector<InstanceData> hw_InstData;
	bool hw_Instanced_Upload(); // hw_InstData -> hw_InstBuf (grown as needed), bound to vertex t0
#endif
	void hw_Load();
	void hw_Load_Geom();
	void hw_Load_Shaders();
	void hw_Unload();
	void hw_Render(light* L = nullptr);
#if defined(USE_DX10) || defined(USE_DX11)
	void hw_Render_dump(const Fvector4 &consts, const Fvector4 &wave, const Fvector4 &wind, const Fvector4& prev_wave, const Fvector4& prev_wind, u32 var_id, u32 lod_id, light* L = nullptr);
#else	//	USE_DX10
	void hw_Render_dump(ref_constant array, u32 var_id, u32 lod_id, u32 c_base, light* L = nullptr);
#endif	//	USE_DX10

public:
	// get unpacked slot
	DetailSlot& QueryDB(int sx, int sz);

	void cache_Initialize();
	void cache_Update(int sx, int sz, Fvector& view, int limit);
	void cache_Task(int gx, int gz, Slot* D);
	Slot* cache_Query(int sx, int sz);
	void cache_Decompress(Slot* D);
	BOOL cache_Validate();
	// cache grid to world
	int cg2w_X(int x) { return cache_cx - dm_size + x; }
	int cg2w_Z(int z) { return cache_cz - dm_size + (dm_cache_line - 1 - z); }
	// world to cache grid 
	int w2cg_X(int x) { return x - cache_cx + dm_size; }
	int w2cg_Z(int z) { return cache_cz - dm_size + (dm_cache_line - 1 - z); }

	void Load();
	void Unload();
	void Render();

	/// MT stuff
	u32 m_frame_calc;
	xr_atomic_u32 m_frame_rendered;
	xrCriticalSection m_mt_calc_guard;
	void __stdcall MT_CALC();

	CDetailManager();
	virtual ~CDetailManager();
};

extern bool details_reload_pending;
void details_reload(CDetailManager*& D);

#endif //DetailManagerH
