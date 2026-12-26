#include "common.h"
#include <dwmapi.h>
#include <shlobj.h>
#include "MinHook.h"

// Tiles in the menu (twinui).
//
// The menu's tile grid is twinui's CStartMenuHost: its own tile model, layout (ApplicationStartMenuLayout) and
// view, fed by a CLiveTileDataProvider of kind THE_START_MENU (1). Tiles are only created once their data (name,
// logo, live content) arrives through CLiveTileDataProvider::SubscribeToTiles.
//
// RT 8.1 Update 3 (ARM twinui) CLiveTileDataProvider::SubscribeToTiles begins with
//     menuProvider   = kind == THE_START_MENU && IsStartMenuEnabled();
//     screenProvider = kind == THE_START_SCREEN && !IsStartMenuEnabled();
//     if (!menuProvider && !screenProvider) return S_OK;
// The x64 builds (18460, 18819, 20363 alike) were compiled with IsStartMenuEnabled() == false, which leaves
//     if (this->kind != 0) return S_OK;          // cmp dword ptr [rcx+6Ch],0 / je body
// so the menu's provider never subscribes a tile and the grid stays empty. With the menu on, that early return is
// skipped (je -> jmp). The Start screen's provider keeps working too (on RT it is idle while the menu is on).

// prologue of CLiveTileDataProvider::SubscribeToTiles (identical in twinui 6.3.9600.18819 and 20363)
static const BYTE c_subscribePrologue[] = {
	0xFF, 0xF5, 0x53, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24, 0xD1, 0x48, 0x81, 0xEC,
	0xD0, 0x00, 0x00, 0x00, 0x83, 0x79, 0x6C, 0x00, 0x49, 0x8B, 0xD9, 0x4D, 0x8B, 0xF0, 0x8B, 0xFA,
	0x4C, 0x8B, 0xF9, 0x74, 0x11,
};
const size_t c_offKindJump = 0x23; // the "je" after cmp [rcx+6Ch],0

// pattern with wildcards: mask[i] == '?' means any byte
static BYTE* FindInText(HMODULE mod, const BYTE* pattern, size_t len, const char* mask = nullptr)
{
	auto dos = (IMAGE_DOS_HEADER*)mod;
	auto nt = (IMAGE_NT_HEADERS*)((BYTE*)mod + dos->e_lfanew);
	auto sec = IMAGE_FIRST_SECTION(nt);
	for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++, sec++)
	{
		if (memcmp(sec->Name, ".text", 6) != 0)
			continue;
		BYTE* p = (BYTE*)mod + sec->VirtualAddress;
		BYTE* end = p + sec->Misc.VirtualSize - len;
		BYTE* found = nullptr;
		for (; p <= end; p++)
		{
			bool match = true;
			for (size_t k = 0; k < len && match; k++)
				match = (mask && mask[k] == '?') || p[k] == pattern[k];
			if (match)
			{
				if (found)
					return nullptr; // not unique: don't guess
				found = p;
			}
		}
		return found;
	}
	return nullptr;
}

static bool PatchByte(BYTE* at, BYTE expected, BYTE value)
{
	if (*at != expected)
		return false;
	DWORD old;
	if (!VirtualProtect(at, 1, PAGE_EXECUTE_READWRITE, &old))
		return false;
	*at = value;
	VirtualProtect(at, 1, old, &old);
	FlushInstructionCache(GetCurrentProcess(), at, 1);
	return true;
}

// CLiveTileDataProvider::SetResourceSelectors - RT creates the tile cache manager (through which live tile content
// arrives) for the menu's provider when the menu is enabled, x64 only for the Start screen's:
//     cmp dword ptr [rbx+6Ch],0 / je <create CTileCacheManager> / jmp <skip>
// With the menu on, the "je" becomes an unconditional jump (0F 84 rel32 -> 90 E9 rel32, same target).
static const BYTE c_selectorsPattern[] = {
	0x4C, 0x8B, 0x43, 0x38, 0x48, 0x8B, 0x53, 0x30, 0x48, 0x8B, 0x4B, 0x40, 0x89, 0x73, 0x1C, 0x89,
	0x6B, 0x20, 0x89, 0x43, 0x24, 0x89, 0x7B, 0x28, 0xE8, 0, 0, 0, 0, 0x83, 0x7B, 0x6C,
	0x00, 0x0F, 0x84, 0, 0, 0, 0, 0xEB, 0x10,
};
static const char c_selectorsMask[] = "xxxxxxxxxxxxxxxxxxxxxxxxx????xxxxxx????xx";
const size_t c_offSelectorsJe = 0x21;

static bool PatchCacheManagerForMenu(HMODULE twinui)
{
	BYTE* p = FindInText(twinui, c_selectorsPattern, sizeof(c_selectorsPattern), c_selectorsMask);
	if (!p)
	{
		Log(L"tiles: CLiveTileDataProvider::SetResourceSelectors not recognised - menu tiles stay without live content");
		return false;
	}
	BYTE* je = p + c_offSelectorsJe;
	bool ok = PatchByte(je + 1, 0x84, 0xE9) && PatchByte(je, 0x0F, 0x90);
	Log(L"tiles: SetResourceSelectors (twinui+0x%IX) creates the tile cache for the menu's provider: %s",
		je - (BYTE*)twinui, ok ? L"ok" : L"FAILED");
	return ok;
}

// CAppShellFolderBase<CAppsFolderItemIDFactory,3>::_AssocCreateItem - the association (context menu handlers) of
// an Apps folder item. RT, with the menu enabled, gives desktop apps "Launcher.AllAppsDesktopApplication" instead
// of "Launcher.DesktopApplication"; only the former registers the "Start Menu Pin" handler, which is where a tile's
// "Pin to / Unpin from Start list" comes from. Done here at twinui's AssocCreateForClasses import.
struct AssocElement { int ac; HKEY hkClass; PCWSTR pszClass; }; // ASSOCIATIONELEMENT
typedef HRESULT(WINAPI* AssocCreateForClasses_t)(const AssocElement*, ULONG, REFIID, void**);
static AssocCreateForClasses_t g_AssocCreateForClasses;

static HRESULT WINAPI Hook_AssocCreateForClasses(const AssocElement* rg, ULONG count, REFIID riid, void** ppv)
{
	if (StartMenu_IsMenuModeActive() && rg && count && count <= 8)
	{
		AssocElement copy[8];
		bool changed = false;
		for (ULONG i = 0; i < count; i++)
		{
			copy[i] = rg[i];
			if (copy[i].pszClass && lstrcmpiW(copy[i].pszClass, L"Launcher.DesktopApplication") == 0)
			{
				copy[i].pszClass = L"Launcher.AllAppsDesktopApplication";
				changed = true;
			}
		}
		if (changed)
			return g_AssocCreateForClasses(copy, count, riid, ppv);
	}
	return g_AssocCreateForClasses(rg, count, riid, ppv);
}

void Tiles_Install()
{
	HMODULE twinui = GetModuleHandleW(L"twinui.dll");
	if (!twinui || !StartMenu_IsMenuModeActive())
		return;

	BYTE* subscribe = FindInText(twinui, c_subscribePrologue, sizeof(c_subscribePrologue));
	if (!subscribe)
	{
		Log(L"tiles: CLiveTileDataProvider::SubscribeToTiles not recognised in this twinui - tiles stay empty");
		return;
	}
	bool ok = PatchByte(subscribe + c_offKindJump, 0x74, 0xEB);
	Log(L"tiles: SubscribeToTiles (twinui+0x%IX) enabled for the menu's data provider: %s",
		subscribe - (BYTE*)twinui, ok ? L"ok" : L"FAILED");
	PatchCacheManagerForMenu(twinui);

	g_AssocCreateForClasses = (AssocCreateForClasses_t)PatchImport(twinui, "AssocCreateForClasses", (void*)Hook_AssocCreateForClasses);
	Log(L"tiles: desktop app tiles use the RT association (Start Menu Pin handler): %s", g_AssocCreateForClasses ? L"ok" : L"FAILED");

	// Note: allowing StartMenuListPin/Unpin in s_ExcludeVerb (as RT does) breaks the Shift+right-click tile menu on
	// x64 - its twinui has no handler for those verbs - so the tile menu keeps the x64 behaviour. The verb is
	// available on Shift+right-click in Explorer and in the menu's lists (shell32 CStartMenuPin, see pin.cpp).
}

// ---- diagnostics (HKCU\Software\rtstart81\Trace=1): why menu tiles are not "animatable" ----
#include "MinHook.h"
typedef HRESULT(__fastcall* IsAnimatableTile_t)(void* tickle, UINT tileId, bool* animatable);
typedef HRESULT(__fastcall* GetNextTickleState_t)(void* provider, PCWSTR appId, DWORD* state);
static IsAnimatableTile_t g_IsAnimatableTile;
static GetNextTickleState_t g_GetNextTickleState;

static thread_local bool t_inIsAnimatable;
typedef BOOL(WINAPI* GetWindowRect_t)(HWND, LPRECT);
static GetWindowRect_t g_GetWindowRect;

static BOOL WINAPI Diag_GetWindowRect(HWND hwnd, LPRECT rc)
{
	BOOL r = g_GetWindowRect(hwnd, rc);
	if (t_inIsAnimatable && rc)
	{
		wchar_t cls[64] = L"";
		GetClassNameW(hwnd, cls, ARRAYSIZE(cls));
		DWORD cloaked = 0;
		DwmGetWindowAttribute(hwnd, 14, &cloaked, sizeof(cloaked));
		Log(L"tiles:   GetWindowRect(%p %s vis=%d cloak=%lu) -> %ld,%ld-%ld,%ld", hwnd, cls, IsWindowVisible(hwnd), cloaked, rc->left, rc->top, rc->right, rc->bottom);
	}
	return r;
}

static HRESULT __fastcall Diag_IsAnimatableTile(void* tickle, UINT tileId, bool* animatable)
{
	t_inIsAnimatable = true;
	HRESULT hr = g_IsAnimatableTile(tickle, tileId, animatable);
	t_inIsAnimatable = false;
	Log(L"tiles: _IsAnimatableTile(%u) -> 0x%08X animatable=%d", tileId, hr, animatable ? *animatable : -1);
	return hr;
}

static HRESULT __fastcall Diag_GetNextTickleState(void* provider, PCWSTR appId, DWORD* state)
{
	HRESULT hr = g_GetNextTickleState(provider, appId, state);
	Log(L"tiles: provider %p (kind %lu) GetNextTickleNotificationState('%s') -> 0x%08X state=0x%lX", provider,
		provider ? *(DWORD*)((BYTE*)provider + 0x6C) : 0, appId ? appId : L"", hr, state ? *state : 0);
	return hr;
}

typedef HRESULT(__fastcall* ElementBounds_t)(void* element, RECT* rc);
static ElementBounds_t g_ElementBounds;
static HRESULT __fastcall Diag_ElementBounds(void* element, RECT* rc)
{
	HRESULT hr = g_ElementBounds(element, rc);
	if (t_inIsAnimatable && rc)
	{
		BYTE* tw = (BYTE*)GetModuleHandleW(L"twinui.dll");
		void** vt = *(void***)element;
		Log(L"tiles:   DUI_GetElementScreenBounds(%p vtbl twinui+0x%IX, QI twinui+0x%IX) -> 0x%08X %ld,%ld-%ld,%ld", element,
			(BYTE*)vt - tw, (BYTE*)vt[0xC8 / 8] - tw, hr, rc->left, rc->top, rc->right, rc->bottom);
	}
	return hr;
}

static GetNextTickleState_t g_CtlNextState, g_ModelNextState;
static HRESULT __fastcall Diag_CtlNextState(void* p, PCWSTR appId, DWORD* state)
{
	HRESULT hr = g_CtlNextState(p, appId, state);
	Log(L"tiles:   CTileController::GetNextTickleNotificationState('%s') -> 0x%08X state=0x%lX", appId ? appId : L"", hr, state ? *state : 0);
	return hr;
}
static HRESULT __fastcall Diag_ModelNextState(void* p, PCWSTR appId, DWORD* state)
{
	HRESULT hr = g_ModelNextState(p, appId, state);
	Log(L"tiles:   CTileModel::GetNextTickleNotificationState('%s') -> 0x%08X state=0x%lX", appId ? appId : L"", hr, state ? *state : 0);
	return hr;
}
typedef bool(__fastcall* IsPeek_t)(void* el, bool b);
static IsPeek_t g_IsPeek;
static bool __fastcall Diag_IsPeek(void* el, bool b)
{
	bool r = g_IsPeek(el, b);
	Log(L"tiles:   NextTileMovementIsPeek -> %d", r);
	return r;
}

typedef void*(__fastcall* Cast_t)(void* element);
static Cast_t g_CastPeekable;
static void* __fastcall Diag_CastPeekable(void* element)
{
	void* r = g_CastPeekable(element);
	if (t_inIsAnimatable)
	{
		// DirectUI::Element::GetClassInfoW is the first virtual after the destructor... log the class name instead
		Log(L"tiles:   element_interface_cast<IPeekableGridElement>(%p) -> %p", element, r);
	}
	return r;
}

void Tiles_InstallDiagnostics(BYTE* twinui)
{
	MH_CreateHook(twinui + 0x2C947C, (void*)Diag_CastPeekable, (void**)&g_CastPeekable);
	MH_CreateHook(twinui + 0x1A40D0, (void*)Diag_ElementBounds, (void**)&g_ElementBounds);
	MH_CreateHook(twinui + 0x2CC890, (void*)Diag_CtlNextState, (void**)&g_CtlNextState);
	MH_CreateHook(twinui + 0x2CC8F0, (void*)Diag_ModelNextState, (void**)&g_ModelNextState);
	MH_CreateHook(twinui + 0x2C7C40, (void*)Diag_IsPeek, (void**)&g_IsPeek);
	// twinui 6.3.9600.20363 only (RVAs from the 18819 symbols via function matching)
	MH_CreateHook(twinui + 0x197530, (void*)Diag_IsAnimatableTile, (void**)&g_IsAnimatableTile);
	MH_CreateHook(twinui + 0x2CCF30, (void*)Diag_GetNextTickleState, (void**)&g_GetNextTickleState);
	g_GetWindowRect = (GetWindowRect_t)PatchImport((HMODULE)twinui, "GetWindowRect", (void*)Diag_GetWindowRect);
}
