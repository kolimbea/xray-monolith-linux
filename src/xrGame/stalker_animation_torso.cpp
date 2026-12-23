////////////////////////////////////////////////////////////////////////////
//	Module 		: stalker_torso_animation.cpp
//	Created 	: 19.11.2004
//  Modified 	: 19.11.2004
//	Author		: Dmitriy Iassenev
//	Description : Torso animations for monster "Stalker"
////////////////////////////////////////////////////////////////////////////

#include "StdAfx.h"
#include "stalker_animation_manager.h"
#include "ai/stalker/ai_stalker.h"
#include "Inventory.h"
#include "Weapon.h"
#include "Missile.h"
#include "object_handler_space.h"
#include "object_handler_planner.h"
#include "stalker_movement_manager_smart_cover.h"
#include "EntityCondition.h"
#include "stalker_animation_data.h"
#include "stalker_animation_manager_impl.h"

const u32 need_look_back_time_interval = 2000;

// NPC relaxed standing idle source (cvar npc_relaxed_idle_mode): 0 vanilla player pose, 1 own idle_0, 2 per-NPC spread across the authored variants
int g_npc_relaxed_idle_mode = 0;

// Torso motions are looked up by fixed set and index numbers in what the model's animations provide; a model
// from a mod can lack a set or a variant (tester crash: a crouched free-state stalker, address 0x4). Out of
// range: the set's first variant, else the first motion of the stand body state, so the stalker keeps
// animating instead of the game reading past an empty vector.
static const xr_vector<CAniVector>& torso_sets(const xr_vector<CStalkerAnimationState>& states, u32 body_state, u32 slot)
{
	static const xr_vector<CAniVector> none;
	if (body_state >= states.size() || slot >= states[body_state].m_torso.A.size())
		return none;
	return states[body_state].m_torso.A[slot].A;
}

static MotionID torso_pick(const xr_vector<CAniVector>& sets, u32 set, u32 index,
                           const xr_vector<CStalkerAnimationState>& states, LPCSTR visual)
{
	if (set < sets.size() && index < sets[set].A.size())
		return sets[set].A[index];
	static std::atomic<u32> reported{0};
	if (reported.fetch_add(1, std::memory_order_relaxed) < 16)
		Msg("! stalker animation: visual [%s] has no torso motion %u of set %u, using another", visual, index, set);
	if (set < sets.size() && !sets[set].A.empty())
		return sets[set].A[0];
	for (u32 b : {u32(eBodyStateStand), u32(eBodyStateCrouch)})
		if (b < states.size())
			for (const auto& slot : states[b].m_torso.A)
				for (const CAniVector& v : slot.A)
					if (!v.A.empty())
						return v.A[0];
	return MotionID();
}

#define TORSO_PICK(sets, set, index) torso_pick(sets, u32(set), u32(index), m_data_storage->m_part_animations.A, object().cNameVisual().c_str())

static u32 set_size(const xr_vector<CAniVector>& sets, u32 set) { return set < sets.size() ? (u32)sets[set].A.size() : 0; }

static u32 relaxed_idle_index(u16 id, u32 count)
{
	switch (g_npc_relaxed_idle_mode)
	{
	case 1:  return 0;
	case 2:  return count ? (id % count) : 0;
	default: return 1;
	}
}

MotionID CStalkerAnimationManager::aim_animation(const u32& slot, const xr_vector<CAniVector>& animation,
                                                 const u32& index) const
{
	if (!m_special_danger_move)
		return (TORSO_PICK(animation, 6, index));

	if (slot != 2)
		return (TORSO_PICK(animation, 6, index));

	if (set_size(animation, u32(6)) < 7)
	{
		//Alundaio: No need for message as many npcs have special danger move and very few don't
#ifdef DEBUG
		Msg							(
			"! cannot find special danger animations for object with visual %s",
			object().cNameVisual().c_str()
		);
#endif
		//-Alundaio
		return (TORSO_PICK(animation, 6, index));
	}

	switch (index)
	{
	case 0: return (TORSO_PICK(animation, 6, 4));
	case 2: return (TORSO_PICK(animation, 6, 5));
	case 3: return (TORSO_PICK(animation, 6, 6));
	default: NODEFAULT;
	}

#ifdef DEBUG
	return							(MotionID());
#endif // DEBUG
}

void CStalkerAnimationManager::torso_play_callback(CBlend* blend)
{
	CAI_Stalker* object = (CAI_Stalker*)blend->CallbackParam;
	VERIFY(object);

	CStalkerAnimationManager& animation = object->animation();
	CStalkerAnimationPair& pair = animation.torso();
	pair.on_animation_end();

	if (animation.m_looking_back)
	{
		animation.m_change_direction_time = Device.dwTimeGlobal + need_look_back_time_interval;
		animation.m_looking_back = 0;
	}
}

MotionID CStalkerAnimationManager::no_object_animation(const EBodyState& body_state) const
{
	const CAI_Stalker& stalker = object();
	const stalker_movement_manager_smart_cover& movement = stalker.movement();
	const xr_vector<CAniVector>& animation = torso_sets(m_data_storage->m_part_animations.A, body_state, 0);
	const xr_vector<CAniVector>& free_stand = torso_sets(m_data_storage->m_part_animations.A, eBodyStateStand, 0);

	if (eMentalStateFree == movement.mental_state())
	{
		VERIFY3(
			eBodyStateStand == movement.body_state(),
			"Cannot run FREE animations, when body state is not stand!",
			*stalker.cName()
		);

		if (standing())
			return (TORSO_PICK(animation, 9, relaxed_idle_index(object().ID(), set_size(animation, 9))));

		// Free walk/run torso motions exist only for the stand body state. A crouched stalker in the
		// free mental state has none: indexing the empty set crashed the game (tester, v0.2.2,
		// address 0x4). Use the stand set, else fall through to the aim motions below.
		const u32 free_move = 7 + movement.movement_type();
		if (set_size(animation, u32(free_move)) > 1)
			return (TORSO_PICK(animation, free_move, 1));
		if (set_size(free_stand, u32(free_move)) > 1)
			return (TORSO_PICK(free_stand, free_move, 1));
	}

	if (standing())
		return (aim_animation(0, animation, 0));

	if (eMovementTypeWalk == movement.movement_type())
		return (aim_animation(0, animation, 2));

	VERIFY(eMovementTypeRun == movement.movement_type());
	return (aim_animation(0, animation, 3));
}

MotionID CStalkerAnimationManager::unknown_object_animation(u32 slot, const EBodyState& body_state) const
{
	// animation shortcuts
	typedef CStalkerAnimationState STATE;
	const xr_vector<STATE>& part_animations = m_data_storage->m_part_animations.A;
	const xr_vector<CAniVector>& animation = torso_sets(part_animations, body_state, slot);
	const xr_vector<CAniVector>& animation_stand = torso_sets(part_animations, eBodyStateStand, slot);

	// stalker shortcuts
	const CAI_Stalker& stalker = object();
	const stalker_movement_manager_smart_cover& movement = stalker.movement();
	u32 id = stalker.CObjectHandler::planner().current_action_state_id();

	switch (id)
	{
	case ObjectHandlerSpace::eWorldOperatorFire1:
	case ObjectHandlerSpace::eWorldOperatorFire2:
	case ObjectHandlerSpace::eWorldOperatorAim1:
	case ObjectHandlerSpace::eWorldOperatorAim2:
	case ObjectHandlerSpace::eWorldOperatorAimingReady1:
	case ObjectHandlerSpace::eWorldOperatorAimingReady2:
	case ObjectHandlerSpace::eWorldOperatorQueueWait1:
	case ObjectHandlerSpace::eWorldOperatorQueueWait2:
		{
			if (standing())
				return (aim_animation(slot, animation, 0));

			if (eMovementTypeWalk == movement.movement_type())
			{
				if ((body_state == eBodyStateStand) && (slot == 2) && need_look_back())
					return (TORSO_PICK(animation, 13 + m_looking_back - 1, 1));
				else
					return (aim_animation(slot, animation, 0));
			}

			if ((body_state == eBodyStateStand) && (slot == 2) && need_look_back())
				return (TORSO_PICK(animation, 13 + m_looking_back - 1, 0));

			VERIFY(eMovementTypeRun == movement.movement_type());
			return (aim_animation(slot, animation, 3));
		}

	case ObjectHandlerSpace::eWorldOperatorStrapping:
		return (TORSO_PICK(animation_stand, 11, 0));
	case ObjectHandlerSpace::eWorldOperatorUnstrapping:
		return (TORSO_PICK(animation_stand, 12, 0));
	case ObjectHandlerSpace::eWorldOperatorStrapping2Idle:
		return (TORSO_PICK(animation_stand, 11, 1));
	case ObjectHandlerSpace::eWorldOperatorUnstrapping2Idle:
		return (TORSO_PICK(animation_stand, 12, 1));
	}

	if (eMentalStateFree == movement.mental_state())
	{
		VERIFY3(
			eBodyStateStand == movement.body_state(),
			"Cannot run FREE animation when body state is not stand!",
			*object().cName()
		);

		if (standing())
			return (TORSO_PICK(animation, 9, relaxed_idle_index(object().ID(), set_size(animation, 9))));

		// Free walk/run torso motions exist only for the stand body state. A crouched stalker in the
		// free mental state has none: indexing the empty set crashed the game (tester, v0.2.2,
		// address 0x4). Use the stand set, else fall through to the aim motions below.
		const u32 free_move = 7 + movement.movement_type();
		if (set_size(animation, u32(free_move)) > 1)
			return (TORSO_PICK(animation, free_move, 1));
		if (set_size(animation_stand, u32(free_move)) > 1)
			return (TORSO_PICK(animation_stand, free_move, 1));
	}

	if (standing())
		return (aim_animation(slot, animation, 0));

	if (eMovementTypeWalk == movement.movement_type())
		return (aim_animation(slot, animation, 2));

	VERIFY(eMovementTypeRun == movement.movement_type());

	if (eBodyStateStand == movement.body_state())
		return (aim_animation(slot, animation, 3));

	return (aim_animation(slot, animation, 3));
}

MotionID CStalkerAnimationManager::weapon_animation(u32 slot, const EBodyState& body_state)
{
	const xr_vector<CAniVector>& animation = torso_sets(m_data_storage->m_part_animations.A, body_state, slot);

	//Alun: Fix stalker sprint
	if (eMentalStatePanic == object().movement().mental_state() && eMovementTypeRun == object()
	                                                                                   .movement().movement_type() &&
		body_state == eBodyStateStand && !fis_zero(
			object().movement().speed(object().character_physics_support()->movement())))
	{
		return (TORSO_PICK(animation, 15, 0));
	}

	switch (m_weapon->GetState())
	{
	case CWeapon::eReload:
		{
			switch (m_weapon->GetReloadState())
			{
			case CWeapon::eSubstateReloadBegin:
				return (TORSO_PICK(animation, 4, 0));
			case CWeapon::eSubstateReloadInProcess:
				return (TORSO_PICK(animation, 4, 1));
			case CWeapon::eSubstateReloadEnd:
				return (TORSO_PICK(animation, 4, 2));
			case CWeapon::eSubstateReloadUnjam:
				return (TORSO_PICK(animation, 4, 2));

			default: NODEFAULT;
			}
#ifdef DEBUG
			return					(TORSO_PICK(animation, 4, 0));
#endif
		}
	case CWeapon::eShowing:
		return ((set_size(animation, 0) ? torso().select(animation[0].A) : TORSO_PICK(animation, 0, 0)));
	case CWeapon::eHiding:
		return ((set_size(animation, 3) ? torso().select(animation[3].A) : TORSO_PICK(animation, 3, 0)));
	case CWeapon::eHidden:
		return (no_object_animation(body_state));
	case CWeapon::eFire:
	case CWeapon::eFire2:
		{
			CAI_Stalker& stalker = object();
			stalker_movement_manager_smart_cover& movement = stalker.movement();
			if (standing())
				return (TORSO_PICK(animation, 1, 0));

			if (eMovementTypeWalk == movement.movement_type())
			{
				if ((body_state == eBodyStateStand) && (slot == 2) && need_look_back())
					return (TORSO_PICK(animation, 13 + m_looking_back - 1, 1/**1/**/));
				else
					return (TORSO_PICK(animation, 1, 0/**2/**/));
			}

			if ((body_state == eBodyStateStand) && (slot == 2) && need_look_back())
				return (TORSO_PICK(animation, 13 + m_looking_back - 1, 0));

			VERIFY(eMovementTypeRun == movement.movement_type());
			return (TORSO_PICK(animation, 1, 3));
		}
	}

	return (unknown_object_animation(slot, body_state));
}

MotionID CStalkerAnimationManager::missile_animation(u32 slot, const EBodyState& body_state)
{
	VERIFY(m_missile);

	//	if (body_state == eBodyStateCrouch)
	//		slot						= 0;

	const xr_vector<CAniVector>& animation = torso_sets(m_data_storage->m_part_animations.A, body_state, slot);
	//	const xr_vector<CAniVector>		&animation = m_data_storage->m_part_animations.A[eBodyStateStand].m_torso.A[slot].A;

	switch (m_missile->GetState())
	{
	case CMissile::eShowing:
		{
#ifdef DEBUG
			if ((set_size(animation, u32(0)) == 0)) {
				Msg					("! visual %s", object().cNameVisual().c_str());
			}
#endif // #ifdef DEBUG
			return ((set_size(animation, 0) ? torso().select(animation[0].A) : TORSO_PICK(animation, 0, 0)));
		}
	case CMissile::eHiding:
		{
#ifdef DEBUG
			if ((set_size(animation, u32(3)) == 0)) {
				Msg					("! visual %s", object().cNameVisual().c_str());
			}
#endif // #ifdef DEBUG
			return ((set_size(animation, 3) ? torso().select(animation[3].A) : TORSO_PICK(animation, 3, 0)));
		}
	case CMissile::eThrowStart:
		{
			//			Msg						("CMissile::eThrowStart");
#ifdef DEBUG
			if ((set_size(animation, u32(1)) == 0)) {
				Msg					("! visual %s", object().cNameVisual().c_str());
			}
#endif // #ifdef DEBUG
			return (TORSO_PICK(animation, 1, 0));
		}
	case CMissile::eReady:
		{
			//			Msg						("CMissile::eReady");
#ifdef DEBUG
			if (set_size(animation, u32(1)) < 2) {
				Msg					("! visual %s", object().cNameVisual().c_str());
			}
#endif // #ifdef DEBUG
			return (TORSO_PICK(animation, 1, 1));
		}
	case CMissile::eThrow:
		{
			//			Msg						("CMissile::eThrow");
#ifdef DEBUG
			if (set_size(animation, u32(1)) < 3) {
				Msg					("! visual %s", object().cNameVisual().c_str());
			}
#endif // #ifdef DEBUG
			return (TORSO_PICK(animation, 1, 2));
		}
	case CMissile::eThrowEnd:
		{
#ifdef DEBUG
			if ((set_size(animation, u32(6)) == 0)) {
				Msg					("! visual %s", object().cNameVisual().c_str());
			}
#endif // #ifdef DEBUG
			//			Msg						("CMissile::eThrowEnd");
			return (TORSO_PICK(animation, 6, 0));
		}
	case CMissile::eBore:
		{
#ifdef DEBUG
			if (set_size(animation, u32(1)) < 2) {
				Msg					("! visual %s", object().cNameVisual().c_str());
			}
#endif // #ifdef DEBUG
			return (TORSO_PICK(animation, 1, 1));
		}
	case CMissile::eHidden:
		{
#ifdef DEBUG
			if ((set_size(animation, u32(6)) == 0)) {
				Msg					("! visual %s", object().cNameVisual().c_str());
			}
#endif // #ifdef DEBUG
			return (TORSO_PICK(animation, 6, 0));
		}
	case CMissile::eIdle:
	default:
		{
			CAI_Stalker& stalker = object();
			stalker_movement_manager_smart_cover& movement = stalker.movement();
			if (standing())
			{
#ifdef DEBUG
				if ((set_size(animation, u32(6)) == 0)) {
					Msg				("! visual %s", object().cNameVisual().c_str());
				}
#endif // #ifdef DEBUG
				return (TORSO_PICK(animation, 6, 0));
			}

			if (eMovementTypeWalk == movement.movement_type())
			{
#ifdef DEBUG
				if (set_size(animation, u32(6)) < 3) {
					Msg				("! visual %s", object().cNameVisual().c_str());
				}
#endif // #ifdef DEBUG
				return (TORSO_PICK(animation, 6, 2));
			}

#ifdef DEBUG
			if (set_size(animation, u32(6)) < 4) {
				Msg					("! visual %s", object().cNameVisual().c_str());
			}
#endif // #ifdef DEBUG
			return (TORSO_PICK(animation, 6, 3));
		}
	}
}

MotionID CStalkerAnimationManager::assign_torso_animation()
{
	EBodyState body_state = this->body_state();

	if (!object().inventory().ActiveItem())
		return (no_object_animation(body_state));

	fill_object_info();

	if (m_weapon)
	{
		if (!strapped())
			return (weapon_animation(object_slot(), body_state));

		return (no_object_animation(body_state));
	}

	if (m_missile)
		return (missile_animation(object_slot(), body_state));

	return (unknown_object_animation(object_slot(), body_state));
}
