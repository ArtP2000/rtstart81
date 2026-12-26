#include "common.h"

// Input routing for start menu mode, done with low-level hooks on a dedicated thread.
//
// Start button: with the taskbar at the bottom the button sits in the immersive hot corner. Clicks on the start
//   button are taken before anyone else sees them (neither the hot corner nor the open menu's light dismiss gets
//   them) and toggle the menu on release.
//
// Windows key: normally routed like on RT - twinui's CImmersiveLauncher::ShowStartView sends it to the tray as
//   message 0x568 (launcher.cpp), which also covers the Start charm and the hot corner. Only if that hook could
//   not be installed, a low-level keyboard hook takes the lone Windows key instead (the Classic Shell technique:
//   a dummy key is injected while Win is down, so the shell treats it as a combination). Its limit: Windows 8
//   does not pass input to low-level hooks while the Start screen or the hot corner has it.
//
// Input is left to the system while an immersive (Metro) app is in the foreground.

const WORD c_vkDummy = 0xE8; // unassigned virtual key

static HHOOK g_kbdHook;
static HHOOK g_mouseHook;
static bool g_winDown;
static bool g_winCombo;
static bool g_startButtonPressed;

static bool ForegroundIsImmersive()
{
	HWND hwnd = GetForegroundWindow();
	if (!hwnd)
		return false;
	wchar_t cls[64] = { 0 };
	GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
	return lstrcmpW(cls, L"Windows.UI.Core.CoreWindow") == 0 || lstrcmpW(cls, L"ImmersiveLauncher") == 0;
}

static void RequestStartMenu()
{
	HWND hwndTray = StartMenu_GetTrayWindow();
	if (hwndTray)
		PostMessageW(hwndTray, WM_COMMAND, c_cmdShowStartMenu, 0);
}

static void ToggleStartMenu(const wchar_t* source)
{
	if (StartMenu_IsMenuOpen())
	{
		Log(L"%s -> close start menu", source);
		StartMenu_CloseMenu();
	}
	else
	{
		Log(L"%s -> start menu", source);
		RequestStartMenu();
	}
}

static LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wParam, LPARAM lParam)
{
	if (code == HC_ACTION)
	{
		auto k = (KBDLLHOOKSTRUCT*)lParam;
		if (k->dwExtraInfo != c_rtstartInputTag) // our own injected keys pass
		{
			bool down = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
			bool isWin = (k->vkCode == VK_LWIN || k->vkCode == VK_RWIN);

			if (isWin && down)
			{
				if (!g_winDown)
				{
					g_winDown = true;
					g_winCombo = false;
				}
			}
			else if (isWin && !down)
			{
				bool lone = g_winDown && !g_winCombo;
				g_winDown = false;

				if (lone && !ForegroundIsImmersive() && StartMenu_IsMenuModeActive() && StartMenu_GetTrayWindow())
				{
					// dummy key down/up while Win is still held, then the real Win up (all injected)
					INPUT in[3] = {};
					in[0].type = in[1].type = in[2].type = INPUT_KEYBOARD;
					in[0].ki.wVk = c_vkDummy;
					in[1].ki.wVk = c_vkDummy;
					in[1].ki.dwFlags = KEYEVENTF_KEYUP;
					in[2].ki.wVk = (WORD)k->vkCode;
					in[2].ki.dwFlags = KEYEVENTF_KEYUP | KEYEVENTF_EXTENDEDKEY;
					in[0].ki.dwExtraInfo = in[1].ki.dwExtraInfo = in[2].ki.dwExtraInfo = c_rtstartInputTag;
					SendInput(ARRAYSIZE(in), in, sizeof(INPUT));

					ToggleStartMenu(L"Windows key");
					return 1; // swallow the original Win up; the injected one replaces it
				}
			}
			else if (down && g_winDown)
			{
				g_winCombo = true;
			}
		}
	}
	return CallNextHookEx(g_kbdHook, code, wParam, lParam);
}

static bool PointOnStartButton(POINT pt)
{
	HWND hwndStart = StartMenu_GetStartButtonWindow();
	if (!hwndStart || !IsWindowVisible(hwndStart))
		return false;
	RECT rc;
	return GetWindowRect(hwndStart, &rc) && PtInRect(&rc, pt);
}

static LRESULT CALLBACK LowLevelMouseProc(int code, WPARAM wParam, LPARAM lParam)
{
	if (code == HC_ACTION && (wParam == WM_LBUTTONDOWN || wParam == WM_LBUTTONUP))
	{
		auto m = (MSLLHOOKSTRUCT*)lParam;
		if (m->dwExtraInfo != c_rtstartInputTag)
		{
			if (wParam == WM_LBUTTONDOWN)
			{
				if (PointOnStartButton(m->pt) && !ForegroundIsImmersive() && StartMenu_IsMenuModeActive())
				{
					g_startButtonPressed = true;
					return 1;
				}
			}
			else if (g_startButtonPressed)
			{
				g_startButtonPressed = false;
				if (PointOnStartButton(m->pt))
					ToggleStartMenu(L"start button click");
				return 1;
			}
		}
	}
	return CallNextHookEx(g_mouseHook, code, wParam, lParam);
}

static DWORD g_hookThreadId;
const UINT c_msgDropKeyboardHook = WM_APP + 1;

// The launcher hook (launcher.cpp) took over the Windows key: the keyboard hook is no longer needed
void Input_StopWinKeyHook()
{
	if (g_hookThreadId)
		PostThreadMessageW(g_hookThreadId, c_msgDropKeyboardHook, 0, 0);
}

static DWORD WINAPI HookThread(LPVOID param)
{
	bool handleWinKey = param != nullptr;
	HMODULE hSelf = NULL;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		(LPCWSTR)&HookThread, &hSelf);

	if (handleWinKey)
		g_kbdHook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, hSelf, 0);
	g_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, LowLevelMouseProc, hSelf, 0);
	Log(L"input hooks: keyboard %s, mouse %s", handleWinKey ? (g_kbdHook ? L"ok" : L"FAILED") : L"not needed",
		g_mouseHook ? L"ok" : L"FAILED");
	if (!g_kbdHook && !g_mouseHook)
		return 1;

	// low-level hooks are serviced through this thread's message loop
	MSG msg;
	while (GetMessageW(&msg, NULL, 0, 0) > 0)
	{
		if (msg.hwnd == NULL && msg.message == c_msgDropKeyboardHook)
		{
			if (g_kbdHook)
			{
				UnhookWindowsHookEx(g_kbdHook);
				g_kbdHook = NULL;
				Log(L"input hooks: keyboard hook removed (the launcher routes the Windows key)");
			}
			continue;
		}
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
	if (g_kbdHook)
		UnhookWindowsHookEx(g_kbdHook);
	if (g_mouseHook)
		UnhookWindowsHookEx(g_mouseHook);
	return 0;
}

bool Input_Start(bool handleWinKey)
{
	HANDLE h = CreateThread(NULL, 0, HookThread, handleWinKey ? (LPVOID)1 : nullptr, 0, &g_hookThreadId);
	if (!h)
		return false;
	CloseHandle(h);
	return true;
}
