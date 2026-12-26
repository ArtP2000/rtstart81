#include "common.h"

// rtstart81.dll - loaded into the running explorer.exe by rtstart81.exe.
// All work happens on a separate thread, outside of the loader lock.

static DWORD WINAPI InitThread(LPVOID)
{
	wchar_t exe[MAX_PATH];
	GetModuleFileNameW(NULL, exe, ARRAYSIZE(exe));
	Log(L"---- rtstart81 loaded into %s (pid %lu)", exe, GetCurrentProcessId());

	Diag_Start();
	if (!StartMenu_Install())
		return 1;

	// The Windows key goes through twinui's launcher (as on RT). Until that hook is in place - it waits for the
	// immersive shell to finish starting - a low-level keyboard hook handles it.
	Input_Start(true);
	if (Launcher_Install())
		Input_StopWinKeyHook();
	return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID)
{
	if (reason == DLL_PROCESS_ATTACH)
	{
		DisableThreadLibraryCalls(hModule);

		// refuse to initialise twice in the same explorer (rtstart81.exe run again)
		wchar_t name[64];
		wsprintfW(name, L"Local\\rtstart81.loaded.%lu", GetCurrentProcessId());
		HANDLE hMarker = CreateEventW(NULL, TRUE, TRUE, name); // intentionally kept open for the process lifetime
		if (hMarker && GetLastError() == ERROR_ALREADY_EXISTS)
		{
			CloseHandle(hMarker);
			return TRUE;
		}

		// pin the DLL: hooks point into it, it must never be unloaded while explorer runs
		HMODULE pinned;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR)&InitThread, &pinned);

		HANDLE h = CreateThread(NULL, 0, InitThread, NULL, 0, NULL);
		if (h)
			CloseHandle(h);
	}
	return TRUE;
}
