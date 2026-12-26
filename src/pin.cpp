#include "common.h"
#include "MinHook.h"
#include <shlobj.h>

// Dragging onto the start button (CPearl's IDropTarget), as on RT 8.1 Update 3.
//
// x64 CPearl::DragEnter / Drop are stubs: their start-menu branches ("if (CTray::IsStartMenuMode())") were
// compiled out. The ARM versions (explorer 6.3.9600.18010), rebuilt here:
//   DragEnter: unless REST_NOCHANGESTARMENU, if the start pin list says IPinnedList2::IsPinnable(obj, 2):
//              effect = DROPEFFECT_LINK, drop description "Pin to %1" / "Start list" (strings 0x1FF/0x552),
//              start the auto-open timer (pearl timer 0xC, 1 s: x64 CPearl::v_WndProc still opens Start on it),
//              then the drag image helper and the pearl's drop animation;
//   Drop:      GetPinnableInfo(obj, 2) -> pidl; Modify(pidl, NULL); Modify(NULL, pidl) - i.e. pin at the top.
//
// `self` is the IDropTarget sub-object of CPearl (pearl + 0x28): x64 DragOver reads the effect at self+0x70 and the
// drop-animation helper at self+0x90; the start button window is at self-0x20 (pearl + 0x08).

static const CLSID c_CLSID_StartMenuPin = { 0xA2A9545D, 0xA0C2, 0x42B4, { 0x97, 0x08, 0xA0, 0xB2, 0xBA, 0xDD, 0x77, 0xC8 } };

MIDL_INTERFACE("BBD20037-BC0E-42F1-913F-E2936BB0EA0C")
IPinnedList2 : public IUnknown
{
	STDMETHOD(EnumObjects)(IEnumFullIDList**) PURE;
	STDMETHOD(Modify)(PCIDLIST_ABSOLUTE, PCIDLIST_ABSOLUTE) PURE;
	STDMETHOD(GetChangeCount)(ULONG*) PURE;
	STDMETHOD(GetPinnableInfo)(IDataObject*, int, IShellItem2**, IShellItem**, PWSTR*, INT*) PURE;
	STDMETHOD(IsPinnable)(IDataObject*, int) PURE;
};

namespace rva
{
	const DWORD CPearl_DragEnter = 0x000FCF40;
	const DWORD CPearl_Drop = 0x000FCFF0;
	const DWORD DADHelper_DragEnter = 0x00097C50;
	const DWORD imp_DAD_DragLeave = 0x001C0BA0;
}

const size_t c_offDropEffect = 0x70;
const size_t c_offDropAnimation = 0x90;
const size_t c_offButtonHwnd = (size_t)-0x20;
const UINT_PTR c_idAutoOpenTimer = 0xC;
const int c_pinFlags = 2; // what explorer passes on ARM

typedef HRESULT(__fastcall* DragEnter_t)(BYTE* self, IDataObject* obj, DWORD keys, POINTL pt, DWORD* effect);
typedef HRESULT(__fastcall* Drop_t)(BYTE* self, IDataObject* obj, DWORD keys, POINTL pt, DWORD* effect);
typedef void(__fastcall* DADHelper_DragEnter_t)(HWND hwnd, POINTL pt, IDataObject* obj);
typedef BOOL(WINAPI* DAD_DragLeave_t)();

static BYTE* g_base;
static DragEnter_t g_DragEnter;
static Drop_t g_Drop;
static IPinnedList2* g_pinList; // tray thread only

static IPinnedList2* PinList()
{
	if (!g_pinList)
	{
		HRESULT hr = CoCreateInstance(c_CLSID_StartMenuPin, NULL, CLSCTX_INPROC_SERVER, __uuidof(IPinnedList2), (void**)&g_pinList);
		if (FAILED(hr))
			Log(L"pin: start menu pin list not available (0x%08X)", hr);
	}
	return g_pinList;
}

static void SetDropDescription(IDataObject* obj)
{
	HINSTANCE rt = Resources_GetRtMui();
	DROPDESCRIPTION dd = {};
	dd.type = DROPIMAGE_LINK;
	if (!rt || !LoadStringW(rt, 0x1FF, dd.szMessage, ARRAYSIZE(dd.szMessage)) || !LoadStringW(rt, 0x552, dd.szInsert, ARRAYSIZE(dd.szInsert)))
		return;

	FORMATETC fmt = { (CLIPFORMAT)RegisterClipboardFormatW(CFSTR_DROPDESCRIPTION), NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
	STGMEDIUM med = { TYMED_HGLOBAL };
	med.hGlobal = GlobalAlloc(GHND, sizeof(dd));
	if (!med.hGlobal)
		return;
	if (void* p = GlobalLock(med.hGlobal))
	{
		memcpy(p, &dd, sizeof(dd));
		GlobalUnlock(med.hGlobal);
	}
	if (FAILED(obj->SetData(&fmt, &med, TRUE)))
		ReleaseStgMedium(&med);
}

static HRESULT __fastcall Hook_DragEnter(BYTE* self, IDataObject* obj, DWORD keys, POINTL pt, DWORD* effect)
{
	HRESULT hr = g_DragEnter(self, obj, keys, pt, effect); // stock: effect = none
	if (!StartMenu_IsMenuModeActive() || !obj || !effect)
		return hr;

	HWND hwndButton = *(HWND*)(self + c_offButtonHwnd);
	if (!SHRestricted(REST_NOCHANGESTARMENU))
	{
		IPinnedList2* pins = PinList();
		if (pins && pins->IsPinnable(obj, c_pinFlags) == S_OK)
		{
			*(DWORD*)(self + c_offDropEffect) = DROPEFFECT_LINK;
			SetDropDescription(obj);
		}
		*effect &= *(DWORD*)(self + c_offDropEffect);

		RECT rc;
		POINT p = { pt.x, pt.y };
		if (GetWindowRect(hwndButton, &rc) && PtInRect(&rc, p))
			SetTimer(hwndButton, c_idAutoOpenTimer, 1000, NULL); // CPearl::_StartAutoOpenTimer
	}

	if (IUnknown* anim = *(IUnknown**)(self + c_offDropAnimation))
	{
		typedef HRESULT(__fastcall* AnimDrag_t)(IUnknown*, LONG, LONG);
		((AnimDrag_t)(*(void***)anim)[7])(anim, pt.x, pt.y);
	}
	((DADHelper_DragEnter_t)(g_base + rva::DADHelper_DragEnter))(hwndButton, pt, obj);
	return S_OK;
}

static HRESULT __fastcall Hook_Drop(BYTE* self, IDataObject* obj, DWORD keys, POINTL pt, DWORD* effect)
{
	HRESULT hr = g_Drop(self, obj, keys, pt, effect); // stock: kills the auto-open timer
	if (!StartMenu_IsMenuModeActive() || !obj)
		return hr;

	hr = E_FAIL;
	IPinnedList2* pins = PinList();
	IShellItem2* item = nullptr;
	PWSTR text = nullptr;
	if (pins && pins->GetPinnableInfo(obj, c_pinFlags, &item, NULL, &text, NULL) == S_OK && item)
	{
		PIDLIST_ABSOLUTE pidl = nullptr;
		if (SUCCEEDED(SHGetIDListFromObject(item, &pidl)))
		{
			pins->Modify(pidl, NULL);        // remove if already pinned
			hr = pins->Modify(NULL, pidl);   // pin at the top
			Log(L"pin: dropped item pinned to the start menu -> 0x%08X", hr);
			ILFree(pidl);
		}
	}
	SafeRelease(&item);
	CoTaskMemFree(text);
	(*(DAD_DragLeave_t*)(g_base + rva::imp_DAD_DragLeave))();
	return SUCCEEDED(hr) ? S_OK : hr;
}

// "Pin to Start list" (shell32 CStartMenuPin, the context menu handler of the menu's pinned list).
// RT CStartMenuPin::v_ShouldHideMenu(flags): hide unless the menu is enabled and the context menu was asked for
// extended verbs (CMF_EXTENDEDVERBS 0x100, Shift+right-click) or with 0x800 (what twinui uses for a tile's menu,
// where the verb becomes "Pin to/Unpin from Start list"). x64: slot 15 of the handler's internal vtable is a shared
// "return TRUE" stub, so the verb never appears. The vtable slot is redirected (the stub itself is shared code).
const int c_slotShouldHideMenu = 15;
typedef int(__fastcall* ShouldHideMenu_t)(void* self, UINT flags);
static ShouldHideMenu_t g_ShouldHideMenu;

static int __fastcall Hook_ShouldHideMenu(void* self, UINT flags)
{
	if (StartMenu_IsMenuModeActive() && (flags & 0x900))
		return FALSE;
	return g_ShouldHideMenu(self, flags);
}

static void EnableStartListVerb()
{
	// the handler is apartment-threaded: from an MTA we'd get a proxy without the internal interface
	HRESULT hrInit = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
	IUnknown* pin = nullptr;
	HRESULT hr = CoCreateInstance(c_CLSID_StartMenuPin, NULL, CLSCTX_INPROC_SERVER, IID_IShellExtInit, (void**)&pin);
	if (SUCCEEDED(hr))
	{
		void** slot = *(void***)pin + c_slotShouldHideMenu;
		BYTE* stub = (BYTE*)*slot;
		// expected: mov eax,1 / ret
		if (stub[0] == 0xB8 && *(DWORD*)(stub + 1) == 1 && stub[5] == 0xC3)
		{
			DWORD old;
			if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old))
			{
				g_ShouldHideMenu = (ShouldHideMenu_t)*slot;
				*slot = (void*)Hook_ShouldHideMenu;
				VirtualProtect(slot, sizeof(void*), old, &old);
				Log(L"pin: \"Pin to Start list\" verb enabled (CStartMenuPin vtable slot %d)", c_slotShouldHideMenu);
			}
		}
		else
			Log(L"pin: CStartMenuPin vtable slot %d is not the expected stub - verb left alone", c_slotShouldHideMenu);
		pin->Release();
	}
	else
		Log(L"pin: CStartMenuPin not available (0x%08X)", hr);
	if (SUCCEEDED(hrInit))
		CoUninitialize();
}

void Pin_Install(BYTE* base)
{
	EnableStartListVerb();
	g_base = base;
	if (MH_CreateHook(base + rva::CPearl_DragEnter, (void*)Hook_DragEnter, (void**)&g_DragEnter) != MH_OK
		|| MH_CreateHook(base + rva::CPearl_Drop, (void*)Hook_Drop, (void**)&g_Drop) != MH_OK)
		Log(L"pin: hooking CPearl::DragEnter/Drop failed");
}
