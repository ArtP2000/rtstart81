// rtstart81.exe - loads rtstart81.dll into the running explorer.exe and manages the settings.
//
//   rtstart81.exe            load the DLL into the explorer that owns the taskbar
//   rtstart81.exe --enable   turn the start menu on  (HKCU: AllowRTEnhancements=1, EnableStartMenu=1)
//   rtstart81.exe --disable  turn the start menu off (HKCU: EnableStartMenu=0)
//   rtstart81.exe --status   show settings and whether the DLL is loaded
//   rtstart81.exe --import <folder>   copy the RT .mui files from the expanded KB3033055 package
//   rtstart81.exe --install    start with Windows (HKCU Run: "rtstart81.exe --watch") and start watching now
//   rtstart81.exe --uninstall  remove the autostart and stop the watcher
//   rtstart81.exe --watch      stay in the background and load the DLL into every new explorer right away
//
// The exe is a GUI-subsystem program (no console window at logon); when started from a console it writes there.
//
// To unload the DLL, restart explorer.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shlwapi.h>
#include <stdio.h>

static const wchar_t c_szAdvanced[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced";

static void SetDword(const wchar_t* value, DWORD data)
{
	LSTATUS st = RegSetKeyValueW(HKEY_CURRENT_USER, c_szAdvanced, value, REG_DWORD, &data, sizeof(data));
	wprintf(L"  HKCU\\...\\Explorer\\Advanced\\%s = %lu %s\n", value, data, st == ERROR_SUCCESS ? L"" : L"(FAILED)");
}

static void PrintDword(HKEY root, const wchar_t* rootName, const wchar_t* subkey, const wchar_t* value)
{
	DWORD data = 0, cb = sizeof(data);
	if (RegGetValueW(root, subkey, value, RRF_RT_REG_DWORD, NULL, &data, &cb) == ERROR_SUCCESS)
		wprintf(L"  %s\\...\\%s = %lu\n", rootName, value, data);
	else
		wprintf(L"  %s\\...\\%s = (not set)\n", rootName, value);
}

static DWORD FindShellPid()
{
	HWND hwndTray = FindWindowW(L"Shell_TrayWnd", NULL);
	if (!hwndTray)
		return 0;
	DWORD pid = 0;
	GetWindowThreadProcessId(hwndTray, &pid);
	return pid;
}

static bool IsLoaded(DWORD pid)
{
	wchar_t name[64];
	swprintf_s(name, L"Local\\rtstart81.loaded.%lu", pid);
	HANDLE h = OpenEventW(SYNCHRONIZE, FALSE, name);
	if (!h)
		return false;
	CloseHandle(h);
	return true;
}

static bool g_quiet; // --watch: no output

#define LOGOUT(...) do { if (!g_quiet) wprintf(__VA_ARGS__); } while (0)

static int Inject()
{
	wchar_t dllPath[MAX_PATH];
	GetModuleFileNameW(NULL, dllPath, ARRAYSIZE(dllPath));
	PathRemoveFileSpecW(dllPath);
	PathAppendW(dllPath, L"rtstart81.dll");
	if (GetFileAttributesW(dllPath) == INVALID_FILE_ATTRIBUTES)
	{
		LOGOUT(L"rtstart81.dll not found next to the exe: %s\n", dllPath);
		return 1;
	}

	// explorer may still be starting (e.g. when run from the Run key at logon)
	DWORD pid = 0;
	for (int i = 0; i < 60 && !(pid = FindShellPid()); i++)
		Sleep(500);
	if (!pid)
	{
		LOGOUT(L"The taskbar (Shell_TrayWnd) was not found - is explorer running?\n");
		return 1;
	}
	if (IsLoaded(pid))
	{
		LOGOUT(L"Already loaded into explorer (pid %lu).\n", pid);
		return 0;
	}

	HANDLE hProcess = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ, FALSE, pid);
	if (!hProcess)
	{
		LOGOUT(L"OpenProcess(%lu) failed: %lu\n", pid, GetLastError());
		return 1;
	}

	int rc = 1;
	SIZE_T cb = (wcslen(dllPath) + 1) * sizeof(wchar_t);
	void* remote = VirtualAllocEx(hProcess, NULL, cb, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	if (remote && WriteProcessMemory(hProcess, remote, dllPath, cb, NULL))
	{
		// kernel32 is mapped at the same address in every process of a session
		auto pfnLoadLibrary = (LPTHREAD_START_ROUTINE)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
		HANDLE hThread = CreateRemoteThread(hProcess, NULL, 0, pfnLoadLibrary, remote, 0, NULL);
		if (hThread)
		{
			WaitForSingleObject(hThread, 15000);
			DWORD exitCode = 0;
			GetExitCodeThread(hThread, &exitCode);
			CloseHandle(hThread);
			if (exitCode)
			{
				LOGOUT(L"Loaded into explorer (pid %lu). Log: %%LOCALAPPDATA%%\\rtstart81\\rtstart81.log\n", pid);
				rc = 0;
			}
			else
				LOGOUT(L"LoadLibrary failed inside explorer (pid %lu).\n", pid);
		}
		else
			LOGOUT(L"CreateRemoteThread failed: %lu\n", GetLastError());
	}
	else
		LOGOUT(L"Could not write into explorer's memory: %lu\n", GetLastError());

	if (remote)
		VirtualFreeEx(hProcess, remote, 0, MEM_RELEASE);
	CloseHandle(hProcess);
	return rc;
}

// Copies the RT explorer.exe.mui / twinui.dll.mui / shell32.dll.mui files of every language from a folder with the expanded
// KB3033055 package (component folders like "arm_microsoft-windows-explorer.resources_31bf3856ad364e35_
// 6.3.9600.18010_ru-ru_<hash>") to <exe dir>\rt\<locale>\. These files are the user's own copy; they are not
// part of rtstart81.
static int ImportRtResources(const wchar_t* source)
{
	wchar_t dest[MAX_PATH];
	GetModuleFileNameW(NULL, dest, ARRAYSIZE(dest));
	PathRemoveFileSpecW(dest);
	PathAppendW(dest, L"rt");
	CreateDirectoryW(dest, NULL);

	// subdir: where under rt\ the file goes; a localized component goes to rt\[subdir\]<locale>\file
	struct { const wchar_t* component; const wchar_t* file; const wchar_t* subdir; bool localized; } wanted[] = {
		{ L"microsoft-windows-explorer.resources_", L"explorer.exe.mui", L"", true },
		{ L"microsoft-windows-twinui.resources_", L"twinui.dll.mui", L"", true },
		{ L"microsoft-windows-shell32.resources_", L"shell32.dll.mui", L"", true },
		{ L"microsoft-windows-aero_", L"aero.msstyles", L"theme", false },
		{ L"microsoft-windows-aero.resources_", L"aero.msstyles.mui", L"theme", true },
		{ L"microsoft-windows-ui-search_", L"windows.ui.search.pri", L"search", false },
		{ L"microsoft-windows-ui-search.resources_", L"windows.ui.search.{locale}.pri", L"search", true },
	};

	wchar_t pattern[MAX_PATH];
	lstrcpynW(pattern, source, ARRAYSIZE(pattern));
	PathAppendW(pattern, L"*");
	WIN32_FIND_DATAW fd;
	HANDLE hFind = FindFirstFileW(pattern, &fd);
	if (hFind == INVALID_HANDLE_VALUE)
	{
		wprintf(L"Cannot read %s\n", source);
		return 1;
	}

	int copied = 0;
	do
	{
		if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
			continue;
		for (auto& w : wanted)
		{
			if (!StrStrIW(fd.cFileName, w.component))
				continue;

			// locale of a localized component: ..._<version>_<locale>_<hash>, the second to last '_' field
			wchar_t locale[LOCALE_NAME_MAX_LENGTH] = L"";
			if (w.localized)
			{
				wchar_t name[MAX_PATH];
				lstrcpynW(name, fd.cFileName, ARRAYSIZE(name));
				wchar_t* last = wcsrchr(name, L'_');
				if (!last)
					continue;
				*last = 0;
				wchar_t* loc = wcsrchr(name, L'_');
				if (!loc || lstrlenW(loc + 1) < 2 || !wcschr(loc + 1, L'-'))
					continue;
				lstrcpynW(locale, loc + 1, ARRAYSIZE(locale));
			}

			wchar_t file[MAX_PATH];
			lstrcpynW(file, w.file, ARRAYSIZE(file));
			bool localeInName = false;
			if (wchar_t* ph = StrStrW(file, L"{locale}"))
			{
				wchar_t tail[MAX_PATH];
				lstrcpynW(tail, ph + 8, ARRAYSIZE(tail));
				*ph = 0;
				StrCatBuffW(file, locale, ARRAYSIZE(file));
				StrCatBuffW(file, tail, ARRAYSIZE(file));
				localeInName = true;
			}

			wchar_t src[MAX_PATH], dstDir[MAX_PATH], dst[MAX_PATH];
			lstrcpynW(src, source, ARRAYSIZE(src));
			PathAppendW(src, fd.cFileName);
			PathAppendW(src, file);
			if (GetFileAttributesW(src) == INVALID_FILE_ATTRIBUTES)
				continue;

			lstrcpynW(dstDir, dest, ARRAYSIZE(dstDir));
			if (*w.subdir)
			{
				PathAppendW(dstDir, w.subdir);
				CreateDirectoryW(dstDir, NULL);
			}
			if (w.localized && !localeInName)
			{
				PathAppendW(dstDir, locale);
				CreateDirectoryW(dstDir, NULL);
			}
			lstrcpynW(dst, dstDir, ARRAYSIZE(dst));
			PathAppendW(dst, file);
			if (CopyFileW(src, dst, FALSE))
				copied++;
		}
	} while (FindNextFileW(hFind, &fd));
	FindClose(hFind);

	wprintf(L"Imported %d RT resource files into %s\n", copied, dest);
	if (!copied)
	{
		wprintf(L"Nothing found. Point --import at the folder with the expanded KB3033055 package\n"
			L"(the one containing arm_microsoft-windows-explorer.resources_* folders).\n");
		return 1;
	}
	wprintf(L"Restart explorer and run rtstart81.exe for the change to take effect.\n");
	return 0;
}

static const wchar_t c_szRun[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t c_szStopEvent[] = L"Local\\rtstart81.watch.stop";
static const wchar_t c_szWatchMutex[] = L"Local\\rtstart81.watch";

// Background mode: whenever explorer (re)starts, load the DLL as soon as the taskbar exists - early enough for
// everything twinui sets up shortly after startup.
static int Watch()
{
	g_quiet = true;
	HANDLE mutex = CreateMutexW(NULL, FALSE, c_szWatchMutex);
	if (mutex && GetLastError() == ERROR_ALREADY_EXISTS)
		return 0; // already watching
	HANDLE stop = CreateEventW(NULL, TRUE, FALSE, c_szStopEvent);
	DWORD failedPid = 0, failedTick = 0;
	for (;;)
	{
		if (stop && WaitForSingleObject(stop, 250) == WAIT_OBJECT_0)
			break;
		DWORD pid = FindShellPid();
		if (!pid || IsLoaded(pid))
			continue;
		if (pid == failedPid && GetTickCount() - failedTick < 10000)
			continue;
		if (Inject() != 0)
		{
			failedPid = pid;
			failedTick = GetTickCount();
		}
	}
	return 0;
}

static int Install(bool install)
{
	wchar_t exe[MAX_PATH], cmd[MAX_PATH + 16];
	GetModuleFileNameW(NULL, exe, ARRAYSIZE(exe));
	if (install)
	{
		wsprintfW(cmd, L"\"%s\" --watch", exe);
		LSTATUS st = RegSetKeyValueW(HKEY_CURRENT_USER, c_szRun, L"rtstart81", REG_SZ, cmd, (lstrlenW(cmd) + 1) * sizeof(wchar_t));
		wprintf(L"Autostart %s: HKCU\\...\\Run\\rtstart81 = %s\n", st == ERROR_SUCCESS ? L"on" : L"FAILED", cmd);
		STARTUPINFOW si = { sizeof(si) };
		PROCESS_INFORMATION pi;
		if (CreateProcessW(exe, cmd, NULL, NULL, FALSE, DETACHED_PROCESS, NULL, NULL, &si, &pi))
		{
			CloseHandle(pi.hThread);
			CloseHandle(pi.hProcess);
			wprintf(L"Watcher started.\n");
		}
		return st == ERROR_SUCCESS ? 0 : 1;
	}
	RegDeleteKeyValueW(HKEY_CURRENT_USER, c_szRun, L"rtstart81");
	if (HANDLE stop = OpenEventW(EVENT_MODIFY_STATE, FALSE, c_szStopEvent))
	{
		SetEvent(stop);
		CloseHandle(stop);
	}
	wprintf(L"Autostart off, watcher stopped. (The DLL stays in the running explorer until it restarts.)\n");
	return 0;
}

int wmain(int argc, wchar_t** argv)
{
	if (argc > 1 && !lstrcmpiW(argv[1], L"--watch"))
		return Watch();

	// GUI-subsystem exe: write to the console we were started from, if any
	if (AttachConsole(ATTACH_PARENT_PROCESS))
	{
		FILE* f;
		_wfreopen_s(&f, L"CONOUT$", L"w", stdout);
		_wfreopen_s(&f, L"CONOUT$", L"w", stderr);
		wprintf(L"\n");
	}

	if (argc > 1 && !lstrcmpiW(argv[1], L"--install"))
		return Install(true);
	if (argc > 1 && !lstrcmpiW(argv[1], L"--uninstall"))
		return Install(false);
	if (argc > 2 && !lstrcmpiW(argv[1], L"--import"))
		return ImportRtResources(argv[2]);

	if (argc > 1 && !lstrcmpiW(argv[1], L"--enable"))
	{
		wprintf(L"Start menu: ON\n");
		SetDword(L"AllowRTEnhancements", 1);
		SetDword(L"EnableStartMenu", 1);
		return 0;
	}
	if (argc > 1 && !lstrcmpiW(argv[1], L"--disable"))
	{
		wprintf(L"Start menu: OFF\n");
		SetDword(L"EnableStartMenu", 0);
		return 0;
	}
	if (argc > 1 && !lstrcmpiW(argv[1], L"--status"))
	{
		PrintDword(HKEY_LOCAL_MACHINE, L"HKLM", c_szAdvanced, L"AllowRTEnhancements");
		PrintDword(HKEY_CURRENT_USER, L"HKCU", c_szAdvanced, L"AllowRTEnhancements");
		PrintDword(HKEY_CURRENT_USER, L"HKCU", c_szAdvanced, L"EnableStartMenu");
		DWORD pid = FindShellPid();
		wprintf(L"  explorer pid %lu: rtstart81 %s\n", pid, pid && IsLoaded(pid) ? L"loaded" : L"not loaded");
		wchar_t run[MAX_PATH + 16] = L"";
		DWORD cb = sizeof(run);
		bool autostart = RegGetValueW(HKEY_CURRENT_USER, c_szRun, L"rtstart81", RRF_RT_REG_SZ, NULL, run, &cb) == ERROR_SUCCESS;
		HANDLE watcher = OpenMutexW(SYNCHRONIZE, FALSE, c_szWatchMutex);
		wprintf(L"  autostart: %s, watcher: %s\n", autostart ? L"on" : L"off", watcher ? L"running" : L"not running");
		if (watcher)
			CloseHandle(watcher);
		return 0;
	}
	if (argc > 1)
	{
		wprintf(L"usage: rtstart81 [--enable | --disable | --status | --install | --uninstall | --import <folder>]\n");
		return 2;
	}
	return Inject();
}
