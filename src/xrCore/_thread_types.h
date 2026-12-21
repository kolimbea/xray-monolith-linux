#pragma once

#ifdef __linux__
// PPL (Concurrency Runtime) is MSVC-only; oneTBB provides the same primitives.
#include <oneapi/tbb/task_group.h>
#include <oneapi/tbb/concurrent_unordered_map.h>
#include <oneapi/tbb/concurrent_vector.h>
#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/parallel_for_each.h>
#include <oneapi/tbb/parallel_sort.h>
namespace concurrency
{
using tbb::task_group;
using tbb::concurrent_unordered_map;
using tbb::concurrent_vector;
using tbb::parallel_for_each;
using tbb::parallel_sort;
template <typename I, typename F> inline void parallel_for(I b, I e, F f) { tbb::parallel_for(b, e, f); }
}
#else
#include <ppl.h>
#include <concurrent_unordered_map.h>
#include <concurrent_vector.h>
#endif
#include <atomic>
#include <functional>
#include <algorithm>
#include <iterator>
#include <type_traits>

// Atomic types
using xr_atomic_u32 = std::atomic_uint32_t;
using xr_atomic_s32 = std::atomic_int;
using xr_atomic_bool = std::atomic_bool;

#ifdef __linux__
#include "xr_overlay_stats.h"
#include "profiler.h"
#include <string_view>

// In the native build the null backend erases these sites. Select only
// the relevant events at compile time. Leave Optick's own macros intact.
#if XRCORE_PROFILER == PROFILER_NONE
namespace xr_cpu
{
consteval zone classify(std::string_view event, std::string_view function)
{
	auto has = [event](std::string_view text) { return event.find(text) != std::string_view::npos; };
	if (function == "UpdateRT") return scheduler_rt;
	if (function == "UpdateDeferred") return scheduler_normal;
	if (has("SingleUpdate")) return single_update;
	if (function == "q_box" || has("ISpatial_DB::q_")) return spatial;
	if (has("Animation")) return animation;
	if (has("ALife/") || has("A-Life Update")) return alife;
	if (has("feel_vision") || has("Exec_Visibility") || has("visuals/") || has("/vision") ||
		has("vision_client::") || has("feel_sound") || has("/feel_touch")) return perception;
	if (has("Physics")) return physics;
	if (has("Particles Wait")) return particle_wait;
	if (has("Particle")) return particles;
	if (has("details") || has("CDetailManager")) return details;
	if (has("DeferredUpload")) return deferred_upload;
	return unclassified;
}
template<zone Z> struct event_scope : scope { event_scope() : scope(Z) {} };
template<> struct event_scope<unclassified> {};
}
#define XR_CPU_NAME_(a,b) a##b
#define XR_CPU_NAME(a,b) XR_CPU_NAME_(a,b)
#undef PROF_EVENT
#undef START_PROFILE
#define XR_CPU_EVENT(text) [[maybe_unused]] ::xr_cpu::event_scope<::xr_cpu::classify(text, __func__)> XR_CPU_NAME(cpu_event_,__COUNTER__);
#define PROF_EVENT(...) XR_CPU_EVENT(#__VA_ARGS__)
#define START_PROFILE(...) { XR_CPU_EVENT(#__VA_ARGS__)
#endif

namespace xr_cpu
{
template<class F> inline void invoke(ticket t, const F& f)
{
	if (!t.generation && !current)
		return f();
	worker run(t);
	f();
}
}
#endif

// Tasks Redefinition
#if defined(XRCORE_PROFILER) && defined(PROFILER_OPTICK) && XRCORE_PROFILER == PROFILER_OPTICK
#include "profiler.h"
#define XR_PROFILER_WORKERS
#endif

namespace xr_join_trace
{
enum task { P, V, K, G, GC, other };
extern const void* const group;
void finish(task id);
}

class xr_task_group : public concurrency::task_group
{
public:
	// Untagged secondary work (e.g. vision updates) can outlast the named tasks.
	template <xr_join_trace::task Id = xr_join_trace::other, typename Function>
	void run(const Function& func)
	{
		run<Id>(func, func);
	}

	// Select the instrumented body at submission so GC needs no per-step checks.
	template <xr_join_trace::task Id, typename Function, typename Traced>
	void run(const Function& func, const Traced& traced)
	{
		if (this == xr_join_trace::group)
			submit([traced]() { traced(); xr_join_trace::finish(Id); });
		else
			submit(func);
	}

#if defined(__linux__) && !defined(XR_PROFILER_WORKERS)
	auto wait()
	{
		if (!xr_cpu::current || this == xr_cpu::secondary)
			return concurrency::task_group::wait();
		xr_cpu::scope wait(xr_cpu::group_wait);
		return concurrency::task_group::wait();
	}
#endif
#ifdef __linux__
	// oneTBB's ~task_group is noexcept(false) (PPL's is not), which makes every class holding one
	// potentially-throwing to destroy and breaks overrides of noexcept virtual destructors (DLL_Pure).
	// Waits for the tasks first, as PPL's destructor does.
	~xr_task_group() noexcept
	{
		try { wait(); }
		catch (...) {}
	}
#endif

private:
	template <typename Function>
	void submit(const Function& func)
	{
#if defined(__linux__) && !defined(XR_PROFILER_WORKERS)
		auto t = xr_cpu::fork_task(this);
		concurrency::task_group::run([func, t]() { xr_cpu::invoke(t, func); });
#elif defined(XR_PROFILER_WORKERS)
		concurrency::task_group::run([func]() { ::xrProfiler::RegisterWorker(); func(); });
#else
		concurrency::task_group::run(func);
#endif
	}
};

template <typename T, typename U>
using xr_concurrent_unordered_map = concurrency::concurrent_unordered_map<T, U>;

template <typename T, typename allocator = xalloc<T>>
using xr_concurrent_vector = concurrency::concurrent_vector<T, allocator>;

template<typename BlockRangeType, typename Body>
inline void xr_parallel_for(BlockRangeType Begin, BlockRangeType End, Body Functor)
{
#ifdef XR_PROFILER_WORKERS
	concurrency::parallel_for(Begin, End, [&Functor](BlockRangeType i) { ::xrProfiler::RegisterWorker(); Functor(i); });
#elif defined(__linux__)
	if (auto t = xr_cpu::fork_task(nullptr); t.generation)
		concurrency::parallel_for(Begin, End, [&Functor, t](BlockRangeType i) { xr_cpu::invoke(t, [&] { Functor(i); }); });
	else
		concurrency::parallel_for(Begin, End, Functor);
#else
	concurrency::parallel_for(Begin, End, Functor);
#endif
}

template<typename Index, typename Body>
inline void xr_parallel_foreach(Index Begin, Index End, Body Functor)
{
#ifdef XR_PROFILER_WORKERS
	concurrency::parallel_for_each(Begin, End, [&Functor](auto&& v) { ::xrProfiler::RegisterWorker(); Functor(v); });
#elif defined(__linux__)
	if (auto t = xr_cpu::fork_task(nullptr); t.generation)
	{
		// DeferredUpload runs each texture Load in this synchronous loop.
		// Carry the event across the task boundary, including inline help.
		t.deferred_texture = xr_cpu::current->active == xr_cpu::deferred_upload;
		concurrency::parallel_for_each(Begin, End, [&Functor, t](auto&& i) { xr_cpu::invoke(t, [&] { Functor(i); }); });
	}
	else
		concurrency::parallel_for_each(Begin, End, Functor);
#else
	concurrency::parallel_for_each(Begin, End, Functor);
#endif
}
// Helper to deduce the value type for the default predicate
template <typename RandomIt>
using IterValueT = typename std::iterator_traits<RandomIt>::value_type;

// Helper to check if an iterator is Random Access
template <typename It>
using IsRandomAccess = std::is_base_of<
    std::random_access_iterator_tag,
    typename std::iterator_traits<It>::iterator_category
>;

// PPL behaviour - fallback to std::sort if chunk size < 2048 and cores < 2
template<typename RandomIt, typename P = std::less<IterValueT<RandomIt>>>
IC void xr_parallel_sort(RandomIt first, RandomIt last, P pred = {})
{
#ifdef XR_PROFILER_WORKERS
    concurrency::parallel_sort(first, last, [pred](const IterValueT<RandomIt>& a, const IterValueT<RandomIt>& b) { ::xrProfiler::RegisterWorker(); return pred(a, b); });
#elif defined(__linux__)
    // Reading the CPU clock for each comparison would dominate this sort.
    // Register the worker once and use its whole-frame scheduled CPU.
    if (auto t = xr_cpu::fork_task(nullptr); t.generation)
        concurrency::parallel_sort(first, last, [pred, t](const auto& a, const auto& b) {
            if (!xr_cpu::current) xr_cpu::register_worker(t.generation);
            return pred(a, b);
        });
    else
        concurrency::parallel_sort(first, last, pred);
#else
    concurrency::parallel_sort(first, last, pred);
#endif
}
