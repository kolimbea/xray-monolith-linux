#pragma once
#include <cstdint>

// Test the value, not definedness: vkObjects.h defines XR_OPT_STATS as 0 when it is not set, so an #ifdef here
// would give vkDXGI.cpp a different xr_overlay_stats layout from xrCore/xrEngine/xrGame (ODR violation).
// Undefined and 0 must mean the same thing in every translation unit that includes this header.
#if defined(XR_OPT_STATS) && XR_OPT_STATS
struct xr_lua_gc_stats
{
	struct totals
	{
		uint64_t frames = 0, steps = 0, cycles = 0;
		uint64_t elapsed_ns = 0, max_step_ns = 0;
	};

	// script_gc runs inline or in seqParallel, both before GameThread queues the GC loop.
	// Only that serial sequence writes pending. Elapsed time can overlap rendering.
	void record_step(uint64_t ns, bool cycle_complete)
	{
		++pending.steps;
		pending.cycles += cycle_complete;
		pending.elapsed_ns += ns;
		if (ns > pending.max_step_ns)
			pending.max_step_ns = ns;
	}

	// Main thread after secondary_tasks.wait(), including zero-step and unpresented frames.
	void finish_frame()
	{
		++completed.frames;
		completed.steps += pending.steps;
		completed.cycles += pending.cycles;
		completed.elapsed_ns += pending.elapsed_ns;
		if (pending.max_step_ns > completed.max_step_ns)
			completed.max_step_ns = pending.max_step_ns;
		pending = {};
	}

	// Main-thread Present precedes the join. Drain only previously completed frames.
	totals take_completed()
	{
		const totals result = completed;
		completed = {};
		return result;
	}

private:
	totals pending, completed;
};
#endif

// On-screen performance overlay (console r_overlay): the renderer and the game fill it, xrEngine draws it.
// Kept free of xrCore types so the Vulkan layer can include it without the rest of xrCore.
struct xr_overlay_stats
{
	float frame_ms = 0, p99_ms = 0, gpu_ms = 0;
	uint32_t vram_used_mb = 0, vram_budget_mb = 0, lua_mb = 0;
	uint32_t ab_b = 0; // XR_VK_AB variant of the current statistics window (renderer experiments)
#if defined(XR_OPT_STATS) && XR_OPT_STATS
	xr_lua_gc_stats lua_gc;
#endif
};

#ifdef __linux__
#include <ctime>
#include <atomic>

// Linux engine build. The frame thread owns publication. A worker records into
// its own stack and hands off a finished execution, never a live TLS pointer.
namespace xr_cpu
{
enum task { main_thread, P, V, K, G, GC, other, task_count };
enum zone
{
	unclassified, before_render, frame, render, parallel_render, parallel, frame_mt,
	scheduler_rt, scheduler_normal, single_update,
	spatial, animation, alife, perception, physics, particles, details, deferred_upload, upload_record,
	// inside seqRender (r4_R_render.cpp): the scene of the main view and, with the pip_ prefix, of the scope view.
	// Work zones must stay before join: device.cpp treats join and everything after it as waits.
	r_scene, r_vis, r_gbuffer, r_sun, r_lights, r_combine, r_pip,
	r_pip_scene, r_pip_vis, r_pip_gbuffer, r_pip_sun, r_pip_lights, r_pip_combine,
	join, game_gate, limiter, group_wait, particle_wait, acquire, present, latency, zone_count
};
inline constexpr const char* names[] = {
	"other", "beforeRender", "seqFrame", "seqRender", "seqParallelRender", "seqParallel", "seqFrameMT",
	"UpdateRT", "UpdateDeferred", "SingleUpdate", "spatial", "animation", "ALife", "perception",
	"physics", "particles", "details", "DeferredUpload", "uploadRecord",
	"rScene", "rVisibility", "rGbuffer", "rSun", "rLights", "rCombine", "rPip",
	"rPipScene", "rPipVisibility", "rPipGbuffer", "rPipSun", "rPipLights", "rPipCombine", "join", "WaitGameThreadBody",
	"limiter", "groupWait", "particleWait", "acquire", "present", "lowLatency"
};
static_assert(sizeof(names) / sizeof(*names) == zone_count);
inline constexpr const char* tasks[] = {"main", "P", "V", "K", "G", "GC", "otherTBB"};

struct cost
{
	uint64_t busy, wait, wait_cpu;
	void add(const cost& v) { busy += v.busy; wait += v.wait; wait_cpu += v.wait_cpu; }
};
struct stamp { uint64_t wall, cpu; };
inline uint64_t ns(clockid_t id)
{
	timespec t;
	return clock_gettime(id, &t) == 0 ? uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec : 0;
}
inline stamp now() { return {ns(CLOCK_MONOTONIC), ns(CLOCK_THREAD_CPUTIME_ID)}; }

// prefix is the longest instrumented CPU chain up to this fork. Only
// secondary_tasks is known to be joined by on_idle. Do not extend the
// frame critical path with unrelated asynchronous uploads/prefetches.
struct ticket
{
	uint64_t generation, prefix;
	bool joined;
	bool deferred_texture = false;
};
struct execution
{
	ticket origin;
	stamp start, last;
	task logical;
	zone active;
	cost total;
	uint64_t path;
	uint64_t cpu[zone_count], wall[zone_count];
	unsigned calls[zone_count];
	bool invalid;

	// Charge the preceding interval only to its innermost category. A spin
	// consumes CPU too, but belongs to wait_cpu, never to useful work.
	void split(stamp t)
	{
		if (!last.cpu || t.cpu < last.cpu || !last.wall || t.wall < last.wall)
			invalid = true;
		else
		{
			const auto c = t.cpu - last.cpu, w = t.wall - last.wall;
			cpu[active] += c;
			wall[active] += w;
			if (active >= join)
			{
				total.wait_cpu += c;
				total.wait += w;
			}
			else
			{
				total.busy += c;
				path += c;
			}
		}
		last = t;
	}
};
inline thread_local execution* current = nullptr;
inline int mode = 0; // 0 off, 1 detailed, 2 reference clocks only. Latched by on_idle.
inline std::atomic<const void*> secondary{nullptr};
inline ticket fork_task(const void* group)
{
	if (!current)
		return {};
	current->split(now());
	return {current->origin.generation, current->path, group == secondary};
}

struct scope
{
	execution* e;
	zone saved;
	explicit scope(zone z) : e(current)
	{
		if (e)
		{
			e->split(now());
			saved = e->active;
			e->active = z;
			++e->calls[z];
		}
	}
	~scope()
	{
		if (e)
		{
			e->split(now());
			e->active = saved;
		}
	}
};

// Definitions live in xrEngine. No engine dependency for the Vulkan layer.
struct worker
{
	execution data;
	execution* parent;
	explicit worker(ticket);
	~worker();
};
void name_task(task id);
void publish_game_path();
void follow_game_path();
void register_worker(uint64_t frame_id);
struct summary
{
	unsigned frames, shown, queued, missed, invalid, workers;
	double critical_ms, main_ms, worker_ms, worker_wait_ms, slot_ms, latency_ms, join_ms, overlap_ms;
	double task_ms[task_count];
};
struct presentation
{
	unsigned shown, queued;
	double slot_ms, gpu_ms;
	unsigned gpu_samples;
	double queue_idle_ms, device_idle_ms;
	bool active, window_end, idle_available;
};
inline thread_local presentation vk{}; // main-thread Present only
inline summary completed{};
}
#define XR_CPU_SCOPE(z) ::xr_cpu::scope cpu_scope(::xr_cpu::z)
#else
#define XR_CPU_SCOPE(z)
#endif
