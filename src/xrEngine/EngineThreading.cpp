#include "stdafx.h"
#include "EngineThreading.h"
#include "CustomHUD.h"
#include "IGame_Persistent.h"
#include "IGame_Level.h"
#include "Rain.h"
#include "../../xrCDB/ISpatial.h"
#include "../../xrCDB/Frustum.h"
#include "Render.h"
#include "IRenderable.h"
#include "../../Include/xrRender/Kinematics.h"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <thread>

namespace xr_join_trace
{
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;

// Each named body runs at most once per frame. Only anonymous tasks share a slot.
static Time ends[other + 1], gc_start;
static Clock::duration gc_max_step{};
static std::atomic<Clock::rep> other_end{0};

void finish(task id)
{
	const auto end = Clock::now();
	if (id != other)
	{
		ends[id] = end;
		return;
	}

	const auto ticks = end.time_since_epoch().count();
	auto latest = other_end.load(std::memory_order_relaxed);
	while (latest < ticks && !other_end.compare_exchange_weak(latest, ticks, std::memory_order_relaxed))
	{}
}

static int gc_step()
{
	const auto start = Clock::now();
	const int result = Device.LuaGC();
	gc_max_step = std::max(gc_max_step, Clock::now() - start);
	return result;
}

static double ms(Clock::duration d)
{
	return std::chrono::duration<double, std::milli>(d).count();
}

void report(u32 frame, Time entry, Time exit)
{
	const auto elapsed = exit - entry;
	// Core.dwFrame advances once per engine frame even with a second viewport.
	static u32 last_frame = frame - 30;
	if (elapsed > std::chrono::milliseconds(2) && frame - last_frame >= 30)
	{
		last_frame = frame;
		ends[other] = Time(Clock::duration(other_end.load(std::memory_order_relaxed)));
		static constexpr const char* names[] = {"P", "V", "K", "G", "GC", "other"};
		const auto last = std::max_element(std::begin(ends), std::end(ends)) - ends;
		const auto offset = [entry](Time t) {
			return t == Time{} ? std::numeric_limits<double>::quiet_NaN() : ms(t - entry);
		};
		Msg("[XR_JOIN_TRACE] frame=%u join_ms=%.3f last=%s P_end=%.3f V_end=%.3f K_end=%.3f G_end=%.3f"
			" GC_start=%.3f GC_end=%.3f gc_calls=%d gc_max_step_ms=%.3f other_end=%.3f",
			frame, ms(elapsed), names[last], offset(ends[P]), offset(ends[V]), offset(ends[K]), offset(ends[G]),
			offset(gc_start), offset(ends[GC]), Device.LuaGCCount, ms(gc_max_step), offset(ends[other]));
	}

	// Reset after every join, including fast and rate-limited frames.
	std::fill(std::begin(ends), std::end(ends), Time{});
	other_end.store(0, std::memory_order_relaxed);
	gc_start = {};
	gc_max_step = {};
}
}

// XR_GC_NO_LATE=1: the parallel Lua GC checks, before every step, that rendering is still going and that the step
// is expected to end before rendering does (render start + recent render time); see GameThread.
namespace xr_gc_late
{
using Clock = std::chrono::steady_clock;

static const bool enabled = [] {
	const char* value = std::getenv("XR_GC_NO_LATE");
	return value && value[0] == '1' && !value[1]; // off for the release (not measured in-run), =1 turns it on
}();
static constexpr u32 starve_frames = 8, log_frames = 600;

static Clock::time_point render_start; // main thread, published to the GC task by the task launch
static std::atomic<Clock::rep> render_avg{0}; // main thread writes, GC task reads
// GC task only (one per frame, frames are separated by the join)
static Clock::duration recent_step{};
static u32 starved = 0, frames = 0, skipped = 0, cut = 0, forced = 0;

void render_end()
{
	if (!enabled)
		return;
	const auto took = (Clock::now() - render_start).count();
	const auto avg = render_avg.load(std::memory_order_relaxed);
	render_avg.store(avg ? avg + (took - avg) / 8 : took, std::memory_order_relaxed);
}

static bool may_step()
{
	if (!Device.isRendering)
		return false;
	const auto avg = render_avg.load(std::memory_order_relaxed);
	if (!avg) // no render time measured yet
		return true;
	return Clock::now() + recent_step <= render_start + Clock::duration(avg);
}
}

namespace
{
std::atomic<u32> g_game_frame_started{u32(-1)}, g_game_frame_done{u32(-1)};
}

void XRay::Engine::GameThreadStarting(u32 frame)
{
	if (xr_gc_late::enabled)
		xr_gc_late::render_start = xr_gc_late::Clock::now();
	g_game_frame_started.store(frame, std::memory_order_release);
}

void XRay::Engine::WaitGameThreadBody()
{
	// a machine where the game thread keeps missing the deadline would lose 100 ms on every aimed frame: after a
	// few timeouts the scope pass stops waiting (the once-per-frame guards may then see two frame numbers, as before
	// the wait existed)
	static std::atomic<u32> s_timeouts{0};
	if (s_timeouts.load(std::memory_order_relaxed) >= 3)
		return;
	const u32 frame = g_game_frame_started.load(std::memory_order_acquire);
	if (frame == u32(-1))
		return;
	if (g_game_frame_done.load(std::memory_order_acquire) == frame)
	{
#ifdef __linux__
		xr_cpu::follow_game_path();
#endif
		return;
	}
	PROF_EVENT("WaitGameThreadBody", PROF_CAT(Wait));
	XR_CPU_SCOPE(game_gate);
	// bounded: should the game thread ever wait for this thread, the frame goes on as before instead of hanging
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
	while (g_game_frame_done.load(std::memory_order_acquire) != frame)
	{
		if (std::chrono::steady_clock::now() > deadline)
		{
			const u32 timeouts = s_timeouts.fetch_add(1, std::memory_order_relaxed) + 1;
			Msg("! [SVP] the game thread took over 100 ms: the scope pass went on without it (%u times%s)", timeouts,
				timeouts >= 3 ? ", no longer waiting" : "");
			return;
		}
		std::this_thread::yield();
	}
#ifdef __linux__
	xr_cpu::follow_game_path();
#endif
}

BOOL mt_Scheduler = TRUE;
BOOL mt_SchedulerRT = FALSE;

namespace
{
// Stamps a task body into the perf hub's frame record while the hub reads it
struct task_stamp
{
	u64* span;

	task_stamp(u32 task) : span(Device.frame_record_on ? Device.frame_record.task[task] : nullptr)
	{
#ifdef __linux__
		static constexpr xr_cpu::task ids[] = {xr_cpu::P, xr_cpu::V, xr_cpu::K, xr_cpu::G};
		static_assert(CRenderDevice::FrameRecord::task_count == 4);
		xr_cpu::name_task(ids[task]);
#endif
		if (span)
			span[0] = CPU::QPC();
	}

	~task_stamp()
	{
		if (span)
			span[1] = CPU::QPC();
	}
};
}

void XRay::Engine::PreRenderThread()
{
	PROF_THREAD("Secondary Task 1");
	task_stamp stamp(CRenderDevice::FrameRecord::task_pre_render);

	if (g_pGamePersistent && g_pGamePersistent->pEnvironment && g_pGamePersistent->pEnvironment->eff_Rain)
	{
		PROF_EVENT("CEffect_Rain::UpdateItems", PROF_CAT(VFX));
		g_pGamePersistent->pEnvironment->eff_Rain->UpdateItems();
	}

	if (g_pGamePersistent && Device.ParticleWorkerCallback)
	{
		PROF_EVENT("Process Particles", PROF_CAT(VFX));
		Device.ParticleWorkerCallback();
	}
}

void XRay::Engine::PreRenderPostTransformsThread()
{
    PROF_THREAD("Secondary Task 1.1");
    task_stamp stamp(CRenderDevice::FrameRecord::task_parallel_render);
    {
        PROF_EVENT("seqParallelRender", PROF_CAT(Rendering));
        XR_CPU_SCOPE(parallel_render);
        for (auto& it : Device.seqParallelRender)
            it();
    }
}

struct SpatialSnapshot
{
	ISpatialShared ptr;
    IKinematics* pKin;
    float distSq;

    SpatialSnapshot(ISpatialShared _ptr, IKinematics* _pKin, float _distSq) : ptr(_ptr), pKin(_pKin), distSq(_distSq) {};
};
void XRay::Engine::CalculateBonesThread()
{
	PROF_THREAD("Secondary Task 3");
	task_stamp stamp(CRenderDevice::FrameRecord::task_bones);

	PROF_EVENT("CalculateBones", PROF_CAT(Animation));

	if (!g_SpatialSpace) return;
	if (Device.Paused()) return;
	if (!psDeviceFlags.test(rsDrawDynamic)) return;
	if (!g_pGameLevel || !g_pGameLevel->bReady) return;
	if (!g_pGameLevel->CurrentEntity()) return;

	static CFrustum ViewBase;
	ViewBase.CreateFromMatrix(Device.mFullTransform_saved, FRUSTUM_P_LRTB | FRUSTUM_P_FAR);

	static xr_vector<ISpatialShared> spatials = {};
    spatials.clear();
	g_SpatialSpace->q_sphere(
		spatials,
		ISpatial_DB::O_ORDERED,
		STYPE_RENDERABLE + STYPE_RENDERABLESHADOW + STYPE_PARTICLE + STYPE_LIGHTSOURCE,
		Device.vCameraPosition_saved,
		g_pGamePersistent->Environment().CurrentEnv->fog_distance
	);

	static xr_vector<SpatialSnapshot> spatialsSnapshot;
	spatialsSnapshot.clear();
	{
		for (ISpatialShared spatial : spatials)
		{
			if (!spatial)
				continue;

            float distSq = Device.vCameraPosition_saved.distance_to_sqr(spatial->spatial.sphere.P);
			if (!ViewBase.testSphere_dirty(spatial->spatial.sphere.P, spatial->spatial.sphere.R))
			{
				if (distSq > 62500.f)//250 m
					continue;
			}
				
			spatial->spatial_updatesector();

            if
            (
                (spatial->spatial.type & (STYPE_PARTICLE | STYPE_LIGHTSOURCE)) ||
                !(spatial->spatial.type & (STYPE_RENDERABLE | STYPE_RENDERABLESHADOW))
            )
                continue;

            auto renderable = spatial->dcast_Renderable();
            if (!(renderable && renderable->renderable.visual))
                continue;

            IKinematics* pKin = renderable->renderable.visual->dcast_PKinematics();
            if (!pKin)
                continue;

			spatialsSnapshot.emplace_back(spatial, pKin, distSq);
		}
	}

	static auto sortFunc = [](const SpatialSnapshot& _1, const SpatialSnapshot& _2) noexcept
	{
		return _1.distSq < _2.distSq;
	};
	std::sort(spatialsSnapshot.begin(), spatialsSnapshot.end(), sortFunc);

    for (const auto& snapshot : spatialsSnapshot)
        snapshot.pKin->CalculateBones(TRUE);
}

extern BOOL psLua_ParallelGC;
int psLua_ParallelGC_CallAmount = 25;
void XRay::Engine::GameThread()
{
	PROF_THREAD("Secondary Task 2")
	task_stamp stamp(CRenderDevice::FrameRecord::task_game);
	const u32 started_for = g_game_frame_started.load(std::memory_order_acquire);
		
	// we has granted permission to execute
	if (g_hud)
	{
		PROF_EVENT("g_hud OnFrameMT", PROF_CAT(UI));
		g_hud->OnFrameMT();
	}

	if (g_pGameLevel && g_pGameLevel->bReady)
	{
		PROF_EVENT("SoundEvent_Dispatch", PROF_CAT(Audio));
		g_pGameLevel->SoundEvent_Dispatch();
	}

	if (!Device.Paused())
	{
		if (mt_Scheduler)
		{
			PROF_EVENT("Sheduler Deferred", PROF_CAT(GameLogic));
            if (mt_SchedulerRT)
            {
                ::Engine.Sheduler.Update();
            }
            else
            {
                ::Engine.Sheduler.UpdateDeferred();
                ::Engine.Sheduler.UpdateFinalize();
            }
		}
	}

	{
		PROF_EVENT("seqParallel", PROF_CAT(GameLogic));
		XR_CPU_SCOPE(parallel);
		for (u32 pit = 0; pit < Device.seqParallel.size(); pit++)
			Device.seqParallel[pit]();
		Device.seqParallel.clear();
	}

	// Physics contact callbacks in seqFrameMT can enter Lua. Do before GC
	{
		PROF_EVENT("seqFrameMT", PROF_CAT(GameLogic));
		XR_CPU_SCOPE(frame_mt);
		Device.seqFrameMT.Process(rp_Frame);
	}

    // demonized: While Renderer prepares frame and GPU renders it, use time opportunity to repeatedly call Lua GC with small step value
    // Reduces stutters since less work will be done in main GC step or no work at all
    static auto LuaGC = [](auto step)
    {
#ifdef __linux__
        xr_cpu::name_task(xr_cpu::GC);
#endif
        PROF_EVENT("seqLuaGC", PROF_CAT(Script));
        if (xr_gc_late::enabled)
        {
            namespace L = xr_gc_late;
            // the slowest recent step fades by 1/8 per frame
            L::recent_step -= L::recent_step / 8;
            // starvation guard: after 8 frames without a step, one step runs regardless of the deadline
            const bool force = L::starved >= L::starve_frames;
            int steps = 0;
            while (steps == 0 || Device.LuaGCCount < psLua_ParallelGC_CallAmount)
            {
                if (!(force && steps == 0) && !L::may_step())
                {
                    if (steps)
                        L::cut++;
                    break;
                }
                PROF_EVENT("LuaGC step", PROF_CAT(Script));
                Device.LuaGCCount++;
                const auto start = L::Clock::now();
                const int result = step();
                L::recent_step = std::max(L::recent_step, L::Clock::now() - start);
                steps++;
                if (result == 1) // 1 informs that GC cycle is complete
                {
                    Device.LuaGCDone = true;
                    break;
                }
            }
            if (force)
                L::forced++;
            if (steps)
                L::starved = 0;
            else
            {
                L::starved++;
                L::skipped++;
            }
            if (++L::frames >= L::log_frames)
            {
                Msg("[XR_GC_NO_LATE] %u frames: skipped=%u cut=%u forced=%u recent_step_ms=%.3f render_avg_ms=%.3f",
                    L::frames, L::skipped, L::cut, L::forced,
                    std::chrono::duration<double, std::milli>(L::recent_step).count(),
                    std::chrono::duration<double, std::milli>(
                        L::Clock::duration(L::render_avg.load(std::memory_order_relaxed))).count());
                L::frames = L::skipped = L::cut = L::forced = 0;
            }
            return;
        }
        // Do at least once
        do
        {
            PROF_EVENT("LuaGC step", PROF_CAT(Script));
            Device.LuaGCCount++;
            if (step() == 1) // 1 informs that GC cycle is complete
            {
                Device.LuaGCDone = true;
                break;
            }

        } while (Device.isRendering && Device.LuaGCCount < psLua_ParallelGC_CallAmount);
    };
#ifdef __linux__
    xr_cpu::publish_game_path();
#endif
    g_game_frame_done.store(started_for, std::memory_order_release);
    if (psLua_ParallelGC && Device.LuaGC)
        Device.secondary_tasks.run<xr_join_trace::GC>(
            [] { LuaGC([] { return Device.LuaGC(); }); },
            [] {
                xr_join_trace::gc_start = xr_join_trace::Clock::now();
                LuaGC(xr_join_trace::gc_step);
            });
}
