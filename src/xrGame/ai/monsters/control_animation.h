#pragma once

#include "control_combase.h"
//#include "../../../Include/xrRender/KinematicsAnimated.h"
#include "../../../Include/xrRender/RenderVisual.h"
#include "../../../Include/xrRender/KinematicsAnimated.h"

struct SAnimationPart
{
	CBlend* blend;
	bool actual;
	u32 time_started;

	void init()
	{
		motion.invalidate();
		missing_name = shared_str();
		blend = 0;
		actual = true;
		time_started = 0;
	}

	void set_motion(MotionID const& m);
	void set_motion(IKinematicsAnimated* skeleton, LPCSTR name);
	MotionID const& get_motion() const { return motion; }
	LPCSTR missing_motion_name() const { return *missing_name; }

private:
	MotionID motion;
	shared_str missing_name;
};

struct SControlAnimationData : public ControlCom::IComData
{
	float _speed;
	IC void set_speed(float v)
	{
		_speed = v;
		VERIFY2(_abs(_speed)<1000, "SControlAnimationData::set_speed too big");
	};
	IC float get_speed() { return _speed; };
	SAnimationPart global;
	SAnimationPart legs;
	SAnimationPart torso;
};

struct SAnimationSignalEventData : public ControlCom::IEventData
{
	MotionID motion;
	float time_perc;
	u32 event_id;
	IC SAnimationSignalEventData(MotionID m, float perc, u32 id) : time_perc(perc), event_id(id), motion(m)
	{
	}
};


class CControlAnimation : public CControl_ComPure<SControlAnimationData>
{
	typedef CControl_ComPure<SControlAnimationData> inherited;

	IKinematicsAnimated* m_skeleton_animated = nullptr;

	// animation events
	struct SAnimationEvent
	{
		float time_perc;
		u32 event_id;
		bool handled;
	};

	DEFINE_VECTOR(SAnimationEvent, ANIMATION_EVENT_VEC, ANIMATION_EVENT_VEC_IT);
	DEFINE_MAP(MotionID, ANIMATION_EVENT_VEC, ANIMATION_EVENT_MAP, ANIMATION_EVENT_MAP_IT);
	ANIMATION_EVENT_MAP m_anim_events;

	bool m_freeze;
	float m_saved_global_speed;
	float m_saved_legs_speed;
	float m_saved_torso_speed;

public:

	bool m_global_animation_end;
	bool m_legs_animation_end;
	bool m_torso_animation_end;

public:
	virtual void reinit();
	virtual void update_frame();
	virtual void reset_data();

	void add_anim_event(MotionID, float, u32);

	CBlend* current_blend() { return m_data.global.blend; }

	void restart();

	void freeze();
	void unfreeze();

	// Services
	IC float motion_time(MotionID motion_id, IRenderVisual* visual);


private:
	void play();
	void play_part(SAnimationPart& part, PlayCallback callback);
	void report_missing_motion(MotionID id, LPCSTR name = nullptr);
	void skip_part(SAnimationPart& part);
	void check_events(SAnimationPart& part);
	void check_callbacks();

	void restart(SAnimationPart& part, PlayCallback callback);

public:
	enum EAnimationEventType
	{
		eAnimationHit = u32(0),
		eAnimationCustom
	};
};

// get motion time, when just MotionID available
IC float CControlAnimation::motion_time(MotionID motion_id, IRenderVisual* visual)
{
	IKinematicsAnimated* skeleton = visual ? smart_cast<IKinematicsAnimated*>(visual) : nullptr;
	CMotionDef* def = skeleton && motion_id.valid() ? skeleton->LL_GetMotionDef(motion_id) : nullptr;
	CMotion* motion = def ? skeleton->LL_GetRootMotion(motion_id) : nullptr;
	const float speed = def ? def->Speed() : 0.f;
	if (!motion || speed <= EPS)
	{
		report_missing_motion(motion_id);
		return 0.1f;
	}
	return motion->GetLength() / speed;
}
