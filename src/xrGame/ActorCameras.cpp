#include "StdAfx.h"
#include "Actor.h"
#include "../xrEngine/CameraBase.h"
#ifdef DEBUG
#include "PHDebug.h"
#endif
#include "Hit.h"
#include "PHDestroyable.h"
#include "Car.h"

#include "Weapon.h"
#include "ActorCondition.h"
#include "xr_level_controller.h"
#include "../xrEngine/xr_input.h"
#include "Inventory.h"

//#include "SleepEffector.h"
#include "ActorEffector.h"
#include "Level.h"
#include "../xrEngine/cl_intersect.h"

//#include "elevatorstate.h"
#include "CharacterPhysicsSupport.h"
#include "EffectorShot.h"

#include "PHMovementControl.h"
#include "../xrPhysics/IElevatorState.h"
#include "../xrPhysics/ActorCameraCollision.h"
#include "IKLimbsController.h"
#include "GamePersistent.h"
#include "player_hud.h"
#include "Missile.h"

#include "EffectorBobbing.h"
class CFPCamEffector;

ENGINE_API extern float psHUD_FOV;
ENGINE_API extern float psHUD_FOV_def;
BOOL g_freelook_while_reloading = 1;

void CActor::cam_Set(EActorCameras style)
{
	CCameraBase* old_cam = cam_Active();
	cam_active = style;
	old_cam->OnDeactivate();
	cam_Active()->OnActivate(old_cam);
}

float CActor::f_Ladder_cam_limit = 1.f;
float f_Freelook_cam_limit = PI_DIV_2; // 1.45f;
float f_Freelook_cam_limit_p = .75f;

void CActor::cam_SetLadder()
{
	CCameraBase* C = cameras[eacFirstEye];
	g_LadderOrient();
	float yaw = (-XFORM().k.getH());
	float& cam_yaw = C->yaw;
	float delta_yaw = angle_difference_signed(yaw, cam_yaw);

	if (-f_Ladder_cam_limit < delta_yaw && f_Ladder_cam_limit > delta_yaw)
	{
		yaw = cam_yaw + delta_yaw;
		float lo = (yaw - f_Ladder_cam_limit);
		float hi = (yaw + f_Ladder_cam_limit);
		C->lim_yaw.set(lo, hi);
		C->bClampYaw = true;
	}
}

void CActor::camUpdateLadder(float dt)
{
	if (!character_physics_support()->movement()->ElevatorState())
		return;

	CCameraBase* C = cameras[eacFirstEye];

	if (C->bClampYaw) return;
	float yaw = (-XFORM().k.getH());

	float& cam_yaw = C->yaw;
	float delta = angle_difference_signed(yaw, cam_yaw);

	if (-0.05f < delta && 0.05f > delta)
	{
		yaw = cam_yaw + delta;
		float lo = (yaw - f_Ladder_cam_limit);
		float hi = (yaw + f_Ladder_cam_limit);
		C->lim_yaw.set(lo, hi);
		C->bClampYaw = true;
	}
	else
	{
		cam_yaw += delta * _min(dt * 10.f, 1.f);
	}

	IElevatorState* es = character_physics_support()->movement()->ElevatorState();
	if (es && es->State() == clbClimbingDown)
	{
		float& cam_pitch = C->pitch;
		const float ldown_pitch = C->lim_pitch.y;
		float delta = angle_difference_signed(ldown_pitch, cam_pitch);
		if (delta > 0.f)
			cam_pitch += delta * _min(dt * 10.f, 1.f);
	}
}

void CActor::cam_UnsetLadder()
{
	CCameraBase* C = cameras[eacFirstEye];
	C->lim_yaw.set(0, 0);
	C->bClampYaw = false;
}

void CActor::cam_SetFreelook()
{
	cam_freelook = eflEnabling;
}

void CActor::camUpdateFreelook(float dt)
{
	CCameraBase* C = cameras[eacFirstEye];

	switch (cam_freelook)
	{
	case eflEnabled:
	case eflDisabled:
	{
		return;
	}
	break;
	case eflEnabling:
	{
		if (!C->bClampYaw)
		{
			float& cam_yaw = C->yaw;
			old_torso_yaw = -r_torso.yaw;
			float lo = (cam_yaw - f_Freelook_cam_limit);
			float hi = (cam_yaw + f_Freelook_cam_limit);
			C->lim_yaw.set(lo, hi);
			C->bClampYaw = true;
		}

		if (C->lim_pitch.similar({ -1.5, 1.5 }))
		{
			float& cam_pitch = C->pitch;

			// Fix camera jump if freelook key is pressed right after loading a save.
			if (abs(cam_pitch) > 1.5f)
			{
				while (cam_pitch < C->lim_pitch[0])
					cam_pitch += PI_MUL_2;
				while (cam_pitch > C->lim_pitch[1])
					cam_pitch -= PI_MUL_2;
			}

			if (cam_pitch < -f_Freelook_cam_limit_p)
			{
				float diff_p = angle_difference(cam_pitch, -f_Freelook_cam_limit_p + .05f);
				if (diff_p < .025)
					cam_pitch = -f_Freelook_cam_limit_p + .005f;
				else
					cam_pitch += diff_p * _min(dt * 10.f, .5f);
				clamp(cam_pitch, C->lim_pitch.x, -f_Freelook_cam_limit_p);
			}
			else if (cam_pitch > f_Freelook_cam_limit_p)
			{
				float diff_p = angle_difference(cam_pitch, f_Freelook_cam_limit_p - .05f);
				if (diff_p < .025)
					cam_pitch = f_Freelook_cam_limit_p - .005f;
				else
					cam_pitch -= diff_p * _min(dt * 10.f, .5f);
				clamp(cam_pitch, f_Freelook_cam_limit_p, C->lim_pitch.y);
			}
			else
			{
				C->lim_pitch.set(-f_Freelook_cam_limit_p, f_Freelook_cam_limit_p);
				cam_freelook = eflEnabled;
			}
		}
	}
	break;
	case eflDisabling:
	{

		if (C->bClampYaw)
		{
			float& cam_yaw = C->yaw;
			float delta = angle_difference_signed(old_torso_yaw, cam_yaw);

			if (abs(delta) < 0.05f)
			{
				C->lim_yaw.set(0, 0);
				C->bClampYaw = false;
			}
			else
			{
				cam_yaw += delta * _min(dt * 10.f, 1.f);
			}
		}

		if (!C->lim_pitch.similar({ -1.5, 1.5 }))
		{
			float& cam_pitch = C->pitch;
			float delta = angle_difference_signed(0.f, cam_pitch);

			if (abs(delta) < 0.05f)
			{
				C->lim_pitch = { -1.5, 1.5 };
			}
			else
			{
				cam_pitch += delta * _min(dt * 10.f, 1.f);
			}
		}

		if (!C->bClampYaw && C->lim_pitch.similar({ -1.5, 1.5 }))
		{
			cam_freelook = eflDisabled;
		}
	}
	break;
	}
}

void CActor::cam_UnsetFreelook()
{
	cam_freelook = eflDisabling;
}

bool CActor::CanUseFreelook()
{
	if (cam_active != eacFirstEye)
		return false;

	if (g_player_hud->script_anim_part == 2)
		return false;

	Estate state = character_physics_support()->movement()->ElevatorState()->State();
	if ((state != clbNoLadder && state != clbNone && state != clbNoState) || m_holder)
		return false;

	if (inventory().ActiveItem())
	{
		CWeapon* wep = inventory().ActiveItem()->cast_weapon();
		CMissile* msl = inventory().ActiveItem()->cast_missile();
		if (msl && msl->GetState() > CHudItem::eLastBaseState)
			return false;
		else if (wep)
		{
			if (wep->IsZoomed())
				return false;

			u32 state = wep->GetState();

			switch (state)
			{
				case CWeapon::eFire:
				case CWeapon::eFire2:
				case CWeapon::eSwitch:
				case CWeapon::eSwitchMode: return false;
				case CWeapon::eReload: return g_freelook_while_reloading;
				default: return true; // If it's none of the states mentioned above it would return true on line 278 anyways.
			}
		}
	}

	return true;
}

float cammera_into_collision_shift = 0.05f;

float CActor::CameraHeight()
{
	Fvector R;
	character_physics_support()->movement()->Box().getsize(R);
	return m_fCamHeightFactor * (R.y - cammera_into_collision_shift);
}

IC float viewport_near(float& w, float& h)
{
	w = 2.f * VIEWPORT_NEAR * tan(deg2rad(Device.fFOV) / 2.f);
	h = w * Device.fASPECT;
	float c = _sqrt(w * w + h * h);
	return _max(_max(VIEWPORT_NEAR, _max(w, h)), c);
}

ICF void calc_point(Fvector& pt, float radius, float depth, float alpha)
{
	pt.x = radius * _sin(alpha);
	pt.y = radius + radius * _cos(alpha);
	pt.z = depth;
}

ICF void calc_gl_point(Fvector& pt, const Fmatrix& xform, float radius, float angle)
{
	calc_point(pt, radius,VIEWPORT_NEAR / 2, angle);
	xform.transform_tiny(pt);
}

ICF BOOL test_point(const Fvector& pt, xrXRC& xrc, const Fmatrix33& mat, const Fvector& ext)
{
	CDB::RESULT* it = xrc.r_begin();
	CDB::RESULT* end = xrc.r_end();
	for (; it != end; it++)
	{
		CDB::RESULT& O = *it;
		if (GMLib.GetMaterialByIdx(O.material)->Flags.is(SGameMtl::flPassable))
			continue;
		if (CDB::TestBBoxTri(mat, pt, ext, O.verts,FALSE))
			return TRUE;
	}
	return FALSE;
}


IC bool test_point(const Fvector& pt, const Fmatrix33& mat, const Fvector& ext, CActor* actor)
{
	Fmatrix fmat = Fidentity;
	fmat.i.set(mat.i);
	fmat.j.set(mat.j);
	fmat.k.set(mat.k);
	fmat.c.set(pt);
	//IPhysicsShellHolder * ve = smart_cast<IPhysicsShellHolder*> ( Level().CurrentEntity() ) ;
	VERIFY(actor);
	return test_camera_box(ext, fmat, actor);
}

#ifdef	DEBUG
template<typename T>
void	dbg_draw_viewport( const T &cam_info, float _viewport_near )
{
	
	VERIFY( _viewport_near > 0.f );
	const Fvector near_plane_center = Fvector().mad( cam_info.Position(), cam_info.Direction(), _viewport_near );
	float h_w, h_h;
	viewport_size ( _viewport_near, cam_info, h_w, h_h );
	const Fvector right	= Fvector().mul( cam_info.Right(), h_w );
	const Fvector up	= Fvector().mul( cam_info.Up(), h_h );

	
	const Fvector	top_left = Fvector().sub( near_plane_center,  right ).add( up );
	const Fvector	top_right = Fvector().add( near_plane_center,  right ).add( up );
	const Fvector	bottom_left = Fvector().sub( near_plane_center,  right ).sub( up );
	const Fvector	bottom_right = Fvector().add( near_plane_center,  right ).sub( up );
	
	DBG_DrawLine( cam_info.Position(), top_left, D3DCOLOR_XRGB(255, 0, 0 ) );
	DBG_DrawLine( cam_info.Position(), top_right, D3DCOLOR_XRGB(255, 0, 0 ) );
	DBG_DrawLine( cam_info.Position(), bottom_left, D3DCOLOR_XRGB(255, 0, 0 ) );
	DBG_DrawLine( cam_info.Position(), bottom_right, D3DCOLOR_XRGB(255, 0, 0 ) );

	DBG_DrawLine( top_right, top_left, D3DCOLOR_XRGB(255, 0, 0 ) );
	DBG_DrawLine( bottom_right, top_right, D3DCOLOR_XRGB(255, 0, 0 ) );
	DBG_DrawLine( top_left, bottom_left, D3DCOLOR_XRGB(255, 0, 0 ) );
	DBG_DrawLine( bottom_left, bottom_right, D3DCOLOR_XRGB(255, 0, 0 ) );

}
#endif
IC void get_box_mat(Fmatrix33& mat, float alpha, const SRotation& r_torso)
{
	float dZ = ((PI_DIV_2 - ((PI + alpha) / 2)));
	Fmatrix xformR;
	xformR.setXYZ(-r_torso.pitch, r_torso.yaw, -dZ);
	mat.i = xformR.i;
	mat.j = xformR.j;
	mat.k = xformR.k;
}

IC void get_q_box(Fbox& xf, float c, float alpha, float radius)
{
	Fvector src_pt, tgt_pt;
	calc_point(tgt_pt, radius, 0, alpha);
	src_pt.set(0, tgt_pt.y, 0);
	xf.invalidate();
	xf.modify(src_pt);
	xf.modify(tgt_pt);
	xf.grow(c);
}

IC void get_cam_oob(Fvector& bc, Fvector& bd, Fmatrix33& mat, const Fmatrix& xform, const SRotation& r_torso,
                    float alpha, float radius, float c)
{
	get_box_mat(mat, alpha, r_torso);
	Fbox xf;
	get_q_box(xf, c, alpha, radius);
	xf.xform(Fbox().set(xf), xform);
	// query
	xf.get_CD(bc, bd);
}

IC void get_cam_oob(Fvector& bd, Fmatrix& mat, const Fmatrix& xform, const SRotation& r_torso, float alpha,
                    float radius, float c)
{
	Fmatrix33 mat3;
	Fvector bc;
	get_cam_oob(bc, bd, mat3, xform, r_torso, alpha, radius, c);
	mat.set(Fidentity);
	mat.i.set(mat3.i);
	mat.j.set(mat3.j);
	mat.k.set(mat3.k);
	mat.c.set(bc);
}

void CActor::cam_Lookout(const Fmatrix& xform, float camera_height)
{
	if (!fis_zero(r_torso_tgt_roll))
	{
		float w, h;
		float c = viewport_near(w, h);
		w /= 2.f;
		h /= 2.f;
		float alpha = r_torso_tgt_roll / 2.f;
		float radius = camera_height * 0.5f;
		// init valid angle
		float valid_angle = alpha;
		Fvector bc, bd;
		Fmatrix33 mat;
		get_cam_oob(bc, bd, mat, xform, r_torso, alpha, radius, c);

		/*
		xrXRC				xrc			;
		xrc.box_options		(0)			;
		xrc.box_query		(Level().ObjectSpace.GetStaticModel(), bc, bd)		;
		u32 tri_count		= xrc.r_count();

		*/
		//if (tri_count)		
		{
			float da = 0.f;
			BOOL bIntersect = FALSE;
			Fvector ext = {w, h,VIEWPORT_NEAR / 2};
			Fvector pt;
			calc_gl_point(pt, xform, radius, alpha);
			if (test_point(pt, mat, ext, this))
			{
				da = PI / 1000.f;
				if (!fis_zero(r_torso.roll))
					da *= r_torso.roll / _abs(r_torso.roll);
				float angle = 0.f;
				for (; _abs(angle) < _abs(alpha); angle += da)
				{
					Fvector pt;
					calc_gl_point(pt, xform, radius, angle);
					if (test_point(pt, mat, ext, this))
					{
						bIntersect = TRUE;
						break;
					}
				}
				valid_angle = bIntersect ? angle : alpha;
			}
		}
		r_torso.roll = valid_angle * 2.f;
		r_torso_tgt_roll = r_torso.roll;
	}
	else
	{
		r_torso_tgt_roll = 0.f;
		r_torso.roll = 0.f;
	}
}
#ifdef	DEBUG
BOOL ik_cam_shift = true;
float ik_cam_shift_tolerance = 0.2f;
float ik_cam_shift_speed = 0.01f;
#else
static const BOOL ik_cam_shift = true;
static const float ik_cam_shift_tolerance = 0.2f;
static const float ik_cam_shift_speed = 0.01f;
#endif

BOOL firstPersonDeath = TRUE;
float offsetH = 0;
float offsetP = 0;
float offsetB = 0;
float offsetX = 0;
float offsetY = 0;
float offsetZ = 0;
float viewportNearOffset = 0;
float firstPersonDeathHeadScale = 3.f;

// The objective diameter of the scope in use, mm, for the renderer's exit pupil (r__scope_light, r__scope_eye);
// 0 = unknown, the renderer then estimates it from the magnification. GAMMA's configs carry no optics data: the
// real scopes behind its sections (published specs), matched in the scope's and the weapon's section names.
extern float g_scope_objective_mm; // defined by the renderer (xrRender_console.cpp), which reads it
extern u32 g_scope_3dss_lens_frame;
static float scope_objective_mm(CWeapon* weapon)
{
	static const struct
	{
		const char* key;
		float mm;
	} specs[] = {
		{"march_f_shorty", 24.f}, {"marchf", 52.f},  {"atacr", 56.f},       {"acog2x", 20.f},      {"acog", 32.f},
		{"pso1", 24.f},           {"1p29", 26.f},    {"1p59", 40.f},        {"1p69", 40.f},        {"1p78", 24.f},
		{"kashtan", 24.f},        {"bravo4", 30.f},  {"c79", 28.f},         {"hamr", 24.f},        {"leupold", 40.f},
		{"p4x32", 32.f},          {"po4x34", 34.f},  {"ps320", 24.f},       {"razorhd", 24.f},     {"specter", 32.f},
		{"spec_alt", 32.f},       {"susat", 25.f},   {"triji", 28.f},       {"scope_pu", 22.f},    {"zf4", 24.f},
		{"scope_g43", 24.f},      {"sv98", 40.f},    {"l96a1", 50.f},       {"m98b", 56.f},        {"remington700", 40.f},
		{"k98", 36.f},            {"steyr_scout", 28.f}, {"wpn_aug", 24.f}, {"fn2000", 20.f},      {"g36", 24.f},
		{"pgo7", 30.f},
	};
	static shared_str s_scope, s_weapon;
	static float s_mm = 0.f;
	const shared_str scope = weapon->GetScopeName(), section = weapon->cNameSect();
	if (scope == s_scope && section == s_weapon)
		return s_mm;
	s_scope = scope;
	s_weapon = section;
	s_mm = 0.f;
	for (const char* name : {scope.c_str(), section.c_str()})
	{
		if (!name || s_mm > 0.f)
			continue;
		for (const auto& spec : specs)
			if (strstr(name, spec.key))
			{
				s_mm = spec.mm;
				break;
			}
	}
	return s_mm;
}

// g_scope_breath: a rifle held by hand is never still. Breathing lifts and lowers it (a 4 s cycle with the natural
// pause after the exhale, when shooters take the shot), the pulse knocks it, the muscles tremble; standing more than
// crouching, much more while walking or out of breath.
// Applied to the weapon model (player_hud), not the camera.
int g_scope_breath = 0;
int g_scope_recoil_rigid = 1; // default on (user decision 2026-12-21): burst A/B barrel vs eye 8.6 -> 0.0 mrad
extern int g_scope_recoil_trace;
u32 g_scope_kick_frame = u32(-1);
Fvector g_scope_kick;
// strengths for the launcher's sliders, 1 = as tuned: breathing, muscle tremor, pulse, the weapon's inertia (its lag
// time), how long the breath can be held; 0 turns that part off
float g_scope_sway_breath = 1.f, g_scope_sway_tremor = 1.f, g_scope_sway_pulse = 1.f, g_scope_inertia = 1.f,
	  g_scope_hold_time = 1.f;
// the key that holds the breath while aimed, by its bind name (kLSHIFT, mouse4...); "default" (or empty) = the
// walk key (accel)
string64 g_scope_breath_key = "default";
Fvector2 g_hud_sway = {0.f, 0.f}; // yaw, pitch of the weapon model off the camera, radians (player_hud.cpp)
static Fvector2 scope_hold_sway(CActor* actor, float dt)
{
	static float s_weight = 0.f, s_phase = 0.f, s_pulse = 0.f;
	CWeapon* weapon = smart_cast<CWeapon*>(actor->inventory().ActiveItem());
	// a new weapon must show its own 3DSS lens before it runs as PiP (the stamp is of the last weapon's lens)
	static u16 s_weapon_id = u16(-1);
	const u16 weapon_id = weapon ? weapon->ID() : u16(-1);
	if (weapon_id != s_weapon_id)
	{
		s_weapon_id = weapon_id;
		g_scope_3dss_lens_frame = 0;
	}
	// a gap in the calls (a vehicle, a level load): start over, not a jump of the weapon
	static u32 s_last_frame = 0;
	const bool resumed = Device.dwFrame - s_last_frame > 4;
	s_last_frame = Device.dwFrame;
	if (resumed)
		s_weight = 0.f;
	g_scope_objective_mm = weapon && weapon->IsZoomed() ? scope_objective_mm(weapon) : 0.f;
	// 3DSS scopes built into a weapon have no scope addon status: a second viewport lens marks them
	// any aimed weapon: iron sights, red dots and scopes alike
	const bool aimed = g_scope_breath && weapon && weapon->IsZoomed();
	static const bool debug = getenv("XR_SCOPE_DEBUG") != nullptr;
	static u32 s_calls = 0;
	const bool log_now = debug && ++s_calls % 30 == 0;
	if (log_now && s_weight < 1e-3f)
		Msg("* [scope] hold: off (breath %d weapon %d zoomed %d scope %d lens %d)", g_scope_breath, weapon != nullptr,
			weapon && weapon->IsZoomed(), weapon && weapon->IsScopeAttached(), weapon && weapon->IsSecondVPZoomPresent());
	s_weight += ((aimed ? 1.f : 0.f) - s_weight) * (1.f - expf(-dt / 0.4f));
	// the rifle's inertia: it follows a turn of the head late, so a red dot or reticle trails behind the turn and
	// settles back. Its own angle in the camera's frame (setHPB: h = -yaw, p = -pitch) keeps what the camera turned
	// and relaxes in tau, longer for a heavier weapon (an SMG ~40 ms, a 6 kg rifle ~70 ms)
	static float s_lag_h = 0.f, s_lag_p = 0.f, s_yaw = 0.f, s_pitch = 0.f;
	CCameraBase* eye = actor->cam_FirstEye();
	const float yaw = eye->yaw, pitch = eye->pitch;
	if (resumed || s_weight < 1e-3f || dt <= 0.f || dt > 0.25f || g_scope_inertia <= 0.f)
		s_lag_h = s_lag_p = 0.f;
	else
	{
		const float tau = g_scope_inertia * (0.025f + 0.008f * clampr(weapon ? weapon->Weight() : 3.f, 0.5f, 12.f));
		const float keep = expf(-dt / tau);
		// the shot's camera kick is not a turn of the head: the rifle moves with it (stock), else the reticle dipped
		// and came back on every shot. on_weapon_shot_update applied this delta earlier in cam_Update, and the shot
		// effector recomputes it only later (Cameras().UpdateFromCamera), so it is exactly this frame's kick
		const Fvector recoil = actor->weapon_recoil_last_delta(); // x: pitch, y: yaw added to the camera
		s_lag_h = (s_lag_h + angle_difference_signed(yaw, s_yaw) - recoil.y) * keep;
		s_lag_p = (s_lag_p + angle_difference_signed(pitch, s_pitch) - recoil.x) * keep;
		const float lag = _sqrt(s_lag_h * s_lag_h + s_lag_p * s_lag_p), most = 0.06f;
		if (lag > most)
			s_lag_h *= most / lag, s_lag_p *= most / lag;
	}
	s_yaw = yaw;
	s_pitch = pitch;
	if (s_weight < 1e-3f)
		return {0.f, 0.f};
	const u32 state = actor->MovingState();
	float stance = (state & mcCrouch) ? ((state & mcAccel) ? 0.45f : 0.6f) : 1.f;
	if (state & (mcFwd | mcBack | mcLStrafe | mcRStrafe))
		stance *= 2.f;
	const float power = clampr(actor->conditions().GetPower(), 0.f, 1.f);
	float tired = 1.f + 1.5f * (1.f - power);
	// holding the breath (the walk key, Shift, while aimed): the chest stops for a few seconds, less when out of
	// breath; then the muscles shake more and more, and past the limit the shooter must breathe and gasps a while
	static float s_held = 0.f, s_gasp = 0.f, s_still = 0.f;
	bool key = false;
	if (g_scope_breath_key[0] && xr_strcmp(g_scope_breath_key, "default"))
	{
		// resolved when the name changes: an unknown name is logged once and holds nothing
		static string64 s_name = "";
		static int s_dik = 0;
		if (xr_strcmp(s_name, g_scope_breath_key))
		{
			xr_strcpy(s_name, g_scope_breath_key);
			const _keyboard* kb = keyname_to_ptr(s_name);
			s_dik = kb ? kb->dik : 0;
		}
		key = s_dik && pInput->iGetAsyncKeyState(s_dik);
	}
	else
		for (int i = 0; i < 2; ++i)
		{
			const int dik = get_action_dik(kACCEL, i);
			key = key || (dik && pInput->iGetAsyncKeyState(dik));
		}
	const float limit = (4.f + 5.f * power) * g_scope_hold_time; // seconds
	const bool holding = key && s_gasp <= 0.f && s_weight > 0.5f && g_scope_hold_time > 0.f;
	if (holding)
	{
		s_held += dt;
		if (s_held > limit + 2.f) // can't any longer
		{
			s_gasp = 3.f + 2.f * (1.f - power);
			s_held = limit;
		}
	}
	else
	{
		s_held = _max(0.f, s_held - dt * 0.8f);
		s_gasp = _max(0.f, s_gasp - dt);
	}
	s_still += ((holding ? 1.f : 0.f) - s_still) * (1.f - expf(-dt / 0.5f));
	const float strain = holding ? clampr((s_held - 0.6f * limit) / (0.4f * limit + 2.f), 0.f, 1.f) : 0.f;
	if (s_gasp > 0.f)
		tired += 1.f;
	// faster breathing and heart when tired; the breath stands still while held
	if (!holding)
		s_phase = fmodf(s_phase + dt * (0.7f + 0.3f * tired) / 4.f, 1.f);
	s_pulse = fmodf(s_pulse + dt * 1.2f * (0.8f + 0.2f * tired), 1.f);
	const float p = s_phase * 4.f; // seconds into a 4 s cycle
	auto smooth = [](float x) { x = clampr(x, 0.f, 1.f); return x * x * (3.f - 2.f * x); };
	const float breath = p < 1.5f ? smooth(p / 1.5f) : p < 3.f ? 1.f - smooth((p - 1.5f) / 1.5f) : 0.f;
	const float beat = expf(-((s_pulse - 0.1f) / 0.06f) * ((s_pulse - 0.1f) / 0.06f));
	const float t = Device.fTimeGlobal;
	const float tremor_p = 0.5f * sinf(t * 4.46f) + 0.3f * sinf(t * 8.36f + 1.f) + 0.2f * sinf(t * 18.2f + 2.f);
	const float tremor_y = 0.5f * sinf(t * 3.77f + 0.5f) + 0.3f * sinf(t * 9.1f + 2.5f) + 0.2f * sinf(t * 16.6f);
	const float k = stance * tired * s_weight;
	if (log_now)
		Msg("* [scope] hold: weight %.2f stance %.2f tired %.2f breath %.2f beat %.2f objective %.0f mm lag %.1f %.1f mrad, "
			"held %.1f of %.1f s gasp %.1f", s_weight, stance, tired, breath, beat, g_scope_objective_mm, 1000.f * s_lag_h,
			1000.f * s_lag_p, s_held, limit, s_gasp);
	// standing unsupported the hold wanders ~1-2 mrad here (tuned down after play: more read as too much), breathing
	// mostly up and down
	const float chest = 1.f - s_still;									  // breathing left
	const float shake = (1.f - 0.5f * s_still) * (1.f + 2.5f * strain * strain); // held: steadier, then shaking
	const float kb = k * g_scope_sway_breath, kt = k * g_scope_sway_tremor;
	return {kb * 0.3e-3f * (breath - 0.5f) * chest + kt * 0.6e-3f * tremor_y * shake + s_weight * s_lag_h,
		kb * 1.0e-3f * (breath - 0.5f) * chest + kt * 0.6e-3f * tremor_p * shake +
			g_scope_sway_pulse * tired * s_weight * 0.3e-3f * beat +
			s_weight * s_lag_p};
}

void CActor::cam_Update(float dt, float fFOV)
{
	if (m_holder) return;

	// HUD FOV Update
	if (this == Level().CurrentControlEntity())
	{
		if (eacFirstEye == cam_active)
		{
			CHudItem* pItem = smart_cast<CHudItem*>(inventory().ActiveItem());
			CHudItem* pDevice = smart_cast<CHudItem*>(inventory().ItemFromSlot(DETECTOR_SLOT));

			if (pItem && pItem->IsAttachedToHUD() && pDevice && pDevice->IsAttachedToHUD())
				psHUD_FOV = fminf(pItem->GetHudFov(), pDevice->GetHudFov());
			else if (pItem && pItem->IsAttachedToHUD())
				psHUD_FOV = pItem->GetHudFov();
			else if (pDevice && pDevice->IsAttachedToHUD())
				psHUD_FOV = pDevice->GetHudFov();
			else
				psHUD_FOV = psHUD_FOV_def;
		}
		else
			psHUD_FOV = psHUD_FOV_def;
	}

	if (cam_freelook != eflDisabled && cam_active != eacFreeLook)
		camUpdateFreelook(dt);

	if ((mstate_real & mcClimb) && (cam_active != eacFreeLook))
	{
		if (cam_freelook != eflDisabled)
			cam_UnsetFreelook();
		camUpdateLadder(dt);
	}
		
	on_weapon_shot_update();
	float y_shift = 0;

	if (GamePersistent().GameType() != eGameIDSingle && ik_cam_shift && character_physics_support() &&
		character_physics_support()->ik_controller())
	{
		y_shift = character_physics_support()->ik_controller()->Shift();
		float cam_smooth_k = 1.f;
		if (_abs(y_shift - current_ik_cam_shift) > ik_cam_shift_tolerance)
		{
			cam_smooth_k = 1.f - ik_cam_shift_speed * dt / 0.01f;
		}

		if (_abs(y_shift) < ik_cam_shift_tolerance / 2.f)
			cam_smooth_k = 1.f - ik_cam_shift_speed * 1.f / 0.01f * dt;
		clamp(cam_smooth_k, 0.f, 1.f);
		current_ik_cam_shift = cam_smooth_k * current_ik_cam_shift + y_shift * (1.f - cam_smooth_k);
	}
	else
		current_ik_cam_shift = 0;

	// Alex ADD: smooth crouch fix
	float HeightInterpolationSpeed = 4.f;

	if (CurrentHeight < 0.0f)
		CurrentHeight = CameraHeight();

	if (CurrentHeight != CameraHeight())
	{
		CurrentHeight = (CurrentHeight * (1.0f - HeightInterpolationSpeed * dt)) + (CameraHeight() *
			HeightInterpolationSpeed * dt);
	}

	Fvector point = {0, CurrentHeight + current_ik_cam_shift, 0};
	Fvector dangle = {0, 0, 0};
	Fmatrix xform;
	xform.setXYZ(0, r_torso.yaw, 0);
	xform.translate_over(XFORM().c);

	// lookout
	if (this == Level().CurrentControlEntity())
		cam_Lookout(xform, point.y);


	if (!fis_zero(r_torso.roll))
	{
		float radius = point.y * 0.5f;
		float valid_angle = r_torso.roll / 2.f;
		calc_point(point, radius, 0, valid_angle);
		dangle.z = (PI_DIV_2 - ((PI + valid_angle) / 2));
	}

	float flCurrentPlayerY = xform.c.y;

	// Smooth out stair step ups
	if ((character_physics_support()->movement()->Environment() == CPHMovementControl::peOnGround) && (flCurrentPlayerY
		- fPrevCamPos > 0))
	{
		fPrevCamPos += dt * 1.5f;
		if (fPrevCamPos > flCurrentPlayerY)
			fPrevCamPos = flCurrentPlayerY;
		if (flCurrentPlayerY - fPrevCamPos > 0.2f)
			fPrevCamPos = flCurrentPlayerY - 0.2f;
		point.y += fPrevCamPos - flCurrentPlayerY;
	}
	else
	{
		fPrevCamPos = flCurrentPlayerY;
	}

	float _viewport_near = VIEWPORT_NEAR;
	// calc point
	xform.transform_tiny(point);

	if (this == Level().CurrentControlEntity())
	{
		// the rifle sways, not the head: player_hud turns the weapon model by it (sights, lenses and, with
		// g_aimpos_zoom on, the shot follow the barrel), the world seen beside it stays still
		g_hud_sway = scope_hold_sway(this, dt);
	}

	CCameraBase* C = cam_Active();

	C->Update(point, dangle);
	C->f_fov = fFOV;

	if (eacFirstEye != cam_active)
	{
		cameras[eacFirstEye]->Update(point, dangle);
		cameras[eacFirstEye]->f_fov = fFOV;
	}
	if (Level().CurrentEntity() == this)
	{
		collide_camera(*cameras[eacFirstEye], _viewport_near, this);
	}

    static bool firstPersonDeathDied = false;
	if (cam_active == eacFirstEye) {
        bool firstPersonDeathDiedNow = firstPersonDeath && !g_Alive() && m_FPCam;
		if (firstPersonDeathDiedNow) {
            if (firstPersonDeathDied != firstPersonDeathDiedNow)
            {
                if (m_pPhysicsShell)
                {
                    auto head = m_pPhysicsShell->get_Element("bip01_head");
                    if (head)
                        head->SetScale(firstPersonDeathHeadScale);
                }
            }
			IKinematics* k = Visual()->dcast_PKinematics();

			// Get eye bone position
			CBoneInstance& eyeBone = k->LL_GetBoneInstance(m_eye_right);
			Fmatrix matrix = Fidentity;
			matrix.mul_43(XFORM(), eyeBone.mTransform);
			Fvector camPos = (matrix.c);

			// Get head bone direction, works better for first person death
			CBoneInstance& headBone = k->LL_GetBoneInstance(m_head);
			Fmatrix matrixDir = Fidentity;
			Fvector camDir;
			matrixDir.mul_43(XFORM(), headBone.mTransform);
			matrixDir.getHPB(camDir);

			// Adjust camera direction
			Fvector adjustedCamDir;
			adjustedCamDir.set(camDir).setHP(
				camDir.x + deg2rad(8.f) + deg2rad(offsetH),
				camDir.y - deg2rad(20.f) + deg2rad(offsetP)
			);
			camDir.set(
				adjustedCamDir.getH(),
				adjustedCamDir.getP(),
				camDir.z + deg2rad(90.f) + deg2rad(offsetB)
			);
			if (camDir.x < 0) {
				camDir.x = PI_MUL_2 + camDir.x;
			}

			Fvector dir, dirUp, dirRight;
			dir.setHP(camDir.x, camDir.y);
			Fvector::generate_orthonormal_basis_normalized(dir, dirUp, dirRight);

			camPos.mad(dir, -0.04 + offsetZ);
			camPos.mad(dirUp, offsetY);
			camPos.mad(dirRight, -0.01 + offsetX);

			m_FPCam->m_HPB.set(camDir);
			m_FPCam->m_Position.set(camPos);
			_viewport_near = VIEWPORT_NEAR - 0.08 + viewportNearOffset;
			//Cameras().ApplyDevice(_viewport_near);
		}
        firstPersonDeathDied = firstPersonDeathDiedNow;
	}

	//Alundaio -psp always
	//if( psActorFlags.test(AF_PSP) )
	//{
	Cameras().UpdateFromCamera(C);
	//}else
	//{
	//	Cameras().UpdateFromCamera			(cameras[eacFirstEye]);
	//}
	//-Alundaio

	fCurAVelocity = vPrevCamDir.sub(cameras[eacFirstEye]->vDirection).magnitude() / Device.fTimeDelta;
	vPrevCamDir = cameras[eacFirstEye]->vDirection;

	// Высчитываем разницу между предыдущим и текущим Yaw \ Pitch от 1-го лица //--#SM+ Begin#--
	float& cam_yaw_cur = cameras[eacFirstEye]->yaw;
	float& cam_pitch_cur = cameras[eacFirstEye]->pitch;

	static bool freelook_last_frame;
	static float cam_yaw_prev = cam_yaw_cur;
	static float cam_pitch_prev = cam_pitch_cur;

	fFPCamYawMagnitude = freelook_last_frame ? 0.f : (1.f - freelook_cam_control) * (angle_difference_signed(cam_yaw_prev, cam_yaw_cur) / Device.fTimeDelta); // L+ / R-
	fFPCamPitchMagnitude = freelook_last_frame ? 0.f : (1.f - freelook_cam_control) * (angle_difference_signed(cam_pitch_prev, cam_pitch_cur) / Device.fTimeDelta); //U+ / D-

	freelook_last_frame = cam_freelook == eflDisabling;
	cam_yaw_prev = cam_yaw_cur;
	cam_pitch_prev = cam_pitch_cur;
	//--#SM+ End#--

#ifdef DEBUG
	if( dbg_draw_camera_collision )
	{
		dbg_draw_viewport( *cameras[eacFirstEye], _viewport_near );
		dbg_draw_viewport( Cameras(), _viewport_near );
	}
#endif

	if (Level().CurrentEntity() == this)
	{
		Level().Cameras().UpdateFromCamera(C);
		if (eacFirstEye == cam_active && !Level().Cameras().GetCamEffector(cefDemo) && !Device.m_SecondViewport.IsSVPActive())
		{
			Cameras().ApplyDevice(_viewport_near);
		}
	}
}

// shot effector stuff
void CActor::update_camera(CCameraShotEffector* effector)
{
	if (!effector) return;
	//	if (Level().CurrentViewEntity() != this) return;

	CCameraBase* pACam = cam_Active();
	if (!pACam) return;

	if (pACam->bClampPitch)
	{
		while (pACam->pitch < pACam->lim_pitch[0])
			pACam->pitch += PI_MUL_2;
		while (pACam->pitch > pACam->lim_pitch[1])
			pACam->pitch -= PI_MUL_2;
	}

	effector->ChangeHP(&(pACam->pitch), &(pACam->yaw));

	if (pACam->bClampYaw) clamp(pACam->yaw, pACam->lim_yaw[0], pACam->lim_yaw[1]);
	if (pACam->bClampPitch) clamp(pACam->pitch, pACam->lim_pitch[0], pACam->lim_pitch[1]);

	// ProcessCam will overwrite this delta, and the final return removes the effector.
	if ((g_scope_recoil_rigid || g_scope_recoil_trace) && this == g_actor)
	{
		effector->GetLastDelta(g_scope_kick);
		g_scope_kick_frame = Core.dwFrame;
	}

	if (effector && !effector->IsActive())
	{
		Cameras().RemoveCamEffector(eCEShot);
	}
}


#ifdef DEBUG
void dbg_draw_frustum (float FOV, float _FAR, float A, Fvector &P, Fvector &D, Fvector &U);
extern	Flags32	dbg_net_Draw_Flags;
extern	BOOL g_bDrawBulletHit;

void CActor::OnRender	()
{
#ifdef DEBUG
	if (inventory().ActiveItem())
		inventory().ActiveItem()->OnRender();
#endif
	if (!bDebug)				return;

	if ((dbg_net_Draw_Flags.is_any(dbg_draw_actor_phys)))
		character_physics_support()->movement()->dbg_Draw	();

	

	OnRender_Network();

	inherited::OnRender();
}
#endif
