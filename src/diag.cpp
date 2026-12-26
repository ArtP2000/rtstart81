#include "common.h"
#include <tlhelp32.h>
#include <stdio.h>

// Diagnostics: stack traces of all threads of the process, written to the log (module+offset per frame).
// Used by the watchdog around experimental calls that may block (e.g. the immersive search pane).

static void FormatAddress(DWORD64 pc, wchar_t* out, size_t cch)
{
	HMODULE mod = NULL;
	wchar_t name[MAX_PATH] = L"?";
	if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)pc, &mod))
	{
		GetModuleFileNameW(mod, name, ARRAYSIZE(name));
		swprintf_s(out, cch, L"%s+0x%IX", PathFindFileNameW(name), (size_t)(pc - (DWORD64)mod));
	}
	else
		swprintf_s(out, cch, L"%016I64X", pc);
}

static void DumpThread(DWORD tid)
{
	HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
	if (!h)
		return;
	if (SuspendThread(h) == (DWORD)-1)
	{
		CloseHandle(h);
		return;
	}
	CONTEXT ctx = {};
	ctx.ContextFlags = CONTEXT_FULL;
	wchar_t line[4096] = L"";
	if (GetThreadContext(h, &ctx))
	{
		for (int frame = 0; frame < 24 && ctx.Rip; frame++)
		{
			wchar_t one[MAX_PATH];
			FormatAddress(ctx.Rip, one, ARRAYSIZE(one));
			wcscat_s(line, L" ");
			wcscat_s(line, one);

			DWORD64 imageBase = 0;
			PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &imageBase, NULL);
			if (!fn)
			{
				// leaf function: return address is at [rsp]
				ctx.Rip = *(DWORD64*)ctx.Rsp;
				ctx.Rsp += 8;
				continue;
			}
			void* handlerData = nullptr;
			DWORD64 establisher = 0;
			RtlVirtualUnwind(UNW_FLAG_NHANDLER, imageBase, ctx.Rip, fn, &ctx, &handlerData, &establisher, NULL);
		}
	}
	ResumeThread(h);
	CloseHandle(h);
	Log(L"  thread %lu:%s", tid, line);
}

void Diag_DumpAllThreads(const wchar_t* reason)
{
	Log(L"==== thread dump: %s", reason);
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
	if (snap == INVALID_HANDLE_VALUE)
		return;
	THREADENTRY32 te = { sizeof(te) };
	DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
	for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te))
	{
		if (te.th32OwnerProcessID == pid && te.th32ThreadID != self)
			DumpThread(te.th32ThreadID);
	}
	CloseHandle(snap);
	Log(L"==== end of thread dump");
}

// Watchdog: Diag_Arm(name, ms) before a call that might block, Diag_Disarm() after it. If the call doesn't
// return in time, all threads are dumped once.
static volatile LONG g_armed;
static volatile DWORD g_deadline;
static const wchar_t* volatile g_what;

static DWORD WINAPI WatchdogThread(LPVOID)
{
	// on demand: SetEvent("Local\rtstart81.dump.<pid>") dumps all threads
	wchar_t name[64];
	wsprintfW(name, L"Local\\rtstart81.dump.%lu", GetCurrentProcessId());
	HANDLE dumpEvent = CreateEventW(NULL, FALSE, FALSE, name);
	for (;;)
	{
		if (dumpEvent && WaitForSingleObject(dumpEvent, 250) == WAIT_OBJECT_0)
			Diag_DumpAllThreads(L"requested");
		else if (!dumpEvent)
			Sleep(250);
		if (g_armed && (LONG)(GetTickCount() - g_deadline) > 0)
		{
			InterlockedExchange(&g_armed, 0);
			Diag_DumpAllThreads(g_what);
		}
	}
}

void Diag_Start()
{
	static bool started;
	if (!started)
	{
		started = true;
		if (HANDLE h = CreateThread(NULL, 0, WatchdogThread, NULL, 0, NULL))
			CloseHandle(h);
	}
}

void Diag_Arm(const wchar_t* what, DWORD ms)
{
	Diag_Start();
	g_what = what;
	g_deadline = GetTickCount() + ms;
	InterlockedExchange(&g_armed, 1);
}

void Diag_Disarm()
{
	InterlockedExchange(&g_armed, 0);
}

// Logs the files mapped into the process whose path contains `filter`
#include <psapi.h>
void Diag_ListMappedFiles(const wchar_t* filter)
{
	BYTE* p = nullptr;
	MEMORY_BASIC_INFORMATION mbi;
	void* lastBase = nullptr;
	while (VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi))
	{
		if (mbi.Type == MEM_MAPPED && mbi.AllocationBase != lastBase)
		{
			lastBase = mbi.AllocationBase;
			wchar_t name[MAX_PATH];
			if (GetMappedFileNameW(GetCurrentProcess(), mbi.AllocationBase, name, ARRAYSIZE(name)) && StrStrIW(name, filter))
				Log(L"mapped: %p %s", mbi.AllocationBase, name);
		}
		p = (BYTE*)mbi.BaseAddress + mbi.RegionSize;
	}
}
