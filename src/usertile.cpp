#include "common.h"
#include "MinHook.h"
#include <stdlib.h>

// User tile (picture + name) in the menu header.
//
// The tile is twinui's CImmersiveSystemTile, created by explorer's CStartMenuHeaderPane::_InitializeUserTile and
// added to the "usertileholder" element of the header. In start menu mode the ARM twinui adapts it to the menu:
//   - CImmersiveSystemTile::_Initialize walks the tile's element tree and calls Element::SetClass(L"StartMenu") on
//     every element; twinui's SystemTileStyle sheet then uses 36rp instead of 57rp for the tile (x64 still has
//     that rule);
//   - CSystemTileElement::AdjustNameBaselineLinespacing sets the name RichText's baseline/line spacing from
//     resources 0x2EF3/0x2EF6 (18/28) instead of the Start screen values.
// Both branches are compiled out of x64 twinui, so the 57px tile and the large name get clipped by the header.
// They are redone here from explorer's side, using dui70's exported DirectUI API.

const DWORD c_rvaInitializeUserTile = 0x00141D18;   // CStartMenuHeaderPane::_InitializeUserTile (explorer 18460)
const size_t c_offHeaderUserTileHolder = 0xA0;     // CSafeElementPtr at +0x98 -> Element* at +0xA0
const UINT c_idsNameBaseline = 0x2EF3;             // twinui: "18"
const UINT c_idsNameLineSpacing = 0x2EF6;          // twinui: "28"

typedef HRESULT(__fastcall* InitializeUserTile_t)(BYTE* pane);
typedef HRESULT(__fastcall* SetClass_t)(void* element, LPCWSTR cls);
typedef void* (__fastcall* GetParent_t)(void* element);
typedef void* (__fastcall* GetChildren_t)(void* element, void** ppValue);
typedef void(__fastcall* ValueRelease_t)(void* value);
typedef HRESULT(__fastcall* RichTextSetInt_t)(void* richText, int value);

static InitializeUserTile_t g_InitializeUserTile;
static SetClass_t g_SetClass;
static GetParent_t g_GetParent;
static GetChildren_t g_GetChildren;
static ValueRelease_t g_ValueRelease;
static RichTextSetInt_t g_SetBaseline;
static RichTextSetInt_t g_SetLineSpacing;

static void* volatile g_userTileHolder;   // the header's "usertileholder" element
static DWORD g_initThread;                 // thread currently inside _InitializeUserTile (tile being created)

static int RtScaledInt(UINT id, int fallback)
{
	wchar_t buf[16] = { 0 };
	HMODULE rt = Resources_GetRtTwinuiMui();
	int v = (rt && LoadStringW(rt, id, buf, ARRAYSIZE(buf))) ? _wtoi(buf) : fallback;
	HDC hdc = GetDC(NULL);
	int dpi = hdc ? GetDeviceCaps(hdc, LOGPIXELSY) : 96;
	if (hdc)
		ReleaseDC(NULL, hdc);
	return MulDiv(v, dpi, 96);
}

static bool IsInMenuUserTile(void* element)
{
	if (GetCurrentThreadId() == g_initThread)
		return true; // the tile is being built for the menu header right now
	void* holder = g_userTileHolder;
	for (int i = 0; holder && element && i < 32; i++)
	{
		if (element == holder)
			return true;
		element = g_GetParent(element);
	}
	return false;
}

static HRESULT __fastcall Hook_SetBaseline(void* richText, int value)
{
	if (Settings_IsStartMenuEnabled() && IsInMenuUserTile(richText))
		value = RtScaledInt(c_idsNameBaseline, 18);
	return g_SetBaseline(richText, value);
}

static HRESULT __fastcall Hook_SetLineSpacing(void* richText, int value)
{
	if (Settings_IsStartMenuEnabled() && IsInMenuUserTile(richText))
		value = RtScaledInt(c_idsNameLineSpacing, 28);
	return g_SetLineSpacing(richText, value);
}

// DirectUI::DynamicArray<Element*> (x64): DWORD count|flags; 0x10000000 = external storage; items at +8
static void SetClassOnSubtree(void* element, int depth)
{
	if (!element || depth > 32)
		return;
	void* value = nullptr;
	BYTE* arr = (BYTE*)g_GetChildren(element, &value);
	if (arr)
	{
		DWORD header = *(DWORD*)arr;
		DWORD count = header & 0x0FFFFFFF;
		void** items = (header & 0x10000000) ? *(void***)(arr + 8) : (void**)(arr + 8);
		for (DWORD i = 0; i < count && items; i++)
		{
			g_SetClass(items[i], L"StartMenu");
			SetClassOnSubtree(items[i], depth + 1);
		}
	}
	if (value)
		g_ValueRelease(value);
}

static HRESULT __fastcall Hook_InitializeUserTile(BYTE* pane)
{
	DWORD prev = g_initThread;
	g_initThread = GetCurrentThreadId();
	HRESULT hr = g_InitializeUserTile(pane);
	g_initThread = prev;

	void* holder = *(void**)(pane + c_offHeaderUserTileHolder);
	g_userTileHolder = holder;
	if (SUCCEEDED(hr) && holder && Settings_IsStartMenuEnabled())
	{
		SetClassOnSubtree(holder, 0); // the tile's elements, not the (explorer-owned) holder itself
		Log(L"user tile: class \"StartMenu\" applied (holder %p)", holder);
	}
	return hr;
}

bool UserTile_Install(BYTE* base)
{
	HMODULE dui = GetModuleHandleW(L"dui70.dll");
	if (!dui)
		return false;
	g_SetClass = (SetClass_t)GetProcAddress(dui, "?SetClass@Element@DirectUI@@QEAAJPEBG@Z");
	g_GetParent = (GetParent_t)GetProcAddress(dui, "?GetParent@Element@DirectUI@@QEAAPEAV12@XZ");
	g_GetChildren = (GetChildren_t)GetProcAddress(dui, "?GetChildren@Element@DirectUI@@QEAAPEAV?$DynamicArray@PEAVElement@DirectUI@@$0A@@2@PEAPEAVValue@2@@Z");
	g_ValueRelease = (ValueRelease_t)GetProcAddress(dui, "?Release@Value@DirectUI@@QEAAXXZ");
	void* setBaseline = GetProcAddress(dui, "?SetBaseline@RichText@DirectUI@@QEAAJH@Z");
	void* setLineSpacing = GetProcAddress(dui, "?SetLineSpacing@RichText@DirectUI@@QEAAJH@Z");
	if (!g_SetClass || !g_GetParent || !g_GetChildren || !g_ValueRelease || !setBaseline || !setLineSpacing)
	{
		Log(L"user tile: dui70 exports missing");
		return false;
	}

	bool ok = MH_CreateHook(base + c_rvaInitializeUserTile, (void*)Hook_InitializeUserTile, (void**)&g_InitializeUserTile) == MH_OK
		&& MH_CreateHook(setBaseline, (void*)Hook_SetBaseline, (void**)&g_SetBaseline) == MH_OK
		&& MH_CreateHook(setLineSpacing, (void*)Hook_SetLineSpacing, (void**)&g_SetLineSpacing) == MH_OK;
	if (!ok)
		Log(L"user tile hooks failed");
	return ok;
}
