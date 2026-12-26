#include "common.h"
#include "MinHook.h"
#include <shlobj.h>
#include <dwmapi.h>

// ---------------------------------------------------------------------------------------------
// Target build
//
// All addresses below are RVAs inside explorer.exe 6.3.9600.18460 (x64), identified by its PDB
// signature. They were taken from Microsoft's public symbols for that exact binary. If the running
// explorer.exe has a different PDB signature, nothing is hooked.
// ---------------------------------------------------------------------------------------------
static const GUID  c_explorerPdbGuid = { 0x1DEAE52F, 0xDCC8, 0x498F, { 0x84, 0xB7, 0x14, 0x87, 0x4B, 0x09, 0x30, 0xBB } };
static const DWORD c_explorerPdbAge = 2;

namespace rva
{
	const DWORD CPearl_BuildStartMenu = 0x000FCC1C;
	const DWORD CPearl_CloseStartMenu = 0x000FCC6C;
	const DWORD CPearl_IsStartMenuOpen = 0x000FD178;
	const DWORD CPearl_ShowStartPage = 0x000FD36C;
	const DWORD CPearl_IsBottomCornerPosition = 0x00018030;
	const DWORD CDesktopHost_InitializeSearchPane = 0x0010FB60;
	const DWORD CDesktopHost_AcquireSearchServices = 0x0010D1E0;
	const DWORD CTray_ToolbarMenu = 0x000D9F90;
	const DWORD CTray_Command = 0x000D6500;
	const DWORD DesktopV2_Create = 0x00113CB8;
	const DWORD DesktopV2_Build = 0x00113C98;
	const DWORD v_hwndTray = 0x001A7138;
	const DWORD c_tray = 0x001A7660;
}

// Layout facts (x64), cross-checked against the ARM build:
//   CTray contains its CPearl at +0x428 (CTray::_Command / _ToolbarMenu: "lea rcx,[tray+428h]")
//   CPearl +0x10 : IUnknown used as the menu's site     (ARM +0x08; CPearl::UnlockStartPane(this+0x10))
//   CPearl +0xA0 : menu popup interface {3e558c9e-...}  (ARM +0x70; Close/Destroy/IsStartMenuOpen)
//   CPearl +0xA8 : IMenuBand                            (ARM +0x74)
//   CPearl +0xB0 : IUnknown of the desktop host         (ARM +0x78)
//   CPearl +0x08 : HWND of the start button            (CPearl::_OnLButtonUp: GetCapture() == [pearl+8])
const size_t c_offPearlInTray = 0x428;
const size_t c_offPearlHwnd = 0x08;
const size_t c_offPearlSite = 0x10;
const size_t c_offPearlMenuPopup = 0xA0;
const size_t c_offPearlMenuBand = 0xA8;
const size_t c_offPearlHostUnk = 0xB0;

static const GUID c_IID_StartMenuPopup = { 0x3e558c9e, 0x4da7, 0x4129, { 0x8c, 0x7b, 0xf6, 0xb3, 0x36, 0x87, 0x9f, 0x2d } };

typedef void(__fastcall* BuildStartMenu_t)(BYTE* pearl);
typedef void(__fastcall* CloseStartMenu_t)(BYTE* pearl);
typedef bool(__fastcall* IsStartMenuOpen_t)(BYTE* pearl);
typedef HRESULT(__fastcall* ShowStartPage_t)(BYTE* pearl);
typedef INT_PTR(__fastcall* ToolbarMenu_t)(BYTE* tray);
typedef bool(__fastcall* IsBottomCornerPosition_t)(BYTE* pearl);
typedef HRESULT(__fastcall* DesktopV2_Create_t)(IUnknown** ppMenuPopup, IUnknown** ppMenuBand, void** ppHost, IUnknown** ppHostUnk, HWND hwndTray);
typedef HRESULT(__fastcall* DesktopV2_Build_t)(void* host, int flags);

static BYTE* g_base;
static BuildStartMenu_t g_BuildStartMenu;     // trampoline
static ShowStartPage_t g_ShowStartPage;       // trampoline
static ToolbarMenu_t g_ToolbarMenu;           // trampoline
static IsBottomCornerPosition_t g_IsBottomCornerPosition; // trampoline
static CloseStartMenu_t g_CloseStartMenu;
static IsStartMenuOpen_t g_IsStartMenuOpen;

// The CDesktopHost of the menu we built.
static BYTE* volatile g_menuHost;

// Closing the menu.
// CDesktopHost::_OnDismiss hides the menu through the immersive light-dismiss service (ILightDismissProvider)
// and DWM cloaking. Calling it synchronously from inside another tray handler (IMenuPopup::OnSelect,
// CPearl::CloseStartMenu from CTray::_Command) blocks inside that service. The menu window's own WM_CLOSE
// handler calls _OnDismiss from its message loop, the same context as a click outside the menu, so the menu is
// closed by posting WM_CLOSE to it.
// Whether the menu is open is read from its window (class DV2ControlHost, on the tray thread): visible and not
// cloaked. _OnDismiss is still hooked to know when the menu was last closed.
const DWORD c_rvaDesktopHost_OnDismiss = 0x00111090;
typedef void(__fastcall* OnDismiss_t)(BYTE* host, int flags);
static OnDismiss_t g_OnDismiss;
static volatile DWORD g_lastDismissTick;

static void __fastcall Hook_OnDismiss(BYTE* host, int flags)
{
	g_lastDismissTick = GetTickCount();
	g_OnDismiss(host, flags);
}

static BOOL CALLBACK FindMenuWindowProc(HWND hwnd, LPARAM lParam)
{
	wchar_t cls[32];
	if (GetClassNameW(hwnd, cls, ARRAYSIZE(cls)) && lstrcmpW(cls, L"DV2ControlHost") == 0)
	{
		*(HWND*)lParam = hwnd;
		return FALSE;
	}
	return TRUE;
}

HWND StartMenu_GetMenuWindow()
{
	static HWND s_hwnd;
	if (s_hwnd && IsWindow(s_hwnd))
		return s_hwnd;
	s_hwnd = NULL;
	HWND tray = StartMenu_GetTrayWindow();
	if (!tray)
		return NULL;
	HWND found = NULL;
	EnumThreadWindows(GetWindowThreadProcessId(tray, NULL), FindMenuWindowProc, (LPARAM)&found);
	s_hwnd = found;
	return found;
}

bool StartMenu_IsMenuOpen()
{
	HWND hwnd = StartMenu_GetMenuWindow();
	if (!hwnd || !IsWindowVisible(hwnd))
		return StartMenu_IsSearchViewOpen();
	DWORD cloaked = 0;
	if (SUCCEEDED(DwmGetWindowAttribute(hwnd, 14 /*DWMWA_CLOAKED*/, &cloaked, sizeof(cloaked))) && cloaked)
		return StartMenu_IsSearchViewOpen(); // the search view stands in for the (cloaked) menu while it's shown
	return true;
}

bool StartMenu_CloseMenu()
{
	HWND hwnd = StartMenu_GetMenuWindow();
	if (!hwnd)
		return false;
	g_lastDismissTick = GetTickCount();
	// search view shown: deactivating it makes explorer dismiss the whole menu (StartMenuXAMLView activation 2)
	if (StartMenu_IsSearchViewOpen() && SetForegroundWindow(hwnd))
		return true;
	return PostMessageW(hwnd, WM_CLOSE, 0, 0) != FALSE;
}

static void DismissStartMenu(BYTE*)
{
	Log(L"dismiss: WM_CLOSE to the menu window");
	StartMenu_CloseMenu();
}

// GetStartMenuColor - background colour of the menu (CDesktopHost::_ImmersiveColorChanged puts it into the
// window's accent policy). Stock x64: OverrideColor or the immersive (Start screen) colour.
// RT 8.1 Update 3 (ARM shell32 CDesktopBrowser::_EnsureImmersiveColorIfNoAutoColor): with the menu enabled and no
// custom Start colours, the immersive background becomes the DWM colorization colour (not blended with the
// intensity) passed through StartMenuColor::ApplyLuminanceCap: in HLS, luminance above 35% is lowered to 35%,
// hue and saturation are kept. The menu takes that colour. Returned as 0xAABBGGRR.
const DWORD c_rvaGetStartMenuColor = 0x0016DD38;
typedef HRESULT(__fastcall* GetStartMenuColor_t)(DWORD* color);
static GetStartMenuColor_t g_GetStartMenuColor;
static volatile DWORD g_appliedMenuColor; // last colour put into the menu window's accent (background)
static bool g_inImmersiveColorChanged;     // tray thread

// CDesktopHost::_ImmersiveColorChanged - the only place that puts GetStartMenuColor into the window background
// (the panes also ask for the colour when they paint, so GetStartMenuColor alone doesn't say what's applied)
const DWORD c_rvaDesktopHost_ImmersiveColorChanged = 0x0010F630;
typedef void(__fastcall* ImmersiveColorChanged_t)(BYTE* host);
static ImmersiveColorChanged_t g_ImmersiveColorChanged;

static void __fastcall Hook_ImmersiveColorChanged(BYTE* host)
{
	g_inImmersiveColorChanged = true;
	g_ImmersiveColorChanged(host);
	g_inImmersiveColorChanged = false;
}

static bool MenuModeActive();

static bool IsHighContrastOn()
{
	HIGHCONTRASTW hc = { sizeof(hc) };
	return SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(hc), &hc, 0) && (hc.dwFlags & HCF_HIGHCONTRASTON);
}

static bool GetWindowFrameColor(DWORD* abgr)
{
	DWORD color = 0, cb = sizeof(DWORD); // 0xAARRGGBB
	if (SHRegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\DWM", L"ColorizationColor", SRRF_RT_REG_DWORD, NULL, &color, &cb) != ERROR_SUCCESS)
	{
		BOOL opaque;
		if (FAILED(DwmGetColorizationColor(&color, &opaque)))
			return false;
	}
	COLORREF rgb = RGB((color >> 16) & 0xFF, (color >> 8) & 0xFF, color & 0xFF);

	// StartMenuColor::ApplyLuminanceCap
	WORD hue = 0, lum = 0, sat = 0;
	ColorRGBToHLS(rgb, &hue, &lum, &sat);
	if (MulDiv(lum, 100, 240) > 35)
		lum = (WORD)MulDiv(35, 240, 100);
	rgb = ColorHLSToRGB(hue, lum, sat);

	*abgr = 0xFF000000 | rgb; // COLORREF is 0x00BBGGRR
	return true;
}

static HRESULT __fastcall Hook_GetStartMenuColor(DWORD* color)
{
	HRESULT hr = g_GetStartMenuColor(color);
	if (MenuModeActive() && !IsHighContrastOn())
	{
		DWORD c;
		if (GetWindowFrameColor(&c))
		{
			*color = c;
			hr = S_OK;
		}
	}
	if (SUCCEEDED(hr) && g_inImmersiveColorChanged)
		g_appliedMenuColor = *color;
	return hr;
}

// The menu re-reads its colour on WM_SETTINGCHANGE "ImmersiveColorSet"; a new window colour (Personalization,
// WM_DWMCOLORIZATIONCOLORCHANGED) doesn't send that, so it is passed on before the menu is shown. Tray thread.
static void RefreshMenuColor()
{
	DWORD c;
	HWND hwnd = StartMenu_GetMenuWindow();
	if (hwnd && !IsHighContrastOn() && GetWindowFrameColor(&c) && c != g_appliedMenuColor)
		SendMessageW(hwnd, WM_SETTINGCHANGE, 0, (LPARAM)L"ImmersiveColorSet");
}

// A click on the start button that dismissed the menu must not open it again right away
bool StartMenu_JustDismissed()
{
	return GetTickCount() - g_lastDismissTick < 500;
}
static DesktopV2_Create_t g_DesktopV2_Create;
static DesktopV2_Build_t g_DesktopV2_Build;
static HWND* g_phwndTray;

// Set when building the menu crashed: from then on we behave like stock 8.1 instead of crash-looping explorer
static volatile LONG g_broken = 0;

static bool MenuModeActive()
{
	return !g_broken && Settings_IsStartMenuEnabled();
}

// ---------------------------------------------------------------------------------------------
// Build verification: compare the CodeView (RSDS) record of the loaded explorer.exe
// ---------------------------------------------------------------------------------------------
struct RSDS_INFO
{
	DWORD signature; // 'SDSR'
	GUID guid;
	DWORD age;
	char path[1];
};

static bool IsSupportedExplorerBuild(BYTE* base)
{
	auto dos = (IMAGE_DOS_HEADER*)base;
	auto nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
	auto& dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
	if (!dd.VirtualAddress || !dd.Size)
		return false;

	auto dbg = (IMAGE_DEBUG_DIRECTORY*)(base + dd.VirtualAddress);
	for (DWORD i = 0; i < dd.Size / sizeof(IMAGE_DEBUG_DIRECTORY); i++)
	{
		if (dbg[i].Type != IMAGE_DEBUG_TYPE_CODEVIEW || !dbg[i].AddressOfRawData)
			continue;
		auto cv = (RSDS_INFO*)(base + dbg[i].AddressOfRawData);
		if (cv->signature != 'SDSR')
			continue;

		wchar_t guid[64];
		StringFromGUID2(cv->guid, guid, ARRAYSIZE(guid));
		Log(L"explorer.exe PDB: %s age %lu (%S)", guid, cv->age, cv->path);
		return IsEqualGUID(cv->guid, c_explorerPdbGuid) && cv->age == c_explorerPdbAge;
	}
	return false;
}

// ---------------------------------------------------------------------------------------------
// CPearl::BuildStartMenu
//
// x64 8.1 ships this as a stub (close + destroy). The ARM RT 8.1 Update 3 build continues with:
//
//   if (CTray::IsStartMenuMode()) {
//       IMenuPopup* pmp; CDesktopHost* host;
//       hr = DesktopV2_Create(&pmp, &m_menuBand, &host, &m_hostUnk, v_hwndTray);
//       if (SUCCEEDED(hr)) {
//           pmp->QueryInterface({3e558c9e-...}, &m_menuPopup);
//           if (SUCCEEDED(IUnknown_SetSite(m_hostUnk, &m_site)))
//               DesktopV2_Build(host, 0);
//       }
//   }
// ---------------------------------------------------------------------------------------------
static HRESULT CreateDesktopV2Menu(BYTE* pearl)
{
	IUnknown** ppMenuPopup = (IUnknown**)(pearl + c_offPearlMenuPopup);
	IUnknown** ppMenuBand = (IUnknown**)(pearl + c_offPearlMenuBand);
	IUnknown** ppHostUnk = (IUnknown**)(pearl + c_offPearlHostUnk);

	SafeRelease(ppHostUnk);
	SafeRelease(ppMenuBand);

	IUnknown* pmp = nullptr;
	void* host = nullptr;
	HRESULT hr = g_DesktopV2_Create(&pmp, ppMenuBand, &host, ppHostUnk, *g_phwndTray);
	Log(L"DesktopV2_Create -> 0x%08X (popup %p, band %p, host %p)", hr, pmp, *ppMenuBand, host);
	g_menuHost = SUCCEEDED(hr) ? (BYTE*)host : nullptr;
	if (SUCCEEDED(hr) && pmp)
	{
		SafeRelease(ppMenuPopup);
		HRESULT hrQI = pmp->QueryInterface(c_IID_StartMenuPopup, (void**)ppMenuPopup);
		Log(L"  QueryInterface(start menu popup) -> 0x%08X (%p)", hrQI, *ppMenuPopup);

		hr = IUnknown_SetSite(*ppHostUnk, (IUnknown*)(pearl + c_offPearlSite));
		Log(L"  IUnknown_SetSite -> 0x%08X", hr);
		if (SUCCEEDED(hr))
		{
			hr = g_DesktopV2_Build(host, 0);
			Log(L"  DesktopV2_Build -> 0x%08X", hr);
		}
	}
	if (pmp)
		pmp->Release();
	return hr;
}

// SEH wrapper: an access violation inside the (never shipped on x64) menu code must not take explorer down in a loop
static HRESULT CreateDesktopV2MenuGuarded(BYTE* pearl)
{
	__try
	{
		return CreateDesktopV2Menu(pearl);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		InterlockedExchange(&g_broken, 1);
		Log(L"!!! exception 0x%08X while building the start menu - start menu disabled until explorer restarts", GetExceptionCode());
		return E_UNEXPECTED;
	}
}

static void __fastcall Hook_BuildStartMenu(BYTE* pearl)
{
	g_BuildStartMenu(pearl); // stock: close + destroy

	if (!MenuModeActive())
		return;

	Log(L"BuildStartMenu(pearl %p): creating the DesktopV2 start menu", pearl);
	CreateDesktopV2MenuGuarded(pearl);
}

// ---------------------------------------------------------------------------------------------
// CPearl::ShowStartPage - start button click / Space / Enter.
// Stock: shows the Start screen. In menu mode: ask the tray for the start menu (WM_COMMAND 0x132).
// ---------------------------------------------------------------------------------------------
static HRESULT __fastcall Hook_ShowStartPage(BYTE* pearl)
{
	if (MenuModeActive())
	{
		if (StartMenu_JustDismissed())
		{
			Log(L"ShowStartPage: this click closed the menu - not reopening");
			return S_OK;
		}
		Log(L"ShowStartPage(pearl %p) -> start menu", pearl);
		PostMessageW(*g_phwndTray, WM_COMMAND, c_cmdShowStartMenu, 0);
		return S_OK;
	}
	return g_ShowStartPage(pearl);
}

// ---------------------------------------------------------------------------------------------
// CPearl::_IsBottomCornerPosition - when the start button sits in the bottom corner, stock 8.1 lets the
// immersive hot corner (twinui) handle mouse clicks and ignores them in explorer. The ARM build begins with
// "if (CTray::IsStartMenuMode()) return false;" so that explorer handles the click itself.
// ---------------------------------------------------------------------------------------------
static bool __fastcall Hook_IsBottomCornerPosition(BYTE* pearl)
{
	if (MenuModeActive())
		return false;
	return g_IsBottomCornerPosition(pearl);
}

// ---------------------------------------------------------------------------------------------
// Search
//
// The menu's search view is Windows.UI.Search's StartMenuSearchPane (placement 3), reached through the immersive
// search services (CDesktopHost::_AcquireSearchServices). It needs the RT language resources of Windows.UI.Search
// (resources.cpp); without them _InitializeSearchPane fails with ERROR_MRM_NO_MATCH_OR_DEFAULT_CANDIDATE and the
// menu is built without search.
//
// RT flow: the view's window (class StartMenuSearchPane, cloaked, laid over the menu) gets activated, its
// CSearchPaneTypeToSearchService::HandleXAMLWindowMessage sees WM_ACTIVATE and raises StartMenuXAMLView
// activation 3, and CDesktopHost::Invoke uncloaks the view and cloaks the menu; Esc raises 4 (back to the menu),
// deactivation 2 (close). What activates the view when the user starts typing in the menu doesn't happen on x64:
// type-to-search opens the Search charm instead. So the first character typed in the menu activates the view
// here and is sent again to it.
//
// HKCU\Software\rtstart81\Search=0 turns search off.
// ---------------------------------------------------------------------------------------------
typedef HRESULT(__fastcall* InitializeSearchPane_t)(BYTE* host);
typedef HRESULT(__fastcall* AcquireSearchServices_t)(BYTE* host, void* unused, IUnknown** ppService);
static InitializeSearchPane_t g_InitializeSearchPane;
static AcquireSearchServices_t g_AcquireSearchServices;
static volatile bool g_searchReady; // the menu's search view was created

static bool SearchEnabled()
{
	if (!Resources_SearchAvailable())
		return false;
	DWORD v = 1, cb = sizeof(v);
	RegGetValueW(HKEY_CURRENT_USER, L"Software\\rtstart81", L"Search", RRF_RT_REG_DWORD, NULL, &v, &cb);
	return v != 0;
}

// CDesktopHost::_SetSearchPanePosition: while _InitializeSearchPane waits in its COM call to the search pane
// (Windows.UI.Search, own thread), the tray thread services incoming calls; twinui's OnGridPaneSizeChanged then
// resizes the menu, and _SetSearchPanePosition calls into Windows.UI.Search, which blocks on a lock its own
// thread holds while it waits for the tray thread - a deadlock. So positioning is deferred until the
// initialisation has returned.
const DWORD c_rvaDesktopHost_SetSearchPanePosition = 0x00112C40;
typedef HRESULT(__fastcall* SetSearchPanePosition_t)(BYTE* host, const RECT* rc);
static SetSearchPanePosition_t g_SetSearchPanePosition;
static bool g_inSearchInit;          // tray thread only
static bool g_searchPositionPending; // tray thread only
static RECT g_searchPositionRect;    // tray thread only

static HRESULT __fastcall Hook_SetSearchPanePosition(BYTE* host, const RECT* rc)
{
	if (g_inSearchInit)
	{
		g_searchPositionPending = rc != nullptr;
		if (rc)
			g_searchPositionRect = *rc;
		return S_OK;
	}
	return g_SetSearchPanePosition(host, rc);
}

// CDesktopHost::Invoke(const StartMenuXAMLViewActivationEventArgs*): 3 = show the search view, 2 = it was
// deactivated, 1/4 = back to the menu
const DWORD c_rvaDesktopHost_Invoke = 0x0010BDB0;
typedef HRESULT(__fastcall* XamlViewInvoke_t)(BYTE* self, const int* args);
static XamlViewInvoke_t g_XamlViewInvoke;
static HRESULT __fastcall Hook_XamlViewInvoke(BYTE* self, const int* args)
{
	Log(L"StartMenuXAMLView activation %d (state %d)", args ? *args : -1, *(int*)(self + 0x110));
	return g_XamlViewInvoke(self, args);
}

// the search view's window (Windows.UI.Search's own thread, same process)
static HWND FindSearchViewWindow()
{
	static HWND s_view;
	if (s_view && IsWindow(s_view))
		return s_view;
	s_view = NULL;
	DWORD pid = GetCurrentProcessId();
	for (HWND h = FindWindowExW(NULL, NULL, L"StartMenuSearchPane", NULL); h; h = FindWindowExW(NULL, h, L"StartMenuSearchPane", NULL))
	{
		DWORD p = 0;
		GetWindowThreadProcessId(h, &p);
		if (p == pid)
			return s_view = h;
	}
	return NULL;
}

static bool IsShownWindow(HWND hwnd)
{
	if (!hwnd || !IsWindowVisible(hwnd))
		return false;
	DWORD cloaked = 0;
	return !(SUCCEEDED(DwmGetWindowAttribute(hwnd, 14 /*DWMWA_CLOAKED*/, &cloaked, sizeof(cloaked))) && cloaked);
}

bool StartMenu_IsSearchViewOpen()
{
	return g_searchReady && IsShownWindow(FindSearchViewWindow());
}

// keys that start a search: characters, without Ctrl/Alt/Win
static bool StartsSearch(WPARAM vk)
{
	if (GetKeyState(VK_CONTROL) < 0 || GetKeyState(VK_MENU) < 0 || GetKeyState(VK_LWIN) < 0 || GetKeyState(VK_RWIN) < 0)
		return false;
	return (vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z') || (vk >= VK_NUMPAD0 && vk <= VK_DIVIDE && vk != VK_SEPARATOR)
		|| (vk >= VK_OEM_1 && vk <= VK_OEM_3) || (vk >= VK_OEM_4 && vk <= VK_OEM_8) || vk == VK_OEM_102;
}

static HHOOK g_typeToSearchHook;

// tray thread (the menu's thread), WH_KEYBOARD: the first character typed in the open menu goes to the search view.
// lParam: bit 31 = key up, bits 16-23 = scan code, bit 24 = extended key.
static LRESULT CALLBACK TypeToSearchKeyboardProc(int code, WPARAM vk, LPARAM lParam)
{
	if (code == HC_ACTION && !(lParam & 0x80000000) && g_searchReady && StartsSearch(vk))
	{
		HWND menu = StartMenu_GetMenuWindow();
		HWND view = FindSearchViewWindow();
		HWND focus = GetFocus();
		if (menu && view && focus && (focus == menu || IsChild(menu, focus)) && IsShownWindow(menu))
		{
			if (SetForegroundWindow(view))
			{
				INPUT in = {};
				in.type = INPUT_KEYBOARD;
				in.ki.wVk = (WORD)vk;
				in.ki.wScan = (WORD)((lParam >> 16) & 0xFF);
				in.ki.dwFlags = (lParam & (1 << 24)) ? KEYEVENTF_EXTENDEDKEY : 0;
				in.ki.dwExtraInfo = c_rtstartInputTag;
				SendInput(1, &in, sizeof(in));
				return 1; // type-to-search would open the Search charm
			}
			Log(L"search: could not activate the search view (%lu)", GetLastError());
		}
	}
	return CallNextHookEx(g_typeToSearchHook, code, vk, lParam);
}

// (re)installed after each initialisation, so it runs before the type-to-search hooks set up with the pane
static void InstallTypeToSearchHook()
{
	if (g_typeToSearchHook)
		UnhookWindowsHookEx(g_typeToSearchHook);
	HMODULE self = NULL;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&InstallTypeToSearchHook, &self);
	g_typeToSearchHook = SetWindowsHookExW(WH_KEYBOARD, TypeToSearchKeyboardProc, self, GetCurrentThreadId());
	if (!g_typeToSearchHook)
		Log(L"search: SetWindowsHookEx(WH_KEYBOARD) failed (%lu)", GetLastError());
}

static HRESULT __fastcall Hook_InitializeSearchPane(BYTE* host)
{
	if (!MenuModeActive())
		return g_InitializeSearchPane(host);
	g_searchReady = false;
	if (!SearchEnabled())
	{
		Log(L"_InitializeSearchPane: search off (no RT search resources, or Search=0)");
		return S_OK; // _Create treats a failure as fatal
	}
	HRESULT hr = E_FAIL;
	for (int attempt = 0; attempt < 3; attempt++)
	{
		if (attempt)
			Sleep(300);
		Diag_Arm(L"_InitializeSearchPane did not return within 2 s", 2000);
		g_inSearchInit = true;
		g_searchPositionPending = false;
		hr = g_InitializeSearchPane(host);
		g_inSearchInit = false;
		Diag_Disarm();
		if (g_searchPositionPending)
			Hook_SetSearchPanePosition(host, &g_searchPositionRect);
		if (hr != (HRESULT)0x80073B0C) // ERROR_MRM_NO_MATCH_OR_DEFAULT_CANDIDATE: resources not (yet) there
			break;
	}
	if (FAILED(hr))
	{
		// typically: Windows.UI.Search loaded its resources before rtstart81 was injected (fixed by restarting
		// explorer with the watcher running)
		Log(L"_InitializeSearchPane -> 0x%08X: the menu is built without search", hr);
		return S_OK;
	}
	g_searchReady = true;
	InstallTypeToSearchHook();
	Log(L"search view ready");
	return hr;
}

static HRESULT __fastcall Hook_AcquireSearchServices(BYTE* host, void* unused, IUnknown** ppService)
{
	// without a search view, Showing/Hiding/... skip the pane when there is "no service"
	if (MenuModeActive() && !g_searchReady && !g_inSearchInit)
	{
		if (ppService)
			*ppService = nullptr;
		return E_NOTIMPL;
	}
	return g_AcquireSearchServices(host, unused, ppService);
}

bool StartMenu_IsMenuModeActive()
{
	return MenuModeActive();
}

HWND StartMenu_GetTrayWindow()
{
	return g_phwndTray ? *g_phwndTray : NULL;
}

HWND StartMenu_GetStartButtonWindow()
{
	if (!g_base)
		return NULL;
	return *(HWND*)(g_base + rva::c_tray + c_offPearlInTray + c_offPearlHwnd);
}

// ---------------------------------------------------------------------------------------------
// CTray::_ToolbarMenu - shows the taskbar (if hidden over an immersive app) and calls DisplayStartMenu.
// Added: a second press closes an open menu, like on Windows 7 / RT.
// ---------------------------------------------------------------------------------------------
static INT_PTR ToolbarMenuGuarded(BYTE* tray)
{
	__try
	{
		return g_ToolbarMenu(tray);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		InterlockedExchange(&g_broken, 1);
		Log(L"!!! exception 0x%08X while showing the start menu - start menu disabled until explorer restarts", GetExceptionCode());
		return 0;
	}
}

// ---------------------------------------------------------------------------------------------
// CTray::_Command - for 0x132, stock code skips _ToolbarMenu while the start pane is open and active
// (on Windows 7 the open menu closed itself on the click / Windows key). Our input hooks take those before the
// menu sees them, so in start menu mode 0x132 toggles: an open menu is closed here.
// ---------------------------------------------------------------------------------------------
typedef INT_PTR(__fastcall* TrayCommand_t)(BYTE* tray, UINT id, void* a3, void* a4);
static TrayCommand_t g_TrayCommand;

const UINT c_cmdRebuildStartMenu = 0x5254; // rtstart81 private tray command: rebuild the menu

static INT_PTR __fastcall Hook_TrayCommand(BYTE* tray, UINT id, void* a3, void* a4)
{
	if (id == c_cmdRebuildStartMenu)
	{
		Log(L"rebuilding the start menu");
		Hook_BuildStartMenu(tray + c_offPearlInTray);
		return 0;
	}
	if (id == c_cmdShowStartMenu && MenuModeActive() && StartMenu_IsMenuOpen())
	{
		Log(L"_Command(0x132): menu open -> close");
		DismissStartMenu(tray + c_offPearlInTray);
		return 0;
	}
	return g_TrayCommand(tray, id, a3, a4);
}

// ---------------------------------------------------------------------------------------------
// CTray::_OnShowStartMenu - tray message 0x568 from twinui's CImmersiveLauncher::ShowStartView (see launcher.cpp):
// the Windows key, the Start charm, the hot corner. Stock: if the menu is open and the show method is one of the
// "toggle" ones (mask 0x826: methods 1, 2, 5, 11) CPearl::CloseStartMenu, otherwise _Command(0x132).
// CloseStartMenu would close the menu synchronously (blocks, see above), so an open menu is closed by WM_CLOSE.
// ---------------------------------------------------------------------------------------------
const DWORD c_rvaTray_OnShowStartMenu = 0x000D8DDC;
typedef void(__fastcall* OnShowStartMenu_t)(BYTE* tray, int method);
static OnShowStartMenu_t g_OnShowStartMenu;

static void __fastcall Hook_OnShowStartMenu(BYTE* tray, int method)
{
	if (MenuModeActive() && StartMenu_IsMenuOpen())
	{
		bool toggle = method >= 0 && method < 12 && ((0x826u >> method) & 1);
		Log(L"_OnShowStartMenu(method %d): menu open -> %s", method, toggle ? L"close" : L"keep");
		if (toggle)
			StartMenu_CloseMenu();
		return;
	}
	Log(L"_OnShowStartMenu(method %d)", method);
	g_OnShowStartMenu(tray, method);
}

// ---------------------------------------------------------------------------------------------
// CTray::v_WndProc - RT: on WM_DWMCOLORIZATIONCOLORCHANGED, "if (IsStartMenuMode()) CPearl::UpdateTheme()".
// Also gives the menu the new window colour right away.
// ---------------------------------------------------------------------------------------------
const DWORD c_rvaTray_v_WndProc = 0x00001330;
const DWORD c_rvaPearl_UpdateTheme = 0x000232B8;
typedef LRESULT(__fastcall* TrayWndProc_t)(BYTE* tray, HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
static TrayWndProc_t g_TrayWndProc;

const UINT c_msgRebuildStartMenu = WM_APP + 0x3254; // rtstart81: rebuild the menu (e.g. once search resources are there)

static LRESULT __fastcall Hook_TrayWndProc(BYTE* tray, HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	if (msg == c_msgRebuildStartMenu)
	{
		Log(L"rebuilding the start menu");
		Hook_BuildStartMenu(tray + c_offPearlInTray);
		return 0;
	}
	LRESULT r = g_TrayWndProc(tray, hwnd, msg, wParam, lParam);
	if (msg == WM_DWMCOLORIZATIONCOLORCHANGED && MenuModeActive())
	{
		typedef HRESULT(__fastcall* UpdateTheme_t)(BYTE* pearl);
		((UpdateTheme_t)(g_base + c_rvaPearl_UpdateTheme))(tray + c_offPearlInTray);
		RefreshMenuColor();
	}
	return r;
}

static INT_PTR __fastcall Hook_ToolbarMenu(BYTE* tray)
{
	if (!MenuModeActive())
		return g_ToolbarMenu(tray);

	if (StartMenu_IsMenuOpen())
	{
		Log(L"_ToolbarMenu: menu open -> close");
		DismissStartMenu(tray + c_offPearlInTray);
		return 0;
	}

	Log(L"_ToolbarMenu: show start menu");
	RefreshMenuColor();
	return ToolbarMenuGuarded(tray);
}

// ---------------------------------------------------------------------------------------------

static bool CreateHook(DWORD rvaTarget, void* detour, void** original, const wchar_t* name)
{
	void* target = g_base + rvaTarget;
	MH_STATUS st = MH_CreateHook(target, detour, original);
	if (st != MH_OK)
	{
		Log(L"MH_CreateHook(%s @ %p) failed: %S", name, target, MH_StatusToString(st));
		return false;
	}
	return true;
}

bool StartMenu_Install()
{
	g_base = (BYTE*)GetModuleHandleW(NULL);
	if (!IsSupportedExplorerBuild(g_base))
	{
		Log(L"This explorer.exe build is not supported (expected PDB {1DEAE52F-DCC8-498F-84B7-14874B0930BB} age 2, "
			L"explorer.exe 6.3.9600.18460). Nothing was changed.");
		return false;
	}

	g_CloseStartMenu = (CloseStartMenu_t)(g_base + rva::CPearl_CloseStartMenu);
	g_IsStartMenuOpen = (IsStartMenuOpen_t)(g_base + rva::CPearl_IsStartMenuOpen);
	g_DesktopV2_Create = (DesktopV2_Create_t)(g_base + rva::DesktopV2_Create);
	g_DesktopV2_Build = (DesktopV2_Build_t)(g_base + rva::DesktopV2_Build);
	g_phwndTray = (HWND*)(g_base + rva::v_hwndTray);

	MH_STATUS st = MH_Initialize();
	if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED)
	{
		Log(L"MH_Initialize failed: %S", MH_StatusToString(st));
		return false;
	}

	bool ok = CreateHook(rva::CPearl_BuildStartMenu, (void*)Hook_BuildStartMenu, (void**)&g_BuildStartMenu, L"CPearl::BuildStartMenu")
		&& CreateHook(rva::CPearl_ShowStartPage, (void*)Hook_ShowStartPage, (void**)&g_ShowStartPage, L"CPearl::ShowStartPage")
		&& CreateHook(rva::CTray_ToolbarMenu, (void*)Hook_ToolbarMenu, (void**)&g_ToolbarMenu, L"CTray::_ToolbarMenu")
		&& CreateHook(rva::CPearl_IsBottomCornerPosition, (void*)Hook_IsBottomCornerPosition, (void**)&g_IsBottomCornerPosition, L"CPearl::_IsBottomCornerPosition")
		&& CreateHook(rva::CDesktopHost_InitializeSearchPane, (void*)Hook_InitializeSearchPane, (void**)&g_InitializeSearchPane, L"CDesktopHost::_InitializeSearchPane")
		&& CreateHook(c_rvaDesktopHost_SetSearchPanePosition, (void*)Hook_SetSearchPanePosition, (void**)&g_SetSearchPanePosition, L"CDesktopHost::_SetSearchPanePosition")
		&& CreateHook(c_rvaDesktopHost_Invoke, (void*)Hook_XamlViewInvoke, (void**)&g_XamlViewInvoke, L"CDesktopHost::Invoke")
		&& CreateHook(rva::CDesktopHost_AcquireSearchServices, (void*)Hook_AcquireSearchServices, (void**)&g_AcquireSearchServices, L"CDesktopHost::_AcquireSearchServices")
		&& CreateHook(rva::CTray_Command, (void*)Hook_TrayCommand, (void**)&g_TrayCommand, L"CTray::_Command")
		&& CreateHook(c_rvaTray_v_WndProc, (void*)Hook_TrayWndProc, (void**)&g_TrayWndProc, L"CTray::v_WndProc")
		&& CreateHook(c_rvaTray_OnShowStartMenu, (void*)Hook_OnShowStartMenu, (void**)&g_OnShowStartMenu, L"CTray::_OnShowStartMenu")
		&& CreateHook(c_rvaDesktopHost_ImmersiveColorChanged, (void*)Hook_ImmersiveColorChanged, (void**)&g_ImmersiveColorChanged, L"CDesktopHost::_ImmersiveColorChanged")
		&& CreateHook(c_rvaGetStartMenuColor, (void*)Hook_GetStartMenuColor, (void**)&g_GetStartMenuColor, L"GetStartMenuColor")
		&& CreateHook(c_rvaDesktopHost_OnDismiss, (void*)Hook_OnDismiss, (void**)&g_OnDismiss, L"CDesktopHost::_OnDismiss");
	if (!ok)
	{
		MH_RemoveHook(MH_ALL_HOOKS);
		return false;
	}

	Resources_Install();
	PropSheet_Install(g_base);
	UserTile_Install(g_base);
	Tiles_Install();
	Trace_Install(g_base);
	Pin_Install(g_base);

	st = MH_EnableHook(MH_ALL_HOOKS);
	if (st != MH_OK)
	{
		Log(L"MH_EnableHook failed: %S", MH_StatusToString(st));
		return false;
	}

	Log(L"hooks installed (tray %p, hwnd %p, start button %p). Start menu mode is %s.",
		g_base + rva::c_tray, *g_phwndTray, StartMenu_GetStartButtonWindow(), Settings_IsStartMenuEnabled() ? L"ON" : L"OFF");
	return true;
}
