#include "stdafx.h"
#if defined(USE_DX11)
#include "../xrRenderPC_R4/r4_gpu_grass_cull.h"
#endif
#include "../xrRender/DetailManager.h"

#include "../../xrEngine/IGame_Persistent.h"
#include "../../xrEngine/Environment.h"

#include "../xrRenderDX10/dx10BufferUtils.h"
float grass_shadow_cascades(); // xrRender_console.cpp
#if defined(USE_VK)
#include "../xrRenderVK/vkCore.h"
#include "../xrRender/ab_select.h"
#endif

// XR_VK_PIP_GRASS_CULL=1: the scope (PiP) view draws only the grass instances inside its own narrow frustum. The
// visible lists are built once per frame for the main view (UpdateVisibleM), so the scope pass otherwise sends every
// instance of the wide view and the lens shows a few of them. Shadow passes keep the full list (grass outside the
// lens can cast into it). With XR_VK_AB only variant B windows cull, so one run compares both.
static bool pip_grass_cull()
{
	static const bool on = getenv("XR_VK_PIP_GRASS_CULL") != nullptr;
	if (!on)
		return false;
#if defined(USE_VK)
	if (xrvk::ab_old_path("pip_grass"))
		return false;
#endif
	return true;
}
static u64 s_pip_grass_seen = 0, s_pip_grass_culled = 0, s_pip_grass_calls = 0;

// Vars to store wind prev frame data ( Motion vectors )
static u32 prev_frame = -1;
static float prev_time = 0;
static Fvector4	prev_dir1 = { 0, 0, 0 }, prev_dir2 = { 0, 0, 0 };

const int quant = 16384;
const int c_hdr = 10;
const int c_size = 4;

static D3DVERTEXELEMENT9 dwDecl[] =
{
	{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0}, // pos
	{0, 12, D3DDECLTYPE_SHORT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0}, // uv
	D3DDECL_END()
};

#pragma pack(push,1)
struct vertHW
{
	float x, y, z;
	short u, v, t, mid;
};
#pragma pack(pop)

short QC(float v);
//{
//	int t=iFloor(v*float(quant)); clamp(t,-32768,32767);
//	return short(t&0xffff);
//}

float GoToValue(float& current, float go_to)
{
	float diff = abs(current - go_to);

	float r_value = Device.fTimeDelta;

	if (diff - r_value <= 0)
	{
		current = go_to;
		return 0;
	}

	return current < go_to ? r_value : -r_value;
}

void CDetailManager::hw_Load_Shaders()
{
	// Create shader to access constant storage
	ref_shader S;
	S.create("details\\set");
	R_constant_table& T0 = *(S->E[0]->passes[0]->constants);
	R_constant_table& T1 = *(S->E[1]->passes[0]->constants);
	hwc_consts = T0.get("consts");
	hwc_wave = T0.get("wave");
	hwc_wind = T0.get("dir2D");
	hwc_array = T0.get("array");
	hwc_s_consts = T1.get("consts");
	hwc_s_xform = T1.get("xform");
	hwc_s_array = T1.get("array");
}

void CDetailManager::hw_Render(light* L)
{
	PROF_EVENT("CDetailManager::hw_Render", PROF_CAT(Rendering));
	// Render-prepare
	//	Update timer
	//	Can't use Device.fTimeDelta since it is smoothed! Don't know why, but smoothed value looks more choppy!
	float fDelta = Device.fTimeGlobal - m_global_time_old;
	if ((fDelta < 0) || (fDelta > 1)) fDelta = 0.03;
	m_global_time_old = Device.fTimeGlobal;

	m_time_rot_1 += (PI_MUL_2 * fDelta / swing_current.rot1);
	m_time_rot_2 += (PI_MUL_2 * fDelta / swing_current.rot2);
	m_time_pos += fDelta * swing_current.speed;

	//float		tm_rot1		= (PI_MUL_2*Device.fTimeGlobal/swing_current.rot1);
	//float		tm_rot2		= (PI_MUL_2*Device.fTimeGlobal/swing_current.rot2);
	float tm_rot1 = m_time_rot_1;
	float tm_rot2 = m_time_rot_2;

	Fvector4 dir1, dir2;
	dir1.set(_sin(tm_rot1), 0, _cos(tm_rot1), 0).normalize().mul(swing_current.amp1);
	dir2.set(_sin(tm_rot2), 0, _cos(tm_rot2), 0).normalize().mul(swing_current.amp2);

	// Setup geometry and DMA
	RCache.set_CullMode(CULL_NONE);
	RCache.set_xform_world(Fidentity);
	RCache.set_Geometry(hw_Geom);
	float scale = 1.f / float(quant);
	Fvector4 wave, prev_wave;
	Fvector4 consts;

	// Wave0
	consts.set(scale, scale, ps_r__Detail_l_aniso, ps_r__Detail_l_ambient);
	//wave.set				(1.f/5.f,		1.f/7.f,	1.f/3.f,	Device.fTimeGlobal*swing_current.speed);
	wave.set(1.f / 5.f, 1.f / 7.f, 1.f / 3.f, m_time_pos);
	prev_wave.set(1.f / 5.f, 1.f / 7.f, 1.f / 3.f, prev_time);
	//RCache.set_c			(&*hwc_consts,	scale,		scale,		ps_r__Detail_l_aniso,	ps_r__Detail_l_ambient);				// consts
	//RCache.set_c			(&*hwc_wave,	wave.div(PI_MUL_2));	// wave
	//RCache.set_c			(&*hwc_wind,	dir1);																					// wind-dir
	//hw_Render_dump			(&*hwc_array,	1, 0, c_hdr );
	hw_Render_dump(consts, wave.div(PI_MUL_2), dir1, prev_wave.div(PI_MUL_2), prev_dir1, 1, 0, L);

	// Wave1
	//wave.set				(1.f/3.f,		1.f/7.f,	1.f/5.f,	Device.fTimeGlobal*swing_current.speed);
	wave.set(1.f / 3.f, 1.f / 7.f, 1.f / 5.f, m_time_pos);
	prev_wave.set(1.f / 3.f, 1.f / 7.f, 1.f / 5.f, prev_time);
	//RCache.set_c			(&*hwc_wave,	wave.div(PI_MUL_2));	// wave
	//RCache.set_c			(&*hwc_wind,	dir2);																					// wind-dir
	//hw_Render_dump			(&*hwc_array,	2, 0, c_hdr );
	hw_Render_dump(consts, wave.div(PI_MUL_2), dir2, prev_wave.div(PI_MUL_2), prev_dir2, 2, 0, L);

	// Still
	consts.set(scale, scale, scale, 1.f);
	//RCache.set_c			(&*hwc_s_consts,scale,		scale,		scale,				1.f);
	//RCache.set_c			(&*hwc_s_xform,	Device.mFullTransform);
	//hw_Render_dump			(&*hwc_s_array,	0, 1, c_hdr );
	hw_Render_dump(consts, wave.div(PI_MUL_2), dir2, prev_wave.div(PI_MUL_2), prev_dir2, 0, 1, L);

	if (prev_frame != Device.dwFrame) 
	{
		prev_frame = Device.dwFrame;
		
		// Prev Frame swing time
		prev_time = m_time_pos;

		// Prev frame dir
		prev_dir1.set(dir1);
		prev_dir2.set(dir2);
	}

	RCache.set_CullMode(CULL_CCW);
}

void CDetailManager::hw_Render_dump(const Fvector4& consts, const Fvector4& wave, const Fvector4& wind, 
									const Fvector4& prev_wave, const Fvector4& prev_wind, u32 var_id, u32 lod_id, light* L)
{
	if (RImplementation.phase == CRender::PHASE_SMAP && var_id == 0)
		return;

	static shared_str strConsts("consts");
	static shared_str strWave("wave");
	static shared_str strDir2D("dir2D");
	static shared_str strArray("array");
	static shared_str strXForm("xform");

	// Vanilla grass/trees wind
	static shared_str strWavePrev("wave_prev");
	static shared_str strDir2DPrev("dir2D_prev");

	// Grass Benders
	static shared_str strPrevPos("benders_prevpos");
	static shared_str strPos("benders_pos");
	static shared_str strGrassSetup("benders_setup");

	static shared_str strExData("exdata");
	static shared_str strGrassAlign("grass_align");

	// Grass benders data
	IGame_Persistent::grass_data& GData = g_pGamePersistent->grass_shader_data;
	Fvector4 player_pos = { 0, 0, 0, 0 };
	int BendersQty = _min(16, ps_ssfx_grass_interactive.y + 1);

	// Add Player?
	if (ps_ssfx_grass_interactive.x > 0)
		player_pos.set(Device.vCameraPosition.x, Device.vCameraPosition.y, Device.vCameraPosition.z, -1);

	Device.Statistic->RenderDUMP_DT_Count = 0;

	// Matrices and offsets
	u32 vOffset = 0;
	u32 iOffset = 0;
	u32 vOffsetInst = 0; // in hw_InstVB, which has one copy of each model

	vis_list& list = m_visibles[var_id];

	// the sector tests do not change during this call; each takes a lock and a hash lookup, and they ran per
	// grass instance and pass (thousands per frame)
	const bool outdoor_visible = RImplementation.GMBase.is_sector_visible(RImplementation.pOutdoorSector);
	const bool smap_light = RImplementation.phase == CRender::PHASE_SMAP && L;
	const bool light_sees_outdoor = smap_light && L->GMLight.is_sector_visible(RImplementation.pOutdoorSector);
	const bool pip_cull = Device.m_SecondViewport.inPass && RImplementation.phase != CRender::PHASE_SMAP && pip_grass_cull();
	CFrustum pip_view;
	if (pip_cull)
	{
		pip_view.CreateFromMatrix(Device.mFullTransform, FRUSTUM_P_LRTB + FRUSTUM_P_FAR);
		if (++s_pip_grass_calls % 3000 == 0 && s_pip_grass_seen)
			Msg("* [DETAILS] scope grass cull: %.1f%% of %llu instances outside the scope frustum", 100.0 * double(s_pip_grass_culled) / double(s_pip_grass_seen),
				(unsigned long long)s_pip_grass_seen);
	}

	// a shadow map takes only the cells it can see; the margin is for the wind and for bent grass
	const bool outside_view = !outdoor_visible || (smap_light && !light_sees_outdoor);
	const bool smap_cull = RImplementation.phase == CRender::PHASE_SMAP;
	CFrustum smap_view;
	if (smap_cull)
	{
		Fmatrix view_project;
		view_project.mul(RCache.get_xform_project(), RCache.get_xform_view());
		smap_view.CreateFromMatrix(view_project, FRUSTUM_P_LRTB);
	}

	CEnvDescriptor& desc = *g_pGamePersistent->Environment().CurrentEnv;
	Fvector c_sun, c_ambient, c_hemi;
	c_sun.set(desc.sun_color.x, desc.sun_color.y, desc.sun_color.z);
	c_sun.mul(.5f);
	c_ambient.set(desc.ambient.x, desc.ambient.y, desc.ambient.z);
	c_hemi.set(desc.hemi_color.x, desc.hemi_color.y, desc.hemi_color.z);

	// per (detail object, pass) shader setup; also replayed for the GPU-culled draws below
	auto setup_pass = [&](CDetail& Object, u32 iPass) {
		RCache.set_Element(Object.shader->E[lod_id], iPass);
		RImplementation.apply_lmaterial();

		//	This could be cached in the corresponding consatant buffer
		//	as it is done for DX9
		RCache.set_c(strConsts, consts);
		RCache.set_c(strWave, wave);
		RCache.set_c(strDir2D, wind);
		RCache.set_c(strXForm, Device.mFullTransform);
		RCache.set_c(strGrassAlign, ps_ssfx_terrain_grass_align);

		RCache.set_c(strWavePrev, prev_wave);
		RCache.set_c(strDir2DPrev, prev_wind);

		if (ps_ssfx_grass_interactive.y > 0)
		{
			RCache.set_c(strGrassSetup, ps_ssfx_int_grass_params_1);

			Fvector4* c_grass;
			{
				void* GrassData;
				RCache.get_ConstantDirect(strPos, BendersQty * sizeof(Fvector4) * 2, &GrassData, 0, 0);
				c_grass = (Fvector4*)GrassData;
			}
			VERIFY(c_grass);

			if (c_grass)
			{
				c_grass[0].set(player_pos);
				c_grass[16].set(0.0f, -99.0f, 0.0f, 1.0f);

				for (int Bend = 1; Bend < BendersQty; Bend++)
				{
					c_grass[Bend].set(GData.pos[Bend].x, GData.pos[Bend].y, GData.pos[Bend].z, GData.radius_curr[Bend]);
					c_grass[Bend + 16].set(GData.dir[Bend].x, GData.dir[Bend].y, GData.dir[Bend].z, GData.str[Bend]);
				}
			}

			Fvector4* c_prev_grass;
			{
				void* prev_GrassData;
				RCache.get_ConstantDirect(strPrevPos, BendersQty * sizeof(Fvector4) * 2, &prev_GrassData, 0, 0);
				c_prev_grass = (Fvector4*)prev_GrassData;
			}
			VERIFY(c_prev_grass);

			if (c_prev_grass)
			{
				for (int Bend = 0; Bend < BendersQty; Bend++)
				{
					c_prev_grass[Bend].set(GData.prev_pos[Bend]);
					c_prev_grass[Bend + 16].set(GData.prev_dir[Bend]);
				}
			}
		}

	};

#if defined(USE_DX11)
	// XR_GRASS_GPU_CULL (T-0117): instanced-grass records of all objects/passes go into one buffer, one compute
	// dispatch frustum/Hi-Z culls them and each (object, pass) draws its survivors with an indirect draw after the
	// loop. Colour views only (shadow maps and the scope view keep the CPU path).
	struct GpuDraw { u32 O, iPass, base, count, vOff, iOff; };
	static thread_local xr_vector<GpuDraw> s_gpu_draws;
	static thread_local xr_vector<InstanceData> s_gpu_records;
	static thread_local xr_vector<SGrassBucketGPU> s_gpu_buckets;
	s_gpu_draws.clear();
	s_gpu_records.clear();
	const bool gpu_cull = CGpuGrassCuller::Mode() && RImplementation.phase != CRender::PHASE_SMAP && !Device.m_SecondViewport.inPass;
#endif

	// Iterate
	for (u32 O = 0; O < objects.size(); O++)
	{
		CDetail& Object = *objects[O];
		xr_vector<VisibleCell>& vis = list[O];
		if (!vis.empty())
		{
			for (u32 iPass = 0; iPass < Object.shader->E[lod_id]->passes.size(); ++iPass)
			{
				// Setup matrices + colors (and flush it as necessary)
				//RCache.set_Element				(Object.shader->E[lod_id]);
				setup_pass(Object, iPass);

				Fvector4* c_ExData = 0;
				{
					void* pExtraData;
					RCache.get_ConstantDirect(strExData, hw_BatchSize * sizeof(Fvector4), &pExtraData, 0, 0);
					c_ExData = (Fvector4*)pExtraData;
				}
				VERIFY(c_ExData);

				//ref_constant constArray = RCache.get_c(strArray);
				//VERIFY(constArray);

				//u32			c_base				= x_array->vs.index;
				//Fvector4*	c_storage			= RCache.get_ConstantCache_Vertex().get_array_f().access(c_base);
				Fvector4* c_storage = 0;
				//	Map constants to memory directly
				{
					void* pVData;
					RCache.get_ConstantDirect(strArray,
					                          hw_BatchSize * sizeof(Fvector4) * 4,
					                          &pVData, 0, 0);
					c_storage = (Fvector4*)pVData;
				}
				// No "array" constant: an instanced-grass shader (SSS 24 "Grass Instancing", LVutner) reads
				// StructuredBuffer<InstanceData> detail_buffer : register(t0) and SV_InstanceID instead; the
				// instances go there and one draw covers them. Before, the instances were written through the
				// null pointer (SIGSEGV in this function).
				const bool instanced = !c_storage && !RCache.get_c(strArray);
				if (!c_storage && !instanced)
				{
					// an "array" smaller than the batch: nothing safe to draw
					static bool warned = false;
					if (!warned)
					{
						warned = true;
						Msg("! [DETAILS] the grass shader's 'array' is smaller than %u constants: grass is not drawn", hw_BatchSize * 4);
					}
					continue;
				}
				if (instanced)
				{
					static bool told = false;
					if (!told)
					{
						told = true;
						Msg("* [DETAILS] instanced grass shader (no 'array' constant): drawing from detail_buffer");
					}
					hw_InstData.clear();
				}

				u32 dwBatch = 0;

				for (const VisibleCell& cell : vis)
				{
					if (outside_view)
						break;

					// what is the same for a whole cell
					if (smap_light && L->position.distance_to_sqr(cell.center) >= _sqr(L->range))
						continue;

					float scale = 1.f;

					// Sort of fade using the scale
					// fade_distance == -1 use light_position to define "fade", anything else uses fade_distance
					if (fade_distance <= -1)
						scale *= 1.0f - cell.center.distance_to_xz_sqr(light_position) * 0.005f;
					else if (cell.distance > fade_distance)
						scale *= 1.0f - abs(cell.distance - fade_distance) * 0.005f;
					if (scale <= 0)
						continue;

					if (smap_cull)
					{
						u32 mask = 0xff;
						Fvector center = cell.center;
						if (fcvNone == smap_view.testSphere(center, cell.radius + 1.f, mask))
							continue;
					}

					for (Blade& Instance : *cell.blades)
					{
						if (Instance.ex.w != Instance.alpha_target)
						{
							Instance.ex.w += GoToValue(Instance.ex.w, Instance.alpha_target);
							Instance.item->alpha = Instance.ex.w; // the blades are built again from the items
						}
						if (Instance.ex.w <= 0)
							continue;

						const u32 base = dwBatch * 4;
						const Fvector4* row = Instance.row;
						const auto blade_scale = [row] { return _sqrt(_sqr(row[0].x) + _sqr(row[1].x) + _sqr(row[2].x)); };
						if (pip_cull)
						{
							// after the alpha step above, so fading advances exactly as without the cull
							// bound: the model's sphere at the instance scale, plus room for wind sway and bending
							const float s_total = blade_scale() * scale;
							const float r = (Object.bv_sphere.P.magnitude() + Object.bv_sphere.R) * s_total;
							Fvector at = {row[0].w, row[1].w, row[2].w};
							++s_pip_grass_seen;
							u32 mask = 0xff;
							if (fcvNone == pip_view.testSphere(at, r * 1.5f + 1.f, mask))
							{
								++s_pip_grass_culled;
								continue;
							}
						}
						if (instanced)
						{
							// the shader rebuilds the matrix as setHPB(hpb) * scale (its setMatrix() is Fmatrix::setHPB)
							if (Instance.angles_scale < 0)
							{
								const float s = Instance.angles_scale = blade_scale();
								if (s > EPS_S)
								{
									Fmatrix R;
									R.identity();
									R.i.set(row[0].x, row[1].x, row[2].x).div(s);
									R.j.set(row[0].y, row[1].y, row[2].y).div(s);
									R.k.set(row[0].z, row[1].z, row[2].z).div(s);
									R.getHPB(Instance.angles);
								}
							}
							if (Instance.angles_scale <= EPS_S)
								continue;
							InstanceData &d = hw_InstData.emplace_back();
							d.hpb = Instance.angles;
							d.scale = Instance.angles_scale * scale;
							d.pos.set(row[0].w, row[1].w, row[2].w);
							// |hemi| = hemisphere light; the sign carries the sun term (0 or 0.5 in the shader)
							d.hemi = _max(Instance.light.w, 1.f / 255.f) * (Instance.light.x > 0.25f ? 1.f : -1.f);
							d.exdata = Instance.ex;
							continue;
						}

						// 3x4 matrix, last row - color; R2 only needs hemisphere
						if (scale == 1.f)
							CopyMemory(c_storage + base, row, 3 * sizeof(Fvector4));
						else
							for (u32 r = 0; r < 3; r++)
								c_storage[base + r].set(row[r].x * scale, row[r].y * scale, row[r].z * scale, row[r].w);
						c_storage[base + 3] = Instance.light;

						if (c_ExData)
							c_ExData[dwBatch] = Instance.ex;

						dwBatch ++;
						if (dwBatch == hw_BatchSize)
						{
							// flush
							Device.Statistic->RenderDUMP_DT_Count += dwBatch;
							u32 dwCNT_verts = dwBatch * Object.number_vertices;
							u32 dwCNT_prims = (dwBatch * Object.number_indices) / 3;
							//RCache.get_ConstantCache_Vertex().b_dirty				=	TRUE;
							//RCache.get_ConstantCache_Vertex().get_array_f().dirty	(c_base,c_base+dwBatch*4);
							RCache.Render(D3DPT_TRIANGLELIST, vOffset, 0, dwCNT_verts, iOffset, dwCNT_prims);
							RCache.stat.r.s_details.add(dwCNT_verts);

							// restart
							dwBatch = 0;

							//	Remap constants to memory directly (just in case anything goes wrong)
							{
								void* pVData;
								RCache.get_ConstantDirect(strArray,
								                          hw_BatchSize * sizeof(Fvector4) * 4,
								                          &pVData, 0, 0);
								c_storage = (Fvector4*)pVData;
							}
							VERIFY(c_storage);
						}
					}
				}
				if (instanced)
				{
#if defined(USE_DX11)
					if (gpu_cull)
					{
						if (!hw_InstData.empty())
						{
							while (s_gpu_records.size() % CGpuGrassCuller::kAlign)
								s_gpu_records.emplace_back() = InstanceData{}; // padding, outside every bucket
							const u32 base = u32(s_gpu_records.size());
							s_gpu_records.insert(s_gpu_records.end(), hw_InstData.begin(), hw_InstData.end());
							s_gpu_draws.push_back({O, iPass, base, u32(hw_InstData.size()), vOffsetInst, iOffset});
							hw_InstData.clear();
						}
						continue;
					}
#endif
					if (!hw_InstData.empty() && hw_Instanced_Upload())
					{
						const u32 n = u32(hw_InstData.size());
						Device.Statistic->RenderDUMP_DT_Count += n;
						// one copy of the model, in the vertex format of these shaders
						RCache.set_Geometry(hw_InstGeom);
						RCache.Render_Instanced(D3DPT_TRIANGLELIST, vOffsetInst, Object.number_vertices, iOffset,
												Object.number_indices / 3, n);
						RCache.stat.r.s_details.add(n * Object.number_vertices);
						SRVSManager.SetVSResource(0, nullptr);
						RCache.set_Geometry(hw_Geom);
					}
					continue;
				}
				// flush if nessecary
				if (dwBatch)
				{
					Device.Statistic->RenderDUMP_DT_Count += dwBatch;
					u32 dwCNT_verts = dwBatch * Object.number_vertices;
					u32 dwCNT_prims = (dwBatch * Object.number_indices) / 3;
					//RCache.get_ConstantCache_Vertex().b_dirty				=	TRUE;
					//RCache.get_ConstantCache_Vertex().get_array_f().dirty	(c_base,c_base+dwBatch*4);
					RCache.Render(D3DPT_TRIANGLELIST, vOffset, 0, dwCNT_verts, iOffset, dwCNT_prims);
					RCache.stat.r.s_details.add(dwCNT_verts);
				}
			}
			// Clean up
			// KD: we must not clear vis on r2 since we want details shadows
			if (grass_shadow_cascades() <= 0)
			{
				if (!psDeviceFlags2.test(rsGrassShadow) || RImplementation.PHASE_NORMAL == RImplementation.phase) // phase normal without shadows
					vis.clear_not_free();
			}
		}
		vOffset += hw_BatchSize * Object.number_vertices;
		iOffset += hw_BatchSize * Object.number_indices;
		vOffsetInst += Object.number_vertices;
	}
#if defined(USE_DX11)
	if (!s_gpu_draws.empty())
	{
		CGpuGrassCuller& culler = CGpuGrassCuller::Instance();
		hw_InstData.swap(s_gpu_records);
		const bool uploaded = hw_Instanced_Upload();
		hw_InstData.swap(s_gpu_records);
		if (uploaded)
		{
			s_gpu_buckets.clear();
			for (const GpuDraw& d : s_gpu_draws)
			{
				const CDetail& Object = *objects[d.O];
				SGrassBucketGPU b{};
				b.srcBase = d.base;
				b.srcCount = d.count;
				b.indexCount = Object.number_indices;
				b.startIndex = d.iOff;
				b.baseVertex = s32(d.vOff);
				b.radiusK = Object.bv_sphere.P.magnitude() + Object.bv_sphere.R;
				s_gpu_buckets.push_back(b);
			}
			const bool main_view = RImplementation.phase == CRender::PHASE_NORMAL;
			const bool culled = culler.Dispatch(hw_InstSRV, hw_InstBuf, u32(s_gpu_records.size()), s_gpu_buckets.data(),
				u32(s_gpu_buckets.size()), Device.mFullTransform, main_view);
			for (u32 i = 0; i < u32(s_gpu_draws.size()); ++i)
			{
				const GpuDraw& d = s_gpu_draws[i];
				CDetail& Object = *objects[d.O];
				ID3D11ShaderResourceView* srv = culled ? culler.BucketSRV(i) : culler.SourceSRV(hw_InstBuf, s_gpu_buckets[i]);
				if (!srv)
					continue;
				setup_pass(Object, d.iPass);
				RCache.set_Geometry(hw_InstGeom);
				SRVSManager.SetVSResource(0, srv);
				Device.Statistic->RenderDUMP_DT_Count += d.count;
				if (culled)
					RCache.Render_IndexedIndirect(D3DPT_TRIANGLELIST, culler.Args(), CGpuGrassCuller::ArgsOffset(i));
				else
				{
					culler.CountFallback(d.count);
					RCache.Render_Instanced(D3DPT_TRIANGLELIST, d.vOff, Object.number_vertices, d.iOff, Object.number_indices / 3, d.count);
				}
				RCache.stat.r.s_details.add(d.count * Object.number_vertices);
			}
			SRVSManager.SetVSResource(0, nullptr);
			RCache.set_Geometry(hw_Geom);
		}
		s_gpu_draws.clear();
	}
#endif
}

#ifdef USE_DX11
static_assert(sizeof(CDetailManager::InstanceData) == 48, "must match the shader's InstanceData");

bool CDetailManager::hw_Instanced_Upload()
{
	const u32 n = u32(hw_InstData.size());
	if (n > hw_InstCapacity)
	{
		_RELEASE(hw_InstSRV);
		_RELEASE(hw_InstBuf);
		hw_InstCapacity = 0;
		u32 cap = 4096;
		while (cap < n)
			cap *= 2;
		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = cap * sizeof(InstanceData);
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		bd.StructureByteStride = sizeof(InstanceData);
		if (FAILED(HW.pDevice->CreateBuffer(&bd, nullptr, &hw_InstBuf)))
		{
			Msg("! [DETAILS] cannot create the instance buffer (%u instances): grass is not drawn", cap);
			return false;
		}
		D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
		sd.Format = DXGI_FORMAT_UNKNOWN;
		sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		sd.Buffer.FirstElement = 0;
		sd.Buffer.NumElements = cap;
		if (FAILED(HW.pDevice->CreateShaderResourceView(hw_InstBuf, &sd, &hw_InstSRV)))
		{
			Msg("! [DETAILS] cannot create the instance buffer view: grass is not drawn");
			_RELEASE(hw_InstBuf);
			return false;
		}
		hw_InstCapacity = cap;
	}
	D3D11_MAPPED_SUBRESOURCE m;
	if (FAILED(HW.pContext->Map(hw_InstBuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
		return false;
	CopyMemory(m.pData, hw_InstData.data(), n * sizeof(InstanceData));
	HW.pContext->Unmap(hw_InstBuf, 0);
	SRVSManager.SetVSResource(0, hw_InstSRV);
	return true;
}
#endif
