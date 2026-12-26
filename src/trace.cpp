#include "common.h"
#include "MinHook.h"
#include <stdio.h>
#include <wchar.h>

// Diagnostic tracing of the start menu construction path.
// Each traced function is hooked with a generic pass-through that logs its arguments and return value.
// The pass-through declares 8 integer/pointer parameters: on x64 the first four come from registers and the
// rest from the caller's outgoing-argument area, so a function with fewer parameters simply ignores the extras.
// (None of the traced functions take floating-point arguments.)

typedef INT_PTR(__fastcall* Fn8)(void*, void*, void*, void*, void*, void*, void*, void*);

struct TraceTarget
{
	DWORD rva;
	const wchar_t* name;
	int guidArg; // 1-based index of an argument that points to a GUID (logged as text), 0 = none
	int outObjArg; // 1-based index of an out-pointer argument; the returned object's vtable RVAs are logged
	Fn8 original;
	bool twinui;   // RVA in twinui.dll 6.3.9600.20363 (developer machine only; checked by PDB GUID)
};

// explorer.exe 6.3.9600.18460
static TraceTarget g_targets[] =
{
	{ 0x0010AD40, L"CDesktopHost::Build" },
	{ 0x0010DE88, L"CDesktopHost::_Create" },
	{ 0x00111F2C, L"CDesktopHost::_Register" },
	{ 0x0010F344, L"CDesktopHost::_GetStartMenuTheme" },
	{ 0x0012C370, L"CStartMenuLayout::LoadPanelMetrics" },
	{ 0x0012C810, L"CStartMenuLayout::_LoadPaneDefaults" },
	{ 0x00110ECC, L"CDesktopHost::_OnCreate" },
	{ 0x0010FBD0, L"CDesktopHost::_InitializeTypeToSearch" },
	{ 0x0011318C, L"CDesktopHost::_ShowSearchPane" },
	{ 0x0010D100, L"CDesktopHost::_AcquireSearchPaneWindow" },
	{ 0x0010D028, L"CDesktopHost::_AcquireSearchPaneActivationToken" },
	{ 0x00112D30, L"CDesktopHost::_SetTypeToSearchOptions" },
	{ 0x0010F6F4, L"CDesktopHost::_InitializeDComp" },
	{ 0x0010F8D8, L"CDesktopHost::_InitializeDCompBorders" },
	{ 0x0012E408, L"CAnimationEngine::CreateInstance" },
	{ 0x0012FE50, L"CAnimationManager::CreateInstance" },
	{ 0x0011CB40, L"CStartMenuGridPane::CreatePane" },
	{ 0x0011D8B0, L"CStartMenuGridPane::OnSize" },
	{ 0x0011D700, L"CStartMenuGridPane::OnControlHostingReady" },
	{ 0x0011D790, L"CStartMenuGridPane::OnControlUIReady" },
	{ 0x0011D470, L"CStartMenuGridPane::GetControl", 1 },
	{ 0x0013F160, L"CGridPaneResizeController::PerformInitialResize" },
	{ 0x0013EE10, L"CGridPaneResizeController::GetDesiredSize" },
	{ 0x0013EDD0, L"CGridPaneResizeController::GetDefaultWidth" },
	{ 0x0013EBB0, L"CGridPaneResizeController::ChangePaneWidth" },
	{ 0x0013EB00, L"CGridPaneResizeController::ChangePaneHeight" },
	{ 0x0013F2C0, L"CResizableDuiHostElement::SetHeight" },
	{ 0x0013F2F0, L"CResizableDuiHostElement::SetWidth" },
	{ 0x00141360, L"CStartMenuHeaderPane::CreatePane" },
	{ 0x00141B50, L"CStartMenuHeaderPane::_InitializeHostElement" },
	{ 0x00141C88, L"CStartMenuHeaderPane::_InitializePowerButton" },
	{ 0x0010D290, L"CDesktopHost::_AddImmersiveControls" },
	{ 0x0010D380, L"CDesktopHost::_AddWin32Controls" },
	{ 0x00113C00, L"CreateStartMenuPane", 1, 3 },
	{ 0x00109C14, L"WRL::Details::GetClassObject", 3 },
	{ 0x0011E870, L"CMorePrograms::CreatePane" },
	{ 0x0012CE50, L"CStartMenuLayout::_LoadResourceInt" },
	{ 0x0012C740, L"CStartMenuLayout::_GetPaneDimensions" },
	{ 0x0012C0D8, L"CStartMenuLayout::ComputeViewStates" },
	{ 0x0012BCD4, L"CStartMenuLayout::ComputeActualSize" },
	{ 0x0010C240, L"CDesktopHost::Popup" },
	{ 0x0011F52C, L"CMorePrograms::_OnCreate" },
	// twinui.dll 6.3.9600.20363 (names from the 18819 PDB via function matching)
	{ 0x004332D0, L"twinui CStartMenuHost::CreateControl", 0, 0, nullptr, true },
	{ 0x00434320, L"twinui CStartMenuHost::SetItemCollection", 0, 0, nullptr, true },
	{ 0x004343B0, L"twinui CStartMenuHost::SetSite", 0, 0, nullptr, true },
	{ 0x00434578, L"twinui CStartMenuHost::_CreateMvcComponents", 0, 0, nullptr, true },
	{ 0x00434EB0, L"twinui CStartMenuHost::_InitializeMvcComponents", 0, 0, nullptr, true },
	{ 0x004340E0, L"twinui CStartMenuHost::RefreshContents", 0, 0, nullptr, true },
	{ 0x00433D80, L"twinui CStartMenuHost::OnHostShowing", 0, 0, nullptr, true },
	{ 0x00433E40, L"twinui CStartMenuHost::OnHostShown", 0, 0, nullptr, true },
	{ 0x00434070, L"twinui CStartMenuHost::OnVisibleRealized", 0, 0, nullptr, true },
	{ 0x0014E404, L"twinui CHostElement::Create", 0, 0, nullptr, true },
	{ 0x0013BCF0, L"twinui CTileHost::SetItemCollection", 0, 0, nullptr, true },
	{ 0x0012E6C0, L"twinui CTileHost::_SetPresentationModeForCurrentView", 0, 0, nullptr, true },
	{ 0x0012D5E0, L"twinui CTileHost::OnTileCountAvailable", 0, 0, nullptr, true },
	{ 0x00043220, L"twinui CLiveTileDataProvider::SubscribeToTiles", 0, 0, nullptr, true },
	{ 0x004256D8, L"twinui CAppShellFolderBase<AppsFolder>::_AssocCreateItem", 0, 0, nullptr, true },
	{ 0x00062E10, L"twinui CTileModel::OnItemsAdded", 0, 0, nullptr, true },
	{ 0x000FC070, L"twinui CTileModel::OnItemCountAvailable", 0, 0, nullptr, true },
	{ 0x000E8260, L"twinui CTileModel::OnCollectionRefreshed", 0, 0, nullptr, true },
	{ 0x000EE5C0, L"twinui CTileModel::GetTileCount", 0, 0, nullptr, true },
	{ 0x00442120, L"twinui CTileModel::SetItemView", 0, 0, nullptr, true },
	{ 0x000FBD20, L"twinui CGridModelModify::OnTileCountAvailable", 0, 0, nullptr, true },
	{ 0x000FBF00, L"twinui CGridModelModify::OnTileCountAvailableDone", 0, 0, nullptr, true },
	{ 0x000E90D0, L"twinui CGridModelModify::OnTileSetRefreshed", 0, 0, nullptr, true },
	{ 0x005EF780, L"twinui CGridModelModify::SetItemView", 0, 0, nullptr, true },
	{ 0x00100288, L"twinui CTileModel_CreateInstance", 0, 0, nullptr, true },
	{ 0x001037F0, L"twinui CGridModelModify_Create", 0, 0, nullptr, true },
	{ 0x005F86FC, L"twinui CApplicationStartMenuTileLayout_Create", 0, 0, nullptr, true },
	{ 0x000ABB80, L"twinui CTileController::OnTilesLayoutUpdated", 0, 0, nullptr, true },
	{ 0x00062F70, L"twinui CTileController::OnTilesAdded", 0, 0, nullptr, true },
	{ 0x000FBC70, L"twinui CTileController::OnTileCountAvailable", 0, 0, nullptr, true },
	{ 0x000FD2F0, L"twinui CTileController::SetLayout", 0, 0, nullptr, true },
	{ 0x000E9260, L"twinui CTileController::OnTileSetRefreshed", 0, 0, nullptr, true },
	{ 0x0001B4A0, L"twinui CTileController::OnHostVisibleChanged", 0, 0, nullptr, true },
	{ 0x005F1240, L"twinui CTileController::EnsureTileCreated", 0, 0, nullptr, true },
	{ 0x005F2DE0, L"twinui CTileController::PerformRealization", 0, 0, nullptr, true },
	{ 0x001431A8, L"twinui CTimedTileEventDispatcher_Create", 0, 0, nullptr, true },
	{ 0x000645E0, L"twinui CTileView::SetSink", 0, 0, nullptr, true },
	{ 0x00064400, L"twinui CTileController::SetSink", 0, 0, nullptr, true },
	{ 0x001004D4, L"twinui CTileController_Create", 0, 0, nullptr, true },
	{ 0x0044E288, L"twinui CStartMenuView::Create", 0, 0, nullptr, true },
	{ 0x00192BB0, L"twinui CTimedTileEventDispatcher::UpdateTimers", 0, 0, nullptr, true },
	{ 0x005F9C8C, L"twinui CTimedTileEventDispatcher::_AreAnimatableTilesPresent", 0, 0, nullptr, true },
	{ 0x005F9BF0, L"twinui CTimedTileEventDispatcher::ProcessTickleTimer", 0, 0, nullptr, true },
	{ 0x001982A0, L"twinui CTileView::AreAnimatableTilesPresent", 0, 0, nullptr, true },
	{ 0x00467B30, L"twinui CTickle::OnAutoAnimateTiles", 0, 0, nullptr, true },
	{ 0x00455620, L"twinui CTileView::TickleTile", 0, 0, nullptr, true },
};

static const GUID c_twinui20363Pdb = { 0x5A49AA34, 0x69FD, 0x416D, { 0x91, 0x17, 0xAB, 0x21, 0xF2, 0x95, 0xAD, 0x4B } };

static bool IsTwinui20363(BYTE* base)
{
	if (!base)
		return false;
	auto dos = (IMAGE_DOS_HEADER*)base;
	auto nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
	auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
	auto dbg = (IMAGE_DEBUG_DIRECTORY*)(base + dir.VirtualAddress);
	for (DWORD i = 0; i < dir.Size / sizeof(*dbg); i++)
		if (dbg[i].Type == IMAGE_DEBUG_TYPE_CODEVIEW && *(DWORD*)(base + dbg[i].AddressOfRawData) == 'SDSR')
			return memcmp(base + dbg[i].AddressOfRawData + 4, &c_twinui20363Pdb, sizeof(GUID)) == 0;
	return false;
}

static volatile LONG g_depth = 0;

template <int N>
static INT_PTR __fastcall TraceHook(void* a, void* b, void* c, void* d, void* e, void* f, void* g, void* h)
{
	LONG depth = InterlockedIncrement(&g_depth);
	wchar_t guid[64] = L"";
	void* args[4] = { a, b, c, d };
	int gi = g_targets[N].guidArg;
	if (gi >= 1 && gi <= 4 && args[gi - 1] && !IsBadReadPtr(args[gi - 1], sizeof(GUID)))
		StringFromGUID2(*(GUID*)args[gi - 1], guid, ARRAYSIZE(guid));
	Log(L"%*s> %s(%p, %p, %p, %p) %s", (int)(depth * 2), L"", g_targets[N].name, a, b, c, d, guid);
	INT_PTR r = g_targets[N].original(a, b, c, d, e, f, g, h);
	Log(L"%*s< %s -> 0x%08IX", (int)(depth * 2), L"", g_targets[N].name, r);

	int oi = g_targets[N].outObjArg;
	if (oi >= 1 && oi <= 4 && args[oi - 1] && !IsBadReadPtr(args[oi - 1], sizeof(void*)))
	{
		void* obj = *(void**)args[oi - 1];
		if (obj && !IsBadReadPtr(obj, sizeof(void*)))
		{
			BYTE* base = (BYTE*)GetModuleHandleW(NULL);
			void** vtbl = *(void***)obj;
			wchar_t slots[256] = L"";
			for (int i = 0; i < 12 && !IsBadReadPtr(&vtbl[i], sizeof(void*)); i++)
			{
				wchar_t one[24];
				swprintf_s(one, L" [%d]=%IX", i, (BYTE*)vtbl[i] - base);
				wcscat_s(slots, one);
			}
			Log(L"%*s  object %p vtable rva %IX:%s", (int)(depth * 2), L"", obj, (BYTE*)vtbl - base, slots);
		}
	}
	InterlockedDecrement(&g_depth);
	return r;
}

template <int N>
static void InstallFrom(BYTE* base, BYTE* twinui)
{
	if constexpr (N < (int)ARRAYSIZE(g_targets))
	{
		BYTE* b = g_targets[N].twinui ? twinui : base;
		if (!b)
		{
			InstallFrom<N + 1>(base, twinui);
			return;
		}
		MH_STATUS st = MH_CreateHook(b + g_targets[N].rva, (void*)&TraceHook<N>, (void**)&g_targets[N].original);
		if (st != MH_OK)
			Log(L"trace: hook %s failed: %S", g_targets[N].name, MH_StatusToString(st));
		InstallFrom<N + 1>(base, twinui);
	}
}

// Called after the build check has passed and MinHook is initialised; hooks are enabled by the caller.
void Trace_Install(BYTE* base)
{
	DWORD enabled = 0, cb = sizeof(enabled); // off by default; HKCU\Software\rtstart81\Trace=1 to turn on
	RegGetValueW(HKEY_CURRENT_USER, L"Software\\rtstart81", L"Trace", RRF_RT_REG_DWORD, NULL, &enabled, &cb);
	if (!enabled)
		return;
	BYTE* twinui = (BYTE*)GetModuleHandleW(L"twinui.dll");
	if (!IsTwinui20363(twinui))
		twinui = nullptr;
	InstallFrom<0>(base, twinui);
	if (twinui)
		Tiles_InstallDiagnostics(twinui);
	Log(L"trace: %u functions traced (HKCU\\Software\\rtstart81\\Trace=1)", (unsigned)ARRAYSIZE(g_targets));
}
