#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <shlwapi.h>
#include <objbase.h>

// Logging (file in %LOCALAPPDATA%\rtstart81\rtstart81.log + OutputDebugString)
void Log(const wchar_t* fmt, ...);

// RT 8.1 Update 3 settings semantics (see settings.cpp)
bool Settings_IsStartMenuEnabled();

// Windows key and start button input -> start menu (input.cpp)
bool Input_Start(bool handleWinKey);
void Input_StopWinKeyHook();

// Explorer hooks (startmenu.cpp)
bool StartMenu_Install();
bool StartMenu_IsMenuModeActive();
HWND StartMenu_GetTrayWindow();
HWND StartMenu_GetStartButtonWindow();
bool StartMenu_IsMenuOpen();
bool Resources_SearchAvailable();
bool StartMenu_IsSearchViewOpen();
bool StartMenu_JustDismissed();
HWND StartMenu_GetMenuWindow();
bool StartMenu_CloseMenu();
const ULONG_PTR c_rtstartInputTag = 0x52545338; // dwExtraInfo of input we inject ourselves

// Missing RT resources served from the user's RT explorer.exe.mui (resources.cpp)
void Resources_Install();
HMODULE Resources_GetRtMui();
HMODULE Resources_GetRtTwinuiMui();

// User tile in the menu header adapted like the ARM twinui does (usertile.cpp); hooks enabled by the caller
bool UserTile_Install(BYTE* base);

// "Start menu" tab in the taskbar properties (propsheet.cpp); hooks are enabled by the caller
bool PropSheet_Install(BYTE* base);

// Diagnostic tracing of the menu construction path (trace.cpp)
void Trace_Install(BYTE* base);
bool Launcher_Install();
void Pin_Install(BYTE* base);
void Tiles_Install();
void* PatchImport(HMODULE module, const char* name, void* replacement); // IAT patch by name, returns the old target
void Tiles_InstallDiagnostics(BYTE* twinui);
void Diag_DumpAllThreads(const wchar_t* reason);
void Diag_Start();
void Diag_Arm(const wchar_t* what, DWORD ms);
void Diag_Disarm();
void Diag_ListMappedFiles(const wchar_t* filter);

// WM_COMMAND id that makes the tray run CTray::_ToolbarMenu -> CPearl::DisplayStartMenu
const WPARAM c_cmdShowStartMenu = 0x132;

template <class T> inline void SafeRelease(T** pp)
{
	if (*pp)
	{
		(*pp)->Release();
		*pp = nullptr;
	}
}
