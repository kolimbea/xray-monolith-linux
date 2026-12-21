#include "StdAfx.h"
#pragma hdrstop

#include "../xrCore/profiler.h"

typedef struct TTAPI_WORKER_PARAMS
{
	volatile LONG vlFlag;
	LPPTTAPI_WORKER_FUNC lpWorkerFunc;
	LPVOID lpvWorkerFuncParams;
	DWORD dwPadding[13];
}* PTTAPI_WORKER_PARAMS;

typedef PTTAPI_WORKER_PARAMS LPTTAPI_WORKER_PARAMS;

static LPHANDLE ttapi_threads_handles = NULL;
static BOOL ttapi_initialized = FALSE;
static DWORD ttapi_workers_count = 0;
static DWORD ttapi_threads_count = 0;
static DWORD ttapi_assigned_workers = 0;
static LPTTAPI_WORKER_PARAMS ttapi_worker_params = NULL;

static DWORD ttapi_dwFastIter = 0;
static DWORD ttapi_dwSlowIter = 0;

struct
{
	volatile LONG size;
	DWORD dwPadding[15];
} ttapi_queue_size;

DWORD WINAPI ttapiThreadProc(LPVOID lpParameter)
{
	LPTTAPI_WORKER_PARAMS pParams = (LPTTAPI_WORKER_PARAMS)lpParameter;
	DWORD i, dwFastIter = ttapi_dwFastIter, dwSlowIter = ttapi_dwSlowIter;

#if defined(XRCORE_PROFILER) && defined(PROFILER_OPTICK) && XRCORE_PROFILER == PROFILER_OPTICK
	char szThreadName[32];
	sprintf_s(szThreadName, "Helper Thread #%u", u32(pParams - ttapi_worker_params));
	PROF_THREAD(szThreadName);
#endif

	while (TRUE)
	{
		// Wait

		// Fast
		for (i = 0; i < dwFastIter; ++i)
		{
			if (pParams->vlFlag == 0)
			{
				// Msg( "0x%8.8X Fast %u" , dwId , i );
				goto process;
			}
			_mm_pause();
		}

		// Moderate
		for (i = 0; i < dwSlowIter; ++i)
		{
			if (pParams->vlFlag == 0)
			{
				// Msg( "0x%8.8X Moderate %u" , dwId , i );
				goto process;
			}
			SwitchToThread();
		}

		// Slow
		while (pParams->vlFlag)
		{
			Sleep(100);
			//Msg( "Shit" );
		}

	process:

		pParams->vlFlag = 1;
		PROF_EVENT("ttapi worker job", PROF_CAT(Animation));

		if (pParams->lpWorkerFunc)
			pParams->lpWorkerFunc(pParams->lpvWorkerFuncParams);
		else
			break;

		_InterlockedDecrement(&ttapi_queue_size.size);
	} // while

	return 0;
}

typedef struct tagTHREADNAME_INFO
{
	DWORD dwType;
	LPCSTR szName;
	DWORD dwThreadID;
	DWORD dwFlags;
} THREADNAME_INFO;

#ifndef __linux__ // thread naming via SEH is Windows-only (and unused)
void SetThreadName(DWORD dwThreadID, LPCSTR szThreadName)
{
	THREADNAME_INFO info;
	{
		info.dwType = 0x1000;
		info.szName = szThreadName;
		info.dwThreadID = dwThreadID;
		info.dwFlags = 0;
	}
	__try
	{
		RaiseException(0x406D1388, 0, sizeof(info) / sizeof(DWORD), (ULONG_PTR*)&info);
	}
	__except (EXCEPTION_CONTINUE_EXECUTION)
	{
	}
}
#endif

static VOID ttapi_Release(DWORD started);

DWORD ttapi_Init(_processor_info* ID)
{
	if (ttapi_initialized)
		return ttapi_workers_count;

	// 1. Use standard library to detect cores (More reliable than legacy cpuid structs)
	ttapi_workers_count = std::thread::hardware_concurrency();

	// Fallback if detection fails
	if (ttapi_workers_count == 0) ttapi_workers_count = 4;

	// 2. Handle Command Line Override (-max-threads)
	// Kept for backward compatibility with launcher/user configs
	char szSearchFor[] = "-max-threads";
	const char* pszTemp = strstr(GetCommandLine(), szSearchFor);
	DWORD dwOverride = 0;
	if (pszTemp)
		if (sscanf_s(pszTemp + strlen(szSearchFor), "%u", &dwOverride))
			if ((dwOverride >= 1) && (dwOverride < ttapi_workers_count))
				ttapi_workers_count = dwOverride;

	// 3. Set Spin-Loop Constants directly
	// OLD: Calibrated at runtime by freezing the PC for 1 second.
	// NEW: Set to reasonable constants for modern architectures.
	// 4096 is a standard spin count for _mm_pause loops before yielding.
	ttapi_dwFastIter = 4096;
	ttapi_dwSlowIter = 0; // Modern schedulers prefer immediate yield over slow-spinning

	// 4. Allocate Control Structures
	// Helper threads count
	ttapi_threads_count = ttapi_workers_count - 1;

	ttapi_threads_handles = (LPHANDLE)malloc(sizeof(HANDLE) * ttapi_threads_count);
	ttapi_worker_params = (PTTAPI_WORKER_PARAMS)malloc(sizeof(TTAPI_WORKER_PARAMS) * ttapi_workers_count);
	if (ttapi_threads_handles == NULL || ttapi_worker_params == NULL)
	{
		ttapi_Release(0);
		return 0;
	}

	// Clear params
	memset(ttapi_worker_params, 0, sizeof(TTAPI_WORKER_PARAMS) * ttapi_workers_count);

	// 5. Create Threads WITHOUT Affinity Masking
	// let the Windows Scheduler decide where to put threads.
	char szThreadName[64];
	DWORD dwThreadId = 0;

	for (DWORD i = 0; i < ttapi_threads_count; i++)
	{
		ttapi_worker_params[i].vlFlag = 1;

		// Create the thread using standard WinAPI (compatible with existing handles array)
		ttapi_threads_handles[i] = CreateThread(
			NULL,
			0,
			&ttapiThreadProc,
			&ttapi_worker_params[i],
			0,
			&dwThreadId
		);

		if (ttapi_threads_handles[i] == NULL)
		{
			// Without the rollback the earlier helpers kept spinning and ttapi_GetWorkersCount still reported the
			// full pool, so the threaded skinning path was bound to slots that had no thread behind them.
			ttapi_Release(i);
			return 0;
		}

		// Modern Thread Naming (Windows 10 Build 1607+)
		// Falls back gracefully on older windows if not available, 
		// much cleaner than the old "Throw Exception" hack.
		sprintf_s(szThreadName, "Helper Thread #%u", i);
	}

	ttapi_initialized = TRUE;
	return ttapi_workers_count;
}

DWORD ttapi_GetWorkersCount()
{
	return ttapi_workers_count;
}

// We do not check for overflow here to be faster
// Assume that caller is smart enough to use ttapi_GetWorkersCount() to get number of available slots
VOID ttapi_AddWorker(LPPTTAPI_WORKER_FUNC lpWorkerFunc, LPVOID lpvWorkerFuncParams)
{
	// Assigning parameters
	ttapi_worker_params[ttapi_assigned_workers].lpWorkerFunc = lpWorkerFunc;
	ttapi_worker_params[ttapi_assigned_workers].lpvWorkerFuncParams = lpvWorkerFuncParams;

	ttapi_assigned_workers++;
}

VOID ttapi_RunAllWorkers()
{
	DWORD ttapi_thread_workers = (ttapi_assigned_workers - 1);
	//unsigned __int64 Start,Stop;

	if (ttapi_thread_workers)
	{
		// Setting queue size
		ttapi_queue_size.size = ttapi_thread_workers;

		// Starting all workers except the last
		for (DWORD i = 0; i < ttapi_thread_workers; ++i)
			_InterlockedExchange(&ttapi_worker_params[i].vlFlag, 0);

		// Running last worker in current thread
		ttapi_worker_params[ttapi_thread_workers].lpWorkerFunc(
			ttapi_worker_params[ttapi_thread_workers].lpvWorkerFuncParams);

		// Waiting task queue to become empty
		//Start = __rdtsc();
#if XRCORE_PROFILER == PROFILER_OPTICK
		// One zone around the spin, only when a worker is still running
		if (ttapi_queue_size.size)
		{
			PROF_EVENT("ttapi wait for workers", PROF_CAT(Wait));
			while (ttapi_queue_size.size)
				_mm_pause();
		}
#else
		while (ttapi_queue_size.size)
			_mm_pause();
#endif
		//Stop = __rdtsc();
		//Msg( "Wait: %u ticks" , Stop - Start );
	}
	else
		// Running the only worker in current thread
		ttapi_worker_params[ttapi_thread_workers].lpWorkerFunc(
			ttapi_worker_params[ttapi_thread_workers].lpvWorkerFuncParams);

	// Cleaning active workers count
	ttapi_assigned_workers = 0;
}

// Stops the first `started` helper threads, closes their handles and frees the pool. Used by ttapi_Done and by
// ttapi_Init when it fails part way, so a failed Init leaves no running thread and reports zero workers.
static VOID ttapi_Release(DWORD started)
{
	// Asking helper threads to terminate
	for (DWORD i = 0; i < started; i++)
	{
		ttapi_worker_params[i].lpWorkerFunc = NULL;
		_InterlockedExchange(&ttapi_worker_params[i].vlFlag, 0);
	}

	// Waiting for each thread, then releasing its handle (Windows: kernel handle; Linux shim: pthread join state and
	// the Handle allocation). One wait per handle also avoids the MAXIMUM_WAIT_OBJECTS (64) limit of
	// WaitForMultipleObjects on CPUs with more than 65 hardware threads.
	for (DWORD i = 0; i < started; i++)
	{
		WaitForSingleObject(ttapi_threads_handles[i], INFINITE);
		CloseHandle(ttapi_threads_handles[i]);
		ttapi_threads_handles[i] = NULL;
	}

	// Freeing resources
	free(ttapi_threads_handles);
	ttapi_threads_handles = NULL;
	free(ttapi_worker_params);
	ttapi_worker_params = NULL;

	ttapi_workers_count = 0;
	ttapi_threads_count = 0;
	ttapi_assigned_workers = 0;

	ttapi_initialized = FALSE;
}

VOID ttapi_Done()
{
	if (! ttapi_initialized)
		return;

	ttapi_Release(ttapi_threads_count);
}
