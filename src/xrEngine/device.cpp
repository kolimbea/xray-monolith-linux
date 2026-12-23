#include "stdafx.h"
#include <atomic>
#ifdef XR_DX12_BRIDGE
#include "../Layers/xrRenderPC_R4/Dlss/FrameGeneration.h"

// DirectX 12 Agility SDK 1.619.6 (bin\D3D12\D3D12Core.dll): Shader Model 6.6 for
// FSR 4 on Windows 10. If the OS runtime is newer or the folder is missing, the
// system D3D12 runtime is used instead. Must be exported from the executable.
extern "C"
{
__declspec(dllexport) extern const UINT D3D12SDKVersion = 619;
__declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\";
}
#endif
#include "../xrCDB/Frustum.h"
#include "XR_IOConsole.h"
#include "xr_input.h"
#include "../xrCore/profiler.h"

#pragma warning(disable:4995)
// mmsystem.h
#define MMNOSOUND
#define MMNOMIDI
#define MMNOAUX
#define MMNOMIXER
#define MMNOJOY
#include <mmsystem.h>
// d3dx9.h
#ifdef __linux__
#include "../Common/linux/matrix_inverse.h"
#else
#include <d3dx9.h>
#endif
#pragma warning(default:4995)

#include "x_ray.h"
#include "discord/discord.h"
#ifdef __linux__
#include <SDL3/SDL.h>
#endif
#include "Render.h"
#include "renderdoc_integration.h"
#include <chrono>
#include <cstdlib>

// must be defined before include of FS_impl.h
#define INCLUDE_FROM_ENGINE
#include "../xrCore/FS_impl.h"

#ifdef INGAME_EDITOR
# include "../include/editor/ide.hpp"
# include "engine_impl.hpp"
#endif // #ifdef INGAME_EDITOR

#include "xrSASH.h"
#include "IGame_Persistent.h"
#include "shader_bus.h"

#include "CustomHUD.h"
#include "EngineThreading.h"
#include "IGame_Level.h"

#include "Rain.h"

#pragma comment( lib, "d3dx9.lib" )

#ifdef __linux__
#include <sys/resource.h>
#include <unistd.h>
#include <map>
#include <mutex>
#include <vector>

namespace xr_cpu
{
struct thread_sample
{
	cost timed{};
	uint64_t scheduled = 0;
	unsigned runs = 0;
};
struct interval { uint64_t begin, end; };
struct sample
{
	unsigned id = 0, shown = 0, queued = 0, errors = 0;
	uint64_t duration = 0, critical = 0, overlap = 0, assist = 0, rusage = 0;
	cost logical[task_count]{};
	interval span[task_count]{};
	uint64_t cpu[zone_count]{}, wall[zone_count]{}, main_cpu[zone_count]{};
	unsigned main_calls[zone_count]{};
	unsigned calls[zone_count]{}, runs[task_count]{};
	std::map<int, thread_sample> threads;
	double slot = 0, gpu = 0, queue_idle = 0, device_idle = 0;
	bool idle_available = false;
	unsigned gpu_samples = 0;
};

// One entry per physical thread, including workers used only by parallel_sort.
// Store the kernel clock id, never dereference a pthread handle after exit.
struct registration { clockid_t clock; uint64_t start; };
static std::map<int, registration> clocks;
static std::mutex handoff;
static sample pending;
static uint64_t generation, serial;
static int primary;
static std::atomic<uint64_t> game_path;
static int tid() { static thread_local int id = gettid(); return id; }

void register_worker(uint64_t frame_id)
{
	static thread_local uint64_t seen;
	if (seen == frame_id) return;
	seen = frame_id;
	clockid_t clock;
	if (pthread_getcpuclockid(pthread_self(), &clock) != 0) return;
	const auto start = ns(clock);
	std::lock_guard guard(handoff);
	if (generation == frame_id && tid() != primary)
		clocks.try_emplace(tid(), registration{clock, start});
}

static void submit(const execution& e)
{
	std::lock_guard guard(handoff);
	// A texture/prefetch task can outlive the secondary group. Its result
	// must never leak into a later frame or touch a published sample.
	if (generation != e.origin.generation) return;
	pending.errors += e.invalid;
	auto& th = pending.threads[tid()];
	th.timed.add(e.total);
	++th.runs;
	pending.logical[e.logical].add(e.total);
	++pending.runs[e.logical];
	if (e.logical != other)
		pending.span[e.logical] = {e.start.wall, e.last.wall};
	if (e.origin.joined)
		pending.critical = std::max(pending.critical, e.path);
	for (int i = 0; i < zone_count; ++i)
	{
		pending.cpu[i] += e.cpu[i];
		if (e.logical == main_thread)
		{
			pending.main_cpu[i] += e.cpu[i];
			pending.main_calls[i] += e.calls[i];
		}
		pending.wall[i] += e.wall[i];
		pending.calls[i] += e.calls[i];
	}
}

worker::worker(ticket t) : parent(current)
{
	if (parent) parent->split(now());
	current = nullptr;
	if (!t.generation) return;
	register_worker(t.generation);
	data = {};
	data.origin = t;
	data.logical = other;
	if (t.deferred_texture)
	{
		data.active = deferred_upload;
		++data.calls[deferred_upload];
	}
	data.start = data.last = now();
	data.path = t.prefix;
	// Work executed by a waiting caller is serial with what it already did.
	if (parent && parent->origin.generation == t.generation)
		data.path = std::max(data.path, parent->path);
	current = &data;
}

worker::~worker()
{
	if (current)
	{
		data.split(now());
		if (parent && parent->origin.generation == data.origin.generation)
		{
			parent->path = data.path;
			if (parent->active == join)
				pending.assist += data.last.wall - data.start.wall; // main only
		}
		submit(data);
	}
	current = parent;
	if (parent) parent->last = now();
}

void name_task(task id)
{
	if (current) current->logical = id;
}
void publish_game_path()
{
	if (!current) return;
	current->split(now());
	game_path.store(current->path, std::memory_order_release);
}
void follow_game_path()
{
	if (current)
	{
		current->split(now());
		current->path = std::max(current->path, game_path.load(std::memory_order_acquire));
	}
}

static uint64_t usage()
{
	rusage r{};
	if (getrusage(RUSAGE_THREAD, &r)) return 0;
	return (uint64_t(r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1000000 +
		r.ru_utime.tv_usec + r.ru_stime.tv_usec) * 1000;
}

// Wall overlap of at least two named secondary bodies. A triple overlap
// counts once. Main includes the join and is deliberately not in this sweep.
static uint64_t overlap(const sample& s)
{
	std::pair<uint64_t, int> edges[2 * (other - P)];
	int n = 0, running = 0;
	for (int i = P; i < other; ++i)
	{
		const auto& span = s.span[i];
		edges[n++] = {span.begin, 1};
		edges[n++] = {span.end, -1};
	}
	std::sort(edges, edges + n);
	uint64_t result = 0;
	for (int i = 0; i < n; ++i)
	{
		if (running >= 2) result += edges[i].first - edges[i-1].first;
		running += edges[i].second;
	}
	return result;
}

static constexpr double ms = 1e-6;
static summary window;
static std::vector<sample> batch;
static int previous_mode;

// Nearest-rank percentiles across valid engine frames, including a zero
// when a task was absent. calls counts occurrences, n counts engine frames.
static void report(int capture)
{
	const auto n = batch.size();
	unsigned shown = 0, queued = 0, invalid = 0, gpu_samples = 0, idle_samples = 0;
	double gpu = 0;
	std::map<int, unsigned> tids;
	for (const auto& s : batch)
	{
		shown += s.shown;
		queued += s.queued;
		invalid += s.errors != 0;
		gpu += s.gpu;
		gpu_samples += s.gpu_samples;
		idle_samples += s.idle_available;
		for (auto& [id, t] : s.threads) tids[id] += t.runs;
	}
	Msg("* cpu stats mode=%d engine=%u..%u n=%zu presented=%u queued=%u unpresented=%zu invalid=%u gpu_received=%u gpu_total_ms=%.3f",
		capture, batch.front().id, batch.back().id, n, shown, queued, n-shown-queued, invalid, gpu_samples, gpu);
	std::vector<double> sorted;
	sorted.reserve(n);
	auto distribution = [&](const char* name, auto value, unsigned count, const char* group = "frame", bool idle = false)
	{
		sorted.clear();
		double sum = 0;
		for (auto& s : batch)
		{
			if (s.errors || (idle && !s.idle_available)) continue;
			const double v = value(s) * ms;
			sorted.push_back(v);
			sum += v;
		}
		if (sorted.empty()) return;
		std::sort(sorted.begin(), sorted.end());
		auto p = [&](unsigned q) { return sorted[(q * sorted.size() - 1) / 100]; };
		Msg("* cpu %s %s ms n=%zu calls=%u mean=%.4f median=%.4f p95=%.4f p99=%.4f",
			group, name, sorted.size(), count, sum / sorted.size(), p(50), p(95), p(99));
	};
	distribution("wall", [](auto& s){ return s.duration; }, n);
	distribution("main_rusage", [](auto& s){ return s.rusage; }, n);
	distribution("slot", [](auto& s){ return s.slot * 1e6; }, n);
	if (idle_samples)
	{
		distribution("queue_idle", [](auto& s){ return s.queue_idle * 1e6; }, idle_samples, "receipt", true);
		distribution("device_idle", [](auto& s){ return s.device_idle * 1e6; }, idle_samples, "receipt", true);
	}
	if (capture != 1)
	{
		distribution("main_clock", [](auto& s){ return s.logical[main_thread].busy; }, n);
		return;
	}
	distribution("critical", [](auto& s){ return s.critical; }, n);
	distribution("outside_ranked_scopes", [](auto& s){ return s.cpu[unclassified]; }, n);
	distribution("overlap", [](auto& s){ return s.overlap; }, n);
	distribution("join_help", [](auto& s){ return s.assist; }, n);
	auto costs = [&](const char* label, auto get, unsigned runs)
	{
		distribution("busy", [&](auto& s){ return get(s).busy; }, runs, label);
		distribution("wait_wall", [&](auto& s){ return get(s).wait; }, runs, label);
		distribution("wait_cpu", [&](auto& s){ return get(s).wait_cpu; }, runs, label);
	};
	for (int i = 0; i < task_count; ++i)
	{
		unsigned runs = 0;
		for (auto& s : batch) runs += s.runs[i];
		costs(tasks[i], [i](auto& s){ return s.logical[i]; }, runs);
	}
	for (auto [id, runs] : tids)
	{
		char label[48];
		snprintf(label, sizeof(label), "%s_tid%d", id == primary ? "main" : "TBB", id);
		auto get = [&](auto& s)
		{
			auto it = s.threads.find(id);
			return it == s.threads.end() ? thread_sample{} : it->second;
		};
		costs(label, [&](auto& s){ return get(s).timed; }, runs);
		distribution("scheduled_cpu", [&](auto& s){ return get(s).scheduled; }, runs, label);
	}
	// Rank exclusive CPU, not inclusive event durations. Traversal overhead
	// and nested subsystem work are separate entries in the same ranking.
	uint64_t total[zone_count]{}, main_total[zone_count]{};
	unsigned calls[zone_count]{}, main_calls[zone_count]{};
	std::vector<int> rank;
	// Six explicit scopes, then the scheduler's UpdateRT/UpdateDeferred
	// and CObjectList's SingleUpdate loop from the profiler backend.
	static_assert(single_update - before_render + 1 == 9);
	unsigned traversals = 0, missing = 0;
	for (int i = before_render; i < zone_count; ++i)
	{
		unsigned frames = 0, missed = 0;
		for (auto& s : batch)
		{
			if (s.errors) continue;
			total[i] += s.cpu[i];
			main_total[i] += s.main_cpu[i];
			calls[i] += s.calls[i];
			main_calls[i] += s.main_calls[i];
			frames += s.calls[i] != 0;
			// A frame can skip rendering. Scheduler and object updates are
			// conditional too, so report their coverage without assuming a rate.
			const bool required = i == before_render || i == frame || i == parallel_render ||
				i == parallel || i == frame_mt || (i == render && (s.shown || s.queued));
			if (required && !s.calls[i]) ++missed;
		}
		if (i < join)
		{
			const bool traversal = i <= single_update;
			if (traversal && calls[i]) ++traversals;
			missing += missed;
			Msg("* cpu coverage %s %s calls=%u main_calls=%u frames=%u/%zu required_misses=%u%s",
				traversal ? "traversal" : "category", names[i], calls[i], main_calls[i],
				frames, n-invalid, missed, calls[i] ? "" : " UNOBSERVED");
		}
		if (!calls[i])
		{
			if (i >= join) Msg("* cpu %s no samples", names[i]);
			continue;
		}
		if (i < join) rank.push_back(i);
		else
		{
			distribution("wall", [i](auto& s){ return s.wall[i]; }, calls[i], names[i]);
			distribution("cpu", [i](auto& s){ return s.cpu[i]; }, calls[i], names[i]);
		}
	}
	Msg("* cpu coverage traversals=%u/9 required_misses=%u | DeferredUpload counts dispatch and texture callbacks"
		" | uploadRecord=%s", traversals, missing, calls[upload_record] ? "observed" : "unmeasured");
	std::stable_sort(rank.begin(), rank.end(), [&](int a, int b){ return total[a] > total[b]; });
	for (int i : rank)
		distribution(names[i], [i](auto& s){ return s.cpu[i]; }, calls[i], "rank_all_exclusive");
	std::stable_sort(rank.begin(), rank.end(), [&](int a, int b){ return main_total[a] > main_total[b]; });
	for (int i : rank)
		if (main_total[i])
			distribution(names[i], [i](auto& s){ return s.main_cpu[i]; }, main_calls[i], "rank_main_exclusive");
}

static execution main_run;
static uint64_t usage_start;
static int capture;

// Switch modes after warmup. A mode change discards any partial 1000-engine-
// frame batch, independently of the 600-Present vk stats cadence. Reference
// mode shares the frame boundaries and rusage cross-check but no task clocks.
static void begin(const void* group)
{
	capture = mode;
	if (previous_mode != capture)
	{
		batch.clear();
		window = completed = {};
		previous_mode = capture;
	}
	if (!capture) return;
	secondary = group;
	vk = {};
	vk.active = true;
	pending = {};
	main_run = {};
	game_path.store(0, std::memory_order_relaxed);
	primary = tid();
	if (capture == 1)
	{
		std::lock_guard guard(handoff);
		generation = ++serial;
		for (auto& [id, clock] : clocks) clock.start = ns(clock.clock);
		main_run.origin = {generation, 0, true};
		current = &main_run;
	}
	usage_start = usage();
	main_run.start = main_run.last = now();
}

static void finish(unsigned id)
{
	if (!capture) return;
	main_run.split(now());
	vk.active = false;
	current = nullptr;
	auto& s = pending;
	s.rusage = usage() - usage_start;
	s.duration = main_run.last.wall - main_run.start.wall;
	if (capture == 1)
	{
		submit(main_run);
		std::lock_guard guard(handoff);
		generation = 0;
		for (auto it = clocks.begin(); it != clocks.end(); )
		{
			const auto [clock, start] = it->second;
			const auto end = ns(clock);
			if (!start || end < start)
			{
				it = clocks.erase(it);
				++s.errors;
				continue;
			}
			s.threads[it->first].scheduled = end - start;
			++it;
		}
		s.threads[primary].scheduled = main_run.last.cpu - main_run.start.cpu;
		s.overlap = overlap(s);
	}
	else
	{
		s.errors = main_run.invalid;
		s.logical[main_thread] = main_run.total;
	}
	s.id = id;
	s.shown = vk.shown != 0;
	s.queued = !s.shown && vk.queued;
	s.slot = vk.slot_ms;
	s.idle_available = vk.idle_available;
	s.queue_idle = vk.queue_idle_ms;
	s.device_idle = vk.device_idle_ms;
	s.gpu = vk.gpu_ms;
	s.gpu_samples = vk.gpu_samples;
	++window.frames;
	window.shown += s.shown;
	window.queued += s.queued;
	window.missed += !s.shown && !s.queued;
	window.invalid += s.errors != 0;
	window.workers = unsigned(s.threads.size() - s.threads.count(primary));
	window.critical_ms += s.critical * ms;
	window.main_ms += s.logical[main_thread].busy * ms;
	window.slot_ms += s.slot;
	window.join_ms += s.wall[join] * ms;
	window.latency_ms += s.wall[latency] * ms;
	window.overlap_ms += s.overlap * ms;
	for (auto& [thread, t] : s.threads)
		if (thread != primary)
		{
			window.worker_ms += t.timed.busy * ms;
			window.worker_wait_ms += t.timed.wait * ms;
		}
	for (int i = P; i < task_count; ++i) window.task_ms[i] += s.logical[i].busy * ms;
	completed = window;
	if (vk.window_end && capture == 2)
	{
		Msg("* vk cpu reference through=%u n=%u main clock %.3f ms slot %.3f ms", id, window.frames,
			window.main_ms/window.frames, window.slot_ms/window.frames);
		window = {};
	}
	else if (vk.window_end)
	{
		const double n = window.frames;
		Msg("* vk cpu stats mode=%d through=%u n=%u presented=%u queued=%u unpresented=%u invalid=%u"
			" | mean ms main=%.3f critical=%.3f TBB busy=%.3f wait=%.3f join=%.3f slot=%.3f latency=%.3f overlap=%.3f"
			" | P=%.3f V=%.3f K=%.3f G=%.3f GC=%.3f",
			capture, id, window.frames, window.shown, window.queued, window.missed, window.invalid,
			window.main_ms/n, window.critical_ms/n, window.worker_ms/n, window.worker_wait_ms/n,
			window.join_ms/n, window.slot_ms/n, window.latency_ms/n, window.overlap_ms/n,
			window.task_ms[P]/n, window.task_ms[V]/n, window.task_ms[K]/n, window.task_ms[G]/n, window.task_ms[GC]/n);
		window = {};
	}
	batch.push_back(std::move(s));
	if (batch.size() == 1000)
	{
		report(capture);
		batch.clear();
	}
}
}
#endif

ENGINE_API CRenderDevice Device;
namespace xr_join_trace
{
const void* const group = [] {
	const char* value = std::getenv("XR_JOIN_TRACE");
	return value && value[0] == '1' && !value[1] ? &Device.secondary_tasks : nullptr;
}();

void report(u32 frame, std::chrono::steady_clock::time_point entry, std::chrono::steady_clock::time_point exit);
}
namespace xr_gc_late
{
void render_end(); // EngineThreading.cpp, XR_GC_NO_LATE
}

ENGINE_API CLoadScreenRenderer load_screen_renderer;
ENGINE_API CRenderDevice* DevicePtr = nullptr;

ENGINE_API xr_atomic_bool g_bRendering = false;
#if XRCORE_PROFILER == PROFILER_OPTICK
// Frames left in a profiler capture started by prof_capture
ENGINE_API int g_prof_capture_frames = 0;
#endif
extern ENGINE_API float psHUD_FOV;
extern float psCAM_ATTACHED_FOV;
extern ENGINE_API float psCamAttachedFOV;

BOOL g_bLoaded = FALSE;
ref_light precache_light = 0;

BOOL mt_calc_bones = TRUE;
BOOL psLua_ParallelGC = TRUE;
BOOL psLua_ParallelGC_debug = FALSE;

extern discord::Core* discord_core;
extern bool use_discord;

extern Fvector4 ps_ssfx_grass_interactive;

#ifdef ECO_RENDER
std::chrono::high_resolution_clock::time_point tlastf = std::chrono::high_resolution_clock::now(), tcurrentf = std::
	                                               chrono::high_resolution_clock::now();
std::chrono::duration<float> time_span;
ENGINE_API float refresh_rate = 0;
#endif // ECO_RENDER


BOOL CRenderDevice::Begin()
{
	PROF_EVENT("Render: Begin", PROF_CAT(Rendering));

#ifndef DEDICATED_SERVER
	switch (m_pRender->GetDeviceState())
	{
	case IRenderDeviceRender::dsOK:
		break;

	case IRenderDeviceRender::dsLost:
		// If the device was lost, do not render until we get it back
		Sleep(33);
		return FALSE;
		break;

	case IRenderDeviceRender::dsNeedReset:
		// Check if the device is ready to be reset
		Reset();
		break;

	default:
		R_ASSERT(0);
	}

	m_pRender->Begin();

	FPU::m24r();
	g_bRendering = true;
#endif
	return TRUE;
}

void CRenderDevice::Clear()
{
	m_pRender->Clear();
}


void CRenderDevice::End(void)
{
	PROF_EVENT("Render: End", PROF_CAT(Rendering));

#ifndef DEDICATED_SERVER


#ifdef INGAME_EDITOR
    bool load_finished = false;
#endif // #ifdef INGAME_EDITOR
	if (dwPrecacheFrame)
	{
		::Sound->set_master_volume(0.f);
		dwPrecacheFrame--;

		if (!dwPrecacheFrame)
		{
#ifdef INGAME_EDITOR
            load_finished = true;
#endif // #ifdef INGAME_EDITOR

			m_pRender->updateGamma();

			if (precache_light)
			{
				precache_light->set_active(false);
				precache_light.destroy();
			}
			::Sound->set_master_volume(1.f);

			m_pRender->ResourcesDestroyNecessaryTextures();

			Msg("* [x-ray]: Handled Necessary Textures Destruction");
			Memory.mem_compact();
			//Msg("* MEMORY USAGE: %lld K", Memory.mem_usage() / 1024);
			//Msg("* End of synchronization A[%d] R[%d]", b_is_Active, b_is_Ready);

#ifdef FIND_CHUNK_BENCHMARK_ENABLE
            g_find_chunk_counter.flush();
#endif // FIND_CHUNK_BENCHMARK_ENABLE
		}
	}

	g_bRendering = false;
	// end scene
	// Present goes here, so call OA Frame end.
	if (g_SASH.IsBenchmarkRunning())
		g_SASH.DisplayFrame(Device.fTimeGlobal);
	m_pRender->End();

# ifdef INGAME_EDITOR
    if (load_finished && m_editor)
        m_editor->on_load_finished();
# endif // #ifdef INGAME_EDITOR
#endif
}

void CRenderDevice::PreCache(u32 amount, bool b_draw_loadscreen, bool b_wait_user_input)
{
#ifdef DEDICATED_SERVER
    amount = 0;
#else
	if (m_pRender->GetForceGPU_REF())
		amount = 0;
#endif

	dwPrecacheFrame = dwPrecacheTotal = amount;
	if (amount && !precache_light && g_pGameLevel && g_loading_events.empty())
	{
		precache_light = ::Render->light_create();
		precache_light->set_shadow(false);
		precache_light->set_position(vCameraPosition);
		precache_light->set_color(255, 255, 255);
		precache_light->set_range(5.0f);
		precache_light->set_active(true);
	}

	if (amount && b_draw_loadscreen && !load_screen_renderer.b_registered)
	{
		load_screen_renderer.start(b_wait_user_input);
	}
}

int g_svDedicateServerUpdateReate = 100;

ENGINE_API xr_list<LOADING_EVENT> g_loading_events;

extern bool IsMainMenuActive(); //ECO_RENDER add

static HMONITOR g_StartupMonitor = NULL;

#include "MonitorList.h"

static void InitMonitor()
{
	if (g_StartupMonitor)
		return;

	HMONITOR chosen = ResolveSelectedMonitor();
	if (chosen)
	{
		MONITORINFO mi;
		mi.cbSize = sizeof(mi);
		if (GetMonitorInfoA(chosen, &mi))
		{
			g_StartupMonitor = chosen;
			return;
		}
		Msg("! vid_monitor: resolved handle is invalid, using Auto");
	}

	POINT cursorPos;
	GetCursorPos(&cursorPos);
	g_StartupMonitor = MonitorFromPoint(cursorPos, MONITOR_DEFAULTTOPRIMARY);
}

ENGINE_API void ResetStartupMonitor()
{
	g_StartupMonitor = NULL;
}

ENGINE_API void SetStartupMonitor(HMONITOR h)
{
	g_StartupMonitor = h;
}

ENGINE_API HMONITOR GetStartupMonitor()
{
	InitMonitor();
	return g_StartupMonitor;
}

void GetMonitorResolution(u32& horizontal, u32& vertical)
{
	InitMonitor();

	MONITORINFO mi;
	mi.cbSize = sizeof(mi);
	if (GetMonitorInfoA(g_StartupMonitor, &mi))
	{
		horizontal = mi.rcMonitor.right - mi.rcMonitor.left;
		vertical = mi.rcMonitor.bottom - mi.rcMonitor.top;
	}
	else
	{
		RECT desktop;
		const HWND hDesktop = GetDesktopWindow();
		GetWindowRect(hDesktop, &desktop);
		horizontal = desktop.right - desktop.left;
		vertical = desktop.bottom - desktop.top;
	}
}

void GetMonitorPosition(int& x, int& y)
{
	InitMonitor();

	MONITORINFO mi;
	mi.cbSize = sizeof(mi);
	if (GetMonitorInfoA(g_StartupMonitor, &mi))
	{
		x = mi.rcMonitor.left;
		y = mi.rcMonitor.top;
	}
	else
	{
		x = 0;
		y = 0;
	}
}

float GetMonitorRefresh()
{
	DEVMODE lpDevMode;
	memset(&lpDevMode, 0, sizeof(DEVMODE));
	lpDevMode.dmSize = sizeof(DEVMODE);
	lpDevMode.dmDriverExtra = 0;

	if (EnumDisplaySettings(NULL, ENUM_CURRENT_SETTINGS, &lpDevMode) == 0)
	{
		return 1.f / 60.f;
	}
	else
		return 1.f / lpDevMode.dmDisplayFrequency;
}

extern int ps_framelimiter;
extern u32 g_screenmode;

CTimer FreezeTimer;
// Set when the main loop has ended: from then on the main thread no longer ticks FreezeTimer while it
// tears the engine down, and a "freeze" FlushLog would write through a file system being destroyed
// (SIGSEGV at exit in CLocatorAPI::Register / xr_resolve_invalidate).
static std::atomic<bool> g_freeze_watch_stopped{false};

void mt_FreezeThread(void *ptr) {
	float freezetime = 0.f;
	float repeatcheck = 500.f;

	while (true)
	{
		PROF_EVENT(PROF_CAT(Debug));

		if (g_loading_events.size())
			freezetime = 25000.0f;
		else
			freezetime = 5000.0f;

		repeatcheck = 500.f;

		if (g_freeze_watch_stopped.load(std::memory_order_relaxed))
			return;
		START_PROFILE("Check timer", PROF_CAT(Debug));
		if (FreezeTimer.GetElapsed_sec()*1000.f > freezetime)
		{
			xrLogger::FlushLog();
			repeatcheck = 5000.f;
		}
		STOP_PROFILE;

		Sleep(repeatcheck);
	}
}

void CRenderDevice::on_idle()
{

	FreezeTimer.Start();

	if (!b_is_Ready)
	{
		Sleep(100);
		return;
	}

	PROF_FRAME("Main Thread");

#if XRCORE_PROFILER == PROFILER_OPTICK
	if (g_prof_capture_frames > 0 && --g_prof_capture_frames == 0)
	{
		PROF_STOP_CAPTURE();
		string_path fn;
		FS.update_path(fn, "$logs$", "optick.opt");
		FILETIME before;
		GetSystemTimeAsFileTime(&before);
		PROF_SAVE_CAPTURE(fn);
		// Optick reports success even when it cannot open the file, so the file itself is checked
		WIN32_FILE_ATTRIBUTE_DATA fa;
		if (GetFileAttributesExA(fn, GetFileExInfoStandard, &fa) && CompareFileTime(&fa.ftLastWriteTime, &before) >= 0 && (fa.nFileSizeLow || fa.nFileSizeHigh))
			Msg("~ profiler capture saved to %s", fn);
		else
			Msg("! profiler capture could not be saved to %s", fn);
	}
#endif

#ifdef DEDICATED_SERVER
    u32 FrameStartTime = TimerGlobal.GetElapsed_ms();
#endif

	START_PROFILE("Set stat gathering", PROF_CAT(Debug));
	if (psDeviceFlags.test(rsStatistic))
		g_bEnableStatGather = TRUE;
	else g_bEnableStatGather = FALSE;
	STOP_PROFILE;

	if (g_loading_events.size())
	{
		// Loads lower the perf hub's gate, so the hub skips the frames they span
		frame_record_on = false;
		{
			PROF_EVENT("Loading...", PROF_CAT(UI));
			if (g_loading_events.front()())
				g_loading_events.pop_front();
		}
		PROF_EVENT("LoadDraw", PROF_CAT(UI));
		pApp->LoadDraw();
		return;
	}

	if (!Device.dwPrecacheFrame && !g_SASH.IsBenchmarkRunning() && g_bLoaded)
	{
		PROF_EVENT("Start xrSASH Benchmark", PROF_CAT(Debug));
		g_SASH.StartBenchmark();
	}

#ifdef __linux__
	xr_cpu::begin(&secondary_tasks);
#endif
#ifdef XR_DX12_BRIDGE
    fg::BeginSimulation();
#endif
	if (Device.ModelDefferClear)
	{
		Device.ModelDefferClear();
	}

	{
		PROF_EVENT("seqParallelBeforRender", PROF_CAT(GameLogic));
		XR_CPU_SCOPE(before_render);
		xrCriticalSectionGuard guard(&Device.seqParallelBeforRenderCS);

		// A callback invoked here can destroy an object that owns a particle
		// group, and PS::CParticleGroup::SItem::~SItem cancels its own pending
		// entry in this very vector. That cancellation clears the entry in
		// place instead of erasing it, so the vector never changes size while
		// we walk it. Skip the cleared entries; the clear() below drops them.
		// Index by position and copy each delegate before invoking it, so an
		// entry appended by a callback is still handled safely.
		for (size_t it = 0; it < Device.seqParallelBeforRender.size(); ++it)
		{
			auto Callback = Device.seqParallelBeforRender[it];
			if (Callback)
				Callback();
		}

		Device.seqParallelBeforRender.clear();
	}

	// The perf hub raises the gate in seqFrame, so it holds from FrameMove to the next
	if (frame_record_on)
		frame_record.start = CPU::QPC();
	FrameMove();
	const bool record = frame_record_on;

    if (g_pGamePersistent != nullptr)
    {
        PROF_EVENT("Update Particles", PROF_CAT(VFX));
        g_pGamePersistent->UpdateParticles();
    }
	// The perf hub's next read_record() skips precache when the gate is
	// false. Keep the cap/join latch above, but lower the gate before P
	// can read it and use the same precache decision for the camera.
	const bool precache = dwPrecacheFrame != 0;
	if (precache)
		frame_record_on = false;
    secondary_tasks.run<xr_join_trace::P>(&XRay::Engine::PreRenderThread);

	// Precache
	if (precache)
	{
		PROF_EVENT("Precache frame", PROF_CAT(Rendering));
		float factor = float(dwPrecacheFrame) / float(dwPrecacheTotal);
		float angle = PI_MUL_2 * factor;
		vCameraDirection.set(_sin(angle), 0, _cos(angle));
		vCameraDirection.normalize();
		vCameraTop.set(0, 1, 0);
		vCameraRight.crossproduct(vCameraTop, vCameraDirection);

		mView.build_camera_dir(vCameraPosition, vCameraDirection, vCameraTop);
	}

	// Matrices
	START_PROFILE("Matrices", PROF_CAT(Camera));
	mFullTransform.mul(mProject, mView);
	mFullTransformHud.mul(mProjectHud, mView);
	mFullTransformCam.mul(mProjectCam, mView);
	mFullTransformCamAttached.mul(mProjectCamAttached, mView);
	mFullTransform3DIcons.mul(mProject3DIcons, mView);
	m_pRender->SetCacheXform(mView, mProject);

	mViewHud_prev = mViewHud;
	mProjectHud_prev = mProjectHud;
	mFullTransformHud_prev = mFullTransformHud;
	mViewCam_prev = mViewCam;
	mProjectCam_prev = mProjectCam;
	mFullTransformCam_prev = mFullTransformCam;

	// Previous frame data -- 
	mView_prev = mView_saved;
	mProject_prev = mProject_saved;
	mFullTransform_prev = mFullTransform_saved; // Unused?

	m_pRender->SetCacheXform_prev(mView_prev, mProject_prev);

	mProjectHud.build_projection(deg2rad(psHUD_FOV * 83.f), fASPECT, R_VIEWPORT_NEAR, g_pGamePersistent->Environment().CurrentEnv->far_plane);
	mProjectCam.build_projection(deg2rad(psCamAttachedFOV * psCAM_ATTACHED_FOV), fASPECT, R_VIEWPORT_NEAR, g_pGamePersistent->Environment().CurrentEnv->far_plane);
	mProjectCamAttached = mProjectCam;
	
	mViewHud.set(mView);
	mViewCam.set(mView);
	mFullTransformHud.mul(mProjectHud, mViewHud);
	mFullTransformCam.mul(mProjectCam, mViewCam);
	mFullTransformCamAttached = mFullTransformCam;

	// Save previous frame grass benders data
	IGame_Persistent::grass_data& GData = g_pGamePersistent->grass_shader_data;

	GData.prev_pos[0].set(Device.vCameraPosition.x, Device.vCameraPosition.y, Device.vCameraPosition.z, -1);
	GData.prev_dir[0].set(0.0f, -99.0f, 0.0f, 1.0f);

	for (int pBend = 1; pBend < _min(16, ps_ssfx_grass_interactive.y + 1); pBend++)
	{
		GData.prev_pos[pBend].set(GData.pos[pBend].x, GData.pos[pBend].y, GData.pos[pBend].z, GData.radius_curr[pBend]);
		GData.prev_dir[pBend].set(GData.dir[pBend].x, GData.dir[pBend].y, GData.dir[pBend].z, GData.str[pBend]);
	}

	// Save wind animation position
	wind_anim_prev = wind_anim_saved;
	wind_anim_saved = g_pGamePersistent->Environment().wind_anim;

	//RCache.set_xform_view ( mView );
	//RCache.set_xform_project ( mProject );
#ifdef __linux__
	xr_matrix_inverse4x4((float*)&mInvFullTransform, (const float*)&mFullTransform);
#else
	D3DXMatrixInverse((D3DXMATRIX*)&mInvFullTransform, 0, (D3DXMATRIX*)&mFullTransform);
#endif

	vCameraPosition_saved = vCameraPosition;
	mFullTransform_saved = mFullTransform;
	mView_saved = mView;
	mProject_saved = mProject;

	STOP_PROFILE;

    // TODO: Try to move this upper
    secondary_tasks.run<xr_join_trace::V>(&XRay::Engine::PreRenderPostTransformsThread);
	if (mt_calc_bones)
		secondary_tasks.run<xr_join_trace::K>(&XRay::Engine::CalculateBonesThread);
	else
	{
#ifdef __linux__
		xr_cpu::invoke(xr_cpu::fork_task(&secondary_tasks), &XRay::Engine::CalculateBonesThread);
#else
		XRay::Engine::CalculateBonesThread();
#endif
		if (xr_join_trace::group)
			xr_join_trace::finish(xr_join_trace::K);
	}

	Device.isRendering = true;
	Device.LuaGCDone = false;
	Device.LuaGCCount = 0;

	XRay::Engine::GameThreadStarting(dwFrame);
	secondary_tasks.run<xr_join_trace::G>(&XRay::Engine::GameThread);
	
	if (record)
		frame_record.cap[0] = CPU::QPC();
#ifdef ECO_RENDER // ECO_RENDER START
#ifdef XR_DX12_BRIDGE
	// Reflex applies r__framelimit itself; never wait twice.
	const bool engineLimiter = ps_framelimiter && !fg::ReflexLimitsFrames();
#else
	const bool engineLimiter = ps_framelimiter != 0;
#endif
	if (Device.Paused() || IsMainMenuActive() || engineLimiter)
	{
		PROF_EVENT("Eco Render", PROF_CAT(Wait));
		XR_CPU_SCOPE(limiter);

		if (refresh_rate == 0)
			refresh_rate = GetMonitorRefresh();

		float rr;

		if (engineLimiter)
		{
			rr = 1.f / ps_framelimiter;
#ifdef XR_DX12_BRIDGE
			// With frame generation the cap applies to displayed frames.
			rr *= fg::FrameLimitScale();
#endif
		}
		else
			rr = refresh_rate;

		time_span = std::chrono::duration_cast<std::chrono::duration<float>>(tcurrentf - tlastf);
		// sleep through most of the wait: spinning takes a whole core, and on a laptop its heat and power from the GPU
		if (const float left = rr - time_span.count(); left > .002f)
			std::this_thread::sleep_until(tlastf + std::chrono::duration_cast<std::chrono::high_resolution_clock::duration>(
				std::chrono::duration<float>(rr - .001f)));
		while (time_span.count() < rr)
		{
			tcurrentf = std::chrono::high_resolution_clock::now();
			time_span = std::chrono::duration_cast<std::chrono::duration<float>>(tcurrentf - tlastf);
		}
		tlastf = std::chrono::high_resolution_clock::now();
	}
#endif // ECO_RENDER END
	if (record)
		frame_record.cap[1] = CPU::QPC();

#ifndef DEDICATED_SERVER
	Statistic->RenderTOTAL_Real.FrameStart();
	Statistic->RenderTOTAL_Real.Begin();

#ifdef XR_DX12_BRIDGE
    fg::EndSimulation();
#endif
	if (b_is_Active && Begin())
	{
		START_PROFILE("Process seqRender", PROF_CAT(Rendering));
		{
			XR_CPU_SCOPE(render);
			seqRender.Process(rp_Render);
		}
		STOP_PROFILE;

		if (psDeviceFlags.test(rsCameraPos) || psDeviceFlags.test(rsStatistic) || Statistic->errors.size() || g_overlay)
		{
			PROF_EVENT("Draw statistics", PROF_CAT(Debug));
			RENDER_SCOPE(stats);
			Statistic->Show();
		}

		End();
	}
	Statistic->RenderTOTAL_Real.End();
	Statistic->RenderTOTAL_Real.FrameEnd();
	Statistic->RenderTOTAL.accum = Statistic->RenderTOTAL_Real.accum;
#endif 
	Device.isRendering = false;
	xr_gc_late::render_end();

	// Keep trace formatting and logging outside the existing join and frame measurements.
	auto finish_frame = [this, record](auto wait) {
		if (record)
			frame_record.join[0] = CPU::QPC();
		{
			PROF_EVENT("secondary_tasks.wait", PROF_CAT(Wait));
			XR_CPU_SCOPE(join);
			wait();
		}
		if (record)
		{
			frame_record.join[1] = CPU::QPC();
			frame_record.frame = dwFrame;
		}
#if defined(XR_OPT_STATS) && XR_OPT_STATS
		g_overlay_stats.lua_gc.finish_frame();
#endif
#ifdef __linux__
		xr_cpu::finish(Core.dwFrame);
#endif
	};
	if (xr_join_trace::group)
	{
		using Clock = std::chrono::steady_clock;
		Clock::time_point entry, exit;
		finish_frame([&] {
			entry = Clock::now();
			secondary_tasks.wait();
			exit = Clock::now();
		});
		xr_join_trace::report(Core.dwFrame, entry, exit);
	}
	else
		finish_frame([this] { secondary_tasks.wait(); });

	if (psLua_ParallelGC_debug && psLua_ParallelGC && Device.LuaGCDebug)
	{
		Device.LuaGCDebug();
	}

#ifdef DEDICATED_SERVER
    u32 FrameEndTime = TimerGlobal.GetElapsed_ms();
    u32 FrameTime = (FrameEndTime - FrameStartTime);
    u32 DSUpdateDelta = 1000 / g_svDedicateServerUpdateReate;
    if (FrameTime < DSUpdateDelta)
        Sleep(DSUpdateDelta - FrameTime);
#endif
	if (!b_is_Active)
		Sleep(1);
}

#ifdef INGAME_EDITOR
void CRenderDevice::message_loop_editor()
{
    m_editor->run();
    m_editor_finalize(m_editor);
    xr_delete(m_engine);
}
#endif // #ifdef INGAME_EDITOR

void CRenderDevice::Screenshot()
{
	PROF_EVENT(PROF_CAT(IO));
	Render->Screenshot();
}

void CRenderDevice::message_loop()
{
#ifdef INGAME_EDITOR
    if (editor())
    {
        message_loop_editor();
        return;
    }
#endif
#ifdef __linux__
	SDL_Event ev;
	while (!xr_linux_quit_requested())
	{
		while (SDL_PollEvent(&ev))
			on_sdl_event(ev);
		on_idle();
	}
#else
	MSG msg;
	PeekMessage(&msg, NULL, 0U, 0U, PM_NOREMOVE);
	while (msg.message != WM_QUIT)
	{
		if (PeekMessage(&msg, NULL, 0U, 0U, PM_REMOVE))
		{
			TranslateMessage(&msg);
			DispatchMessage(&msg);
			continue;
		}
		on_idle();
	}
#endif
}

void mt_DiscordThread(void*)
{
	while (true)
	{
		if (!pApp)
		{
			Msg("[Discord] pApp destroyed, killing thread");
			return;
		}

		//Discord
		if (use_discord && psDeviceFlags2.test(rsDiscord))
		{
			START_PROFILE("Discord", PROF_CAT(Network));
			discord_core->RunCallbacks();
			updateDiscordPresence();
			STOP_PROFILE;
			Sleep(int(discord_update_rate * 1000));
		}
		else
		{
			Sleep(1000); // Sleep for 1 second if Discord is not used or disabled
		}
	}
}

void CRenderDevice::Run()
{
	// DUMP_PHASE;
	g_bLoaded = FALSE;
	Log("Starting engine...");
	thread_name("X-RAY Primary thread");
	// Startup timers and calculate timer delta
	dwTimeGlobal = 0;
	Timer_MM_Delta = 0;
	{
		u32 time_mm = timeGetTime();
		while (timeGetTime() == time_mm); // wait for next tick
		u32 time_system = timeGetTime();
		u32 time_local = TimerAsync();
		Timer_MM_Delta = time_system - time_local;
	}

	// Start extra threads
	thread_spawn(mt_FreezeThread, "Freeze detecting thread", 0, 0);
	thread_spawn(mt_DiscordThread, "X-RAY Discord thread", 0, 0);

	// Message cycle
	seqAppStart.Process(rp_AppStart);

	//m_pRender->ClearTarget();
	SetForegroundWindow(m_hWnd);
	message_loop();
	g_freeze_watch_stopped = true;
	seqAppEnd.Process(rp_AppEnd);

	secondary_tasks.wait();
	ParticleWorkerCallback.clear();
}

u32 app_inactive_time = 0;
u32 app_inactive_time_start = 0;

void CRenderDevice::FrameMove()
{
	PROF_EVENT("Render: Frame Move", PROF_CAT(Rendering));

	if (InterlockedExchange(&g_monitor_list_dirty, 0))
		refresh_vid_monitor_list();

	dwFrame++;
	// One step per engine frame. dwFrame can step twice (r__true_pip renders the scope view inside the frame and
	// gives it its own number), so the "every N frames" game/UI timers count on this one: with dwFrame they would
	// only see every other number and a timer on an even period whose phase is off never fires.
	Core.dwFrame++;
	renderdoc_poll_captures();
	dwTimeContinual = TimerMM.GetElapsed_ms() - app_inactive_time;
	if (psDeviceFlags.test(rsConstantFPS))
	{
		PROF_EVENT("Constant FPS", PROF_CAT(Debug));

		// 20ms = 50fps
		//fTimeDelta = 0.020f;
		//fTimeGlobal += 0.020f;
		//dwTimeDelta = 20;
		//dwTimeGlobal += 20;
		// 33ms = 30fps
		fTimeDelta = 0.033f;
		fTimeGlobal += 0.033f;
		dwTimeDelta = 33;
		dwTimeGlobal += 33;
	}
	else
	{
		PROF_EVENT("Timer FPS", PROF_CAT(Debug));

		// Timer
		float fPreviousFrameTime = Timer.GetElapsed_sec();
		Timer.Start(); // previous frame
		fTimeDelta = 0.1f * fTimeDelta + 0.9f * fPreviousFrameTime;
		// smooth random system activity - worst case ~7% error
		//fTimeDelta = 0.7f * fTimeDelta + 0.3f*fPreviousFrameTime; // smooth random system activity
		if (fTimeDelta > .1f)
			fTimeDelta = .1f; // limit to 15fps minimum
		if (fTimeDelta <= 0.f)
			fTimeDelta = EPS_S + EPS_S; // limit to 15fps minimum
		if (Paused())
			fTimeDelta = 0.0f;
		// u64 qTime = TimerGlobal.GetElapsed_clk();
		fTimeGlobal = TimerGlobal.GetElapsed_sec(); //float(qTime)*CPU::cycles2seconds;
		u32 _old_global = dwTimeGlobal;
		dwTimeGlobal = TimerGlobal.GetElapsed_ms();
		dwTimeDelta = dwTimeGlobal - _old_global;
	}

	// Frame move
	Statistic->EngineTOTAL.Begin();

	ShaderBus::frame_latch();
	
	START_PROFILE("Process seqFrame", PROF_CAT(GameLogic));
	{
		XR_CPU_SCOPE(frame);
		Device.seqFrame.Process(rp_Frame);
	}
	ShaderBus::frame_latch_late();
	STOP_PROFILE;
	
	g_bLoaded = TRUE;
	
	Statistic->EngineTOTAL.End();
}

ENGINE_API BOOL bShowPauseString = TRUE;

void CRenderDevice::Pause(BOOL bOn, BOOL bTimer, BOOL bSound, LPCSTR reason)
{
	PROF_EVENT(PROF_CAT(GameLogic));

	static int snd_emitters_ = -1;

	if (g_bBenchmark)
		return;
#ifndef DEDICATED_SERVER
	if (bOn)
	{
		if (!Paused())
			bShowPauseString =
#ifdef INGAME_EDITOR
                editor() ? FALSE :
#endif // #ifdef INGAME_EDITOR
#ifdef DEBUG
                !xr_strcmp(reason, "li_pause_key_no_clip") ? FALSE :
#endif // DEBUG
				TRUE;

		if (bTimer && (!g_pGamePersistent || g_pGamePersistent->CanBePaused()))
		{
			g_pauseMngr().Pause(true);
#ifdef DEBUG
            if (!xr_strcmp(reason, "li_pause_key_no_clip"))
                TimerGlobal.Pause(FALSE);
#endif // DEBUG
		}

		if (bSound && ::Sound)
		{
			snd_emitters_ = ::Sound->pause_emitters(true);
#ifdef DEBUG
			// Log("snd_emitters_[true]",snd_emitters_);
#endif // DEBUG
		}
	}
	else
	{
		if (bTimer && g_pauseMngr().Paused())
		{
			fTimeDelta = EPS_S + EPS_S;
			g_pauseMngr().Pause(false);
		}

		if (bSound)
		{
			if (snd_emitters_ > 0) //avoid crash
			{
				snd_emitters_ = ::Sound->pause_emitters(false);
#ifdef DEBUG
				// Log("snd_emitters_[false]",snd_emitters_);
#endif
			}
			else
			{
#ifdef DEBUG
                Log("Sound->pause_emitters underflow");
#endif
			}
		}
	}

#endif
}

bool CRenderDevice::Paused()
{
	return g_pauseMngr().Paused();
}

void CRenderDevice::OnWM_Activate(WPARAM wParam, LPARAM lParam)
{
	u16 fActive = LOWORD(wParam);
	BOOL fMinimized = (BOOL)HIWORD(wParam);
	BOOL bActive = ((fActive != WA_INACTIVE) && (!fMinimized)) ? TRUE : FALSE;

	if (psDeviceFlags2.test(rsAlwaysActive) && g_screenmode != 2)
	{
		Device.b_is_Active = TRUE;

		if (Device.b_hide_cursor != bActive)
		{
			Device.b_hide_cursor = bActive;

			if (Device.b_hide_cursor)
			{
				ShowCursor(FALSE);
				if (m_hWnd)
				{
					RECT winRect;
					GetClientRect(m_hWnd, &winRect);
					MapWindowPoints(m_hWnd, nullptr, reinterpret_cast<LPPOINT>(&winRect), 2);
					ClipCursor(&winRect);
				}
				pInput->OnAppActivate();
			}
			else
			{
				ShowCursor(TRUE);
				ClipCursor(NULL);
				pInput->OnAppDeactivate();
			}
		}

		return;
	}

	if (bActive != Device.b_is_Active)
	{
		Device.b_is_Active = bActive;

		if (Device.b_is_Active)
		{
			Device.seqAppActivate.Process(rp_AppActivate);
			app_inactive_time += TimerMM.GetElapsed_ms() - app_inactive_time_start;

#ifndef DEDICATED_SERVER
# ifdef INGAME_EDITOR
            if (!editor())
# endif // #ifdef INGAME_EDITOR
			ShowCursor(FALSE);
			if (m_hWnd)
			{
				RECT winRect;
				GetClientRect(m_hWnd, &winRect);
				MapWindowPoints(m_hWnd, nullptr, reinterpret_cast<LPPOINT>(&winRect), 2);
				ClipCursor(&winRect);
			}
#endif // #ifndef DEDICATED_SERVER
		}
		else
		{
			app_inactive_time_start = TimerMM.GetElapsed_ms();
			Device.seqAppDeactivate.Process(rp_AppDeactivate);
			ShowCursor(TRUE);
			ClipCursor(NULL);
		}
	}
}

void CRenderDevice::AddSeqFrame(pureFrame* f, bool mt)
{
	PROF_EVENT(PROF_CAT(GameLogic));

	if (mt)
		seqFrameMT.Add(f, REG_PRIORITY_HIGH);
	else
		seqFrame.Add(f, REG_PRIORITY_LOW);
}

void CRenderDevice::RemoveSeqFrame(pureFrame* f)
{
	PROF_EVENT(PROF_CAT(GameLogic));

	seqFrameMT.Remove(f);
	seqFrame.Remove(f);
}

CLoadScreenRenderer::CLoadScreenRenderer()
	: b_registered(false)
{
}

void CLoadScreenRenderer::start(bool b_user_input)
{
	PROF_EVENT(PROF_CAT(UI));

	Device.seqRender.Add(this, 0);
	b_registered = true;
	b_need_user_input = b_user_input;
}

void CLoadScreenRenderer::stop()
{
	PROF_EVENT(PROF_CAT(UI));

	if (!b_registered)
		return;
	Device.seqRender.Remove(this);
	pApp->destroy_loading_shaders();
	b_registered = false;
	b_need_user_input = false;
}

void CLoadScreenRenderer::OnRender()
{
	PROF_EVENT(PROF_CAT(UI));
	RENDER_SCOPE(load_screen);

	pApp->load_draw_internal();
}

void CRenderDevice::CSecondVPParams::SetSVPActive(bool bState) //--#SM+#-- +SecondVP+
{
	isActive = bState;
	if (g_pGamePersistent != NULL)
		g_pGamePersistent->m_pGShaderConstants->m_blender_mode.z = (isActive ? 1.0f : 0.0f);
}

bool CRenderDevice::CSecondVPParams::IsSVPFrame() //--#SM+#-- +SecondVP+
{
	if (singleFrame)
		return inPass;
	return IsSVPActive() && Device.dwFrame % frameDelay == 0;
}
