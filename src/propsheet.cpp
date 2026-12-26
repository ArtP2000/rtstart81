#include "common.h"
#include "MinHook.h"
#include <commctrl.h>
#include <prsht.h>

// Stage 2: the "Start menu" tab of the taskbar properties, as in RT 8.1 Update 3.
//
// ARM CTaskBarPropertySheet::CTaskBarPropertySheet, when AllowRTEnhancements is on:
//   - loads the sheet caption from string 0x555 ("Taskbar and Start Menu Properties") instead of 0x32B;
//   - replaces the template of the "Jump Lists" page (dialog 205) with dialog 1334 ("Start menu"),
//     keeping the same dialog procedure (CTaskBarPropertySheet::s_StartMenuDlgProc).
// The x64 build has that dialog procedure complete (it handles "Use the Start menu..." 1338, "Customize" 1330,
// "Clear" 1521, mobile broadband 1523), but its _StartOptions_OnInitDialog disables 1338/1330 because the start
// menu is compiled as "off". Dialog 1334 itself only exists in the RT explorer.exe.mui.
//
// So: the page is created from the RT template, and a thin wrapper around the stock dialog procedure
// re-enables the two controls, shows our setting in 1338 and stores it on Apply.

// explorer.exe 6.3.9600.18460 - explorer's own (delay-load) wrappers of the comctl32 functions
const DWORD c_rvaCreatePropertySheetPageW = 0x000FEE40;
const DWORD c_rvaPropertySheetW = 0x000FF744;

const WORD c_idJumpListsPage = 205;
const WORD c_idStartMenuPage = 1334;
const UINT c_idsSheetCaptionRT = 0x555;

const int IDC_USESTARTMENU = 1338;
const int IDC_CUSTOMIZE = 1330;

typedef HPROPSHEETPAGE(WINAPI* CreatePropertySheetPageW_t)(LPCPROPSHEETPAGEW);
typedef INT_PTR(WINAPI* PropertySheetW_t)(LPCPROPSHEETHEADERW);
static CreatePropertySheetPageW_t g_CreatePropertySheetPageW;
static PropertySheetW_t g_PropertySheetW;

static DLGPROC g_stockStartPageProc;
static bool g_startPageReplaced;
static wchar_t g_caption[128];

static void WriteUserDword(const wchar_t* value, DWORD data)
{
	RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced",
		value, REG_DWORD, &data, sizeof(data));
}

static INT_PTR CALLBACK StartPageProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	INT_PTR r = g_stockStartPageProc(hwnd, msg, wParam, lParam);

	switch (msg)
	{
	case WM_INITDIALOG:
		// the x64 init code disables these two (start menu compiled as "off")
		EnableWindow(GetDlgItem(hwnd, IDC_USESTARTMENU), TRUE);
		EnableWindow(GetDlgItem(hwnd, IDC_CUSTOMIZE), TRUE);
		CheckDlgButton(hwnd, IDC_USESTARTMENU, Settings_IsStartMenuEnabled() ? BST_CHECKED : BST_UNCHECKED);
		break;

	case WM_COMMAND:
		if (LOWORD(wParam) == IDC_USESTARTMENU && HIWORD(wParam) == BN_CLICKED)
			PropSheet_Changed(GetParent(hwnd), hwnd);
		break;

	case WM_NOTIFY:
		if (((NMHDR*)lParam)->code == PSN_APPLY)
		{
			bool on = IsDlgButtonChecked(hwnd, IDC_USESTARTMENU) == BST_CHECKED;
			if (on)
				WriteUserDword(L"AllowRTEnhancements", 1);
			WriteUserDword(L"EnableStartMenu", on ? 1 : 0);
			Log(L"Start menu tab: \"Use the Start menu instead of the Start screen\" = %d", on);
		}
		break;
	}
	return r;
}

static HPROPSHEETPAGE WINAPI Hook_CreatePropertySheetPageW(LPCPROPSHEETPAGEW psp)
{
	HMODULE rtMui = Resources_GetRtMui();
	if (psp && rtMui && psp->hInstance == GetModuleHandleW(NULL) && !(psp->dwFlags & PSP_DLGINDIRECT)
		&& IS_INTRESOURCE(psp->pszTemplate) && LOWORD((ULONG_PTR)psp->pszTemplate) == c_idJumpListsPage
		&& psp->pfnDlgProc && FindResourceW(rtMui, MAKEINTRESOURCEW(c_idStartMenuPage), RT_DIALOG))
	{
		BYTE copy[512] = {};
		memcpy(copy, psp, psp->dwSize < sizeof(copy) ? psp->dwSize : sizeof(copy));
		auto page = (PROPSHEETPAGEW*)copy;
		page->hInstance = rtMui;
		page->pszTemplate = MAKEINTRESOURCEW(c_idStartMenuPage);
		g_stockStartPageProc = psp->pfnDlgProc;
		page->pfnDlgProc = StartPageProc;
		g_startPageReplaced = true;
		Log(L"taskbar properties: \"Jump Lists\" page replaced with the RT \"Start menu\" page");
		return g_CreatePropertySheetPageW(page);
	}
	return g_CreatePropertySheetPageW(psp);
}

static INT_PTR WINAPI Hook_PropertySheetW(LPCPROPSHEETHEADERW psh)
{
	if (g_startPageReplaced && psh && Resources_GetRtMui()
		&& LoadStringW(Resources_GetRtMui(), c_idsSheetCaptionRT, g_caption, ARRAYSIZE(g_caption)))
	{
		g_startPageReplaced = false;
		BYTE copy[512] = {};
		memcpy(copy, psh, psh->dwSize < sizeof(copy) ? psh->dwSize : sizeof(copy));
		auto header = (PROPSHEETHEADERW*)copy;
		header->pszCaption = g_caption;
		return g_PropertySheetW(header);
	}
	g_startPageReplaced = false;
	return g_PropertySheetW(psh);
}

bool PropSheet_Install(BYTE* base)
{
	bool ok = MH_CreateHook(base + c_rvaCreatePropertySheetPageW, (void*)Hook_CreatePropertySheetPageW, (void**)&g_CreatePropertySheetPageW) == MH_OK
		&& MH_CreateHook(base + c_rvaPropertySheetW, (void*)Hook_PropertySheetW, (void**)&g_PropertySheetW) == MH_OK;
	if (!ok)
		Log(L"taskbar properties hooks failed");
	return ok;
}
