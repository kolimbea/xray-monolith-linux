#include "pch_script.h"
#include <mutex>
#include "script_game_object.h"
#include "script_game_object_impl.h"
#include "UsableScriptObject.h"
#include "GameObject.h"
#include "object_factory.h"
#include "script_storage_space.h"
#include "script_engine.h"
#include "stalker_planner.h"
#include "ai/stalker/ai_stalker.h"
#include "searchlight.h"
#include "script_callback_ex.h"
#include "game_object_space.h"
#include "memory_manager.h"
#include "enemy_manager.h"
#include "movement_manager.h"
#include "patrol_path_manager.h"
#include "PHCommander.h"
#include "PHScriptCall.h"
#include "PHSimpleCalls.h"
#include "../xrPhysics/IPHWorld.h"
#include "doors_manager.h"

void CScriptGameObject::SetTipText(LPCSTR tip_text)
{
	CUsableScriptObject* l_tpUseableScriptObject = smart_cast<CUsableScriptObject*>(&object());
	if (!l_tpUseableScriptObject)
		ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
		                                "SetTipText. Reason: the object is not usable");
	else l_tpUseableScriptObject->set_tip_text(tip_text);
}

void CScriptGameObject::SetTipTextDefault()
{
	CUsableScriptObject* l_tpUseableScriptObject = smart_cast<CUsableScriptObject*>(&object());
	if (!l_tpUseableScriptObject)
		ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
		                                "SetTipTextDefault . Reason: the object is not usable");
	else l_tpUseableScriptObject->set_tip_text_default();
}

void CScriptGameObject::SetNonscriptUsable(bool nonscript_usable)
{
	CUsableScriptObject* l_tpUseableScriptObject = smart_cast<CUsableScriptObject*>(&object());
	if (!l_tpUseableScriptObject)
		ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
		                                "SetNonscriptUsable . Reason: the object is not usable");
	else l_tpUseableScriptObject->set_nonscript_usable(nonscript_usable);
}


Fvector CScriptGameObject::GetCurrentDirection()
{
	CProjector* obj = smart_cast<CProjector*>(&object());
	if (!obj)
	{
		ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
		                                "Script Object : cannot access class member GetCurrentDirection!");
		return Fvector().set(0.f, 0.f, 0.f);
	}
	return obj->GetCurrentDirection();
}

CScriptGameObject::CScriptGameObject(CGameObject* game_object) :
	m_game_object(game_object),
	m_door(0)
{
	R_ASSERT2(m_game_object, "Null actual object passed!");
}

CScriptGameObject::~CScriptGameObject()
{
	if (!m_door)
		return;

	unregister_door();
}

void CScriptGameObject::detach_from_game_object()
{
	unregister_door();
	if (m_game_object)
	{
		m_detached_name = m_game_object->cName();
		m_detached_section = m_game_object->cNameSect();
		// net_Destroy has already reset the object's own script clsid
		m_detached_clsid = object_factory().script_clsid(m_game_object->CLS_ID);
	}
	m_game_object = nullptr;
}

// Lua userdata keep raw pointers to these wrappers, so a wrapper freed with its game object left mods
// calling methods on freed memory. On Windows the freed block usually kept its old contents and the
// is_valid() check caught it; glibc writes its tcache key over m_game_object and the call crashed.
// Detached wrappers are freed only when the Lua state that could reference them is closed.
static xr_vector<CScriptGameObject*> g_detached_script_game_objects;
// objects can be destroyed off the main thread in MT builds
static std::mutex g_detached_script_game_objects_lock;

void script_game_object_detach(CScriptGameObject*& object)
{
	if (!object)
		return;
	object->detach_from_game_object();
	std::lock_guard<std::mutex> guard(g_detached_script_game_objects_lock);
	g_detached_script_game_objects.push_back(object);
	object = nullptr;
}

void script_game_objects_free_detached()
{
	std::lock_guard<std::mutex> guard(g_detached_script_game_objects_lock);
	for (CScriptGameObject*& object : g_detached_script_game_objects)
		xr_delete(object);
	g_detached_script_game_objects.clear();
}

CScriptGameObject* CScriptGameObject::Parent() const
{
	CGameObject* l_tpGameObject = smart_cast<CGameObject*>(object().H_Parent());
	if (l_tpGameObject)
		return (l_tpGameObject->lua_game_object());
	else
		return (0);
}

int CScriptGameObject::clsid() const
{
	if (!this) return -1;
	if (!m_game_object) return m_detached_clsid;
	return (object().clsid());
}

LPCSTR CScriptGameObject::Name() const
{
	if (!m_game_object) return *m_detached_name;
	return (*object().cName());
}

shared_str CScriptGameObject::cName() const
{
	if (!m_game_object) return m_detached_name;
	return (object().cName());
}

LPCSTR CScriptGameObject::Section() const
{
	if (!m_game_object) return *m_detached_section;
	return (*object().cNameSect());
}

void CScriptGameObject::Kill(CScriptGameObject* who,
                             bool bypass_actor_check /*AVO: added for actor before death callback*/)
{
	CEntity* l_tpEntity = smart_cast<CEntity*>(&object());
	if (!l_tpEntity)
	{
		ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError, "%s cannot access class member Kill!",
		                                *object().cName());
		return;
	}
	if (!l_tpEntity->AlreadyDie())
		l_tpEntity->KillEntity(who ? who->object().ID() : object().ID(), bypass_actor_check ? 1 : 0);
	else
		ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError, "attempt to kill dead object %s",
		                                *object().cName());
}

bool CScriptGameObject::Alive() const
{
	CEntity* entity = smart_cast<CEntity*>(&object());
	if (!entity)
	{
		ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
		                                make_string("CSciptEntity [%s]: cannot access class member Alive!", object().cNameSect().c_str()).c_str());
		return (false);
	}
	return (!!entity->g_Alive());
}

xrTime CScriptGameObject::GameDeathTime()
{
    CEntity* entity = smart_cast<CEntity*>(&object());
    if (!entity)
    {
        ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
            "CSciptEntity : cannot access class member GameDeathTime!");
        return xrTime(0);
    }

    return xrTime(entity->GetGameDeathTime());
}

ALife::ERelationType CScriptGameObject::GetRelationType(CScriptGameObject* who)
{
	CEntityAlive* l_tpEntityAlive1 = smart_cast<CEntityAlive*>(&object());
	if (!l_tpEntityAlive1)
	{
		ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
		                                "%s cannot access class member GetRelationType!", *object().cName());
		return ALife::eRelationTypeDummy;
	}

	CEntityAlive* l_tpEntityAlive2 = smart_cast<CEntityAlive*>(&who->object());
	if (!l_tpEntityAlive2)
	{
		ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
		                                "%s cannot apply GetRelationType method for non-alive object!",
		                                *who->object().cName());
		return ALife::eRelationTypeDummy;
	}

	return l_tpEntityAlive1->tfGetRelationType(l_tpEntityAlive2);
}

template <typename T>
IC T* CScriptGameObject::action_planner()
{
	CAI_Stalker* manager = smart_cast<CAI_Stalker*>(&object());
	if (!manager)
	{
		ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
		                                make_string("CAI_Stalker [%s]: cannot access class member action_planner!", object().cNameSect().c_str()).c_str());
		return (0);
	}
	return (&manager->brain());
}

CScriptActionPlanner* script_action_planner(CScriptGameObject* obj)
{
	return (obj->action_planner<CScriptActionPlanner>());
}

void CScriptGameObject::set_enemy_callback(const ::luabind::functor<bool>& functor)
{
	CCustomMonster* monster = smart_cast<CCustomMonster*>(&object());
	if (!monster)
	{
		ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
		                                make_string("CCustomMonster [%s]: cannot access class member set_enemy_callback!", object().cNameSect().c_str()).c_str());
		return;
	}
	monster->memory().enemy().useful_callback().set(functor);
}

void CScriptGameObject::set_enemy_callback(const ::luabind::functor<bool>& functor, const ::luabind::object& object)
{
	CCustomMonster* monster = smart_cast<CCustomMonster*>(&this->object());
	if (!monster)
	{
		ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
		                                make_string("CCustomMonster [%s]: cannot access class member set_enemy_callback!", this->object().cNameSect().c_str()).c_str());
		return;
	}
	monster->memory().enemy().useful_callback().set(functor, object);
}

void CScriptGameObject::set_enemy_callback()
{
	CCustomMonster* monster = smart_cast<CCustomMonster*>(&object());
	if (!monster)
	{
		ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
		                                make_string("CCustomMonster [%s]: cannot access class member set_enemy_callback!", object().cNameSect().c_str()).c_str());
		return;
	}
	monster->memory().enemy().useful_callback().clear();
}

void CScriptGameObject::SetCallback(GameObject::ECallbackType type, const ::luabind::functor<void>& functor)
{
	object().callback(type).set(functor);
}

void CScriptGameObject::SetCallback(GameObject::ECallbackType type, const ::luabind::functor<void>& functor,
                                    const ::luabind::object& object)
{
	this->object().callback(type).set(functor, object);
}

void CScriptGameObject::SetCallback(GameObject::ECallbackType type)
{
	object().callback(type).clear();
}

void CScriptGameObject::set_fastcall(const ::luabind::functor<bool>& functor, const ::luabind::object& object)
{
	CPHScriptGameObjectCondition* c = xr_new<CPHScriptGameObjectCondition>(object, functor, m_game_object);
	CPHDummiAction* a = xr_new<CPHDummiAction>();
	CPHSriptReqGObjComparer cmpr(m_game_object);
	Level().ph_commander_scripts().remove_calls(&cmpr);
	Level().ph_commander_scripts().add_call(c, a);
}

void CScriptGameObject::set_const_force(const Fvector& dir, float value, u32 time_interval)
{
	CPhysicsShell* shell = object().cast_physics_shell_holder()->PPhysicsShell();
	//if( !shell->isEnabled() )
	//	shell->set_LinearVel( Fvector().set(0,0,0) );
	if (!physics_world())
	{
		ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
		                                "set_const_force : ph_world do not exist!");
		return;
	}
	if (!shell)
	{
		ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError,
		                                "set_const_force : object %s has no physics shell!", *object().cName());
		return;
	}
	//#ifdef DEBUG
	//	Msg( "const force added: force: %f,  time: %d ,dir(%f,%f,%f)", value, time_interval, dir.x, dir.y, dir.z );
	//#endif
	Fvector force;
	force.set(dir);
	force.mul(value);
	CPHConstForceAction* a = xr_new<CPHConstForceAction>(shell, force);
	CPHExpireOnStepCondition* cn = xr_new<CPHExpireOnStepCondition>();
	cn->set_time_interval(time_interval);
	//ph_world->AddCall(cn,a);
	Level().ph_commander_physics_worldstep().add_call(cn, a);
}
