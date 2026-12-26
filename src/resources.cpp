#include "common.h"
#include "MinHook.h"

// Resource fallback: the x64 explorer.exe.mui lacks the strings, dialogs and menus that RT 8.1 Update 3 added
// (e.g. string tables 3635/3636 with "All Apps", dialogs 1333/1334 of the Start menu tab). Without them parts of
// the menu fail to create - CMorePrograms::_OnCreate, for instance, returns -1 if LoadString(0xE322...) fails.
//
// The missing resources are served from the user's own copy of the RT explorer.exe.mui (imported from the
// KB3033055 package with "rtstart81.exe --import", stored in <dir of rtstart81.dll>\rt\<locale>\).
// Only explorer.exe's own calls are redirected (IAT patch), and only when the stock resource doesn't exist.

static HMODULE g_explorer;
static HMODULE g_rtMui;        // RT explorer.exe.mui
static HMODULE g_twinui;
static HMODULE g_shell32;
static HMODULE g_rtTwinuiMui;  // RT twinui.dll.mui
static HMODULE g_rtShell32Mui; // RT shell32.dll.mui

// LoadStringW is redirected in the IATs of explorer.exe, twinui.dll (its own strings, e.g. the start menu user
// tile font/sizes 0x2EF0/0x2EF3/0x2EF6) and dui70.dll (DirectUI markup "resstr(...)" of both). The real function
// is called directly, so it doesn't matter which import each module used.
typedef int(WINAPI* LoadStringW_t)(HINSTANCE, UINT, LPWSTR, int);
static LoadStringW_t g_LoadStringW;

static int WINAPI Hook_LoadStringW(HINSTANCE hInstance, UINT uID, LPWSTR lpBuffer, int cchBufferMax)
{
	int r = g_LoadStringW(hInstance, uID, lpBuffer, cchBufferMax);
	if (r == 0 && hInstance)
	{
		HMODULE rt = hInstance == g_explorer ? g_rtMui : hInstance == g_twinui ? g_rtTwinuiMui
			: hInstance == g_shell32 ? g_rtShell32Mui : NULL;
		if (rt)
		{
			r = g_LoadStringW(rt, uID, lpBuffer, cchBufferMax);
			Log(L"resource fallback: %s string 0x%X %s", hInstance == g_explorer ? L"explorer" : hInstance == g_twinui ? L"twinui" : L"shell32", uID,
				r ? L"taken from the RT .mui" : L"missing there too");
		}
	}
	return r;
}

// Dialog templates that only exist in the RT explorer.exe.mui (e.g. 1333 "Customize Start Menu", opened by
// CCustomizeStartMenuDlg::DoModal from the Start menu tab)
typedef INT_PTR(WINAPI* DialogBoxParamW_t)(HINSTANCE, LPCWSTR, HWND, DLGPROC, LPARAM);
static DialogBoxParamW_t g_DialogBoxParamW;

static INT_PTR WINAPI Hook_DialogBoxParamW(HINSTANCE hInstance, LPCWSTR lpTemplateName, HWND hWndParent, DLGPROC lpDialogFunc, LPARAM dwInitParam)
{
	if (g_rtMui && hInstance == g_explorer && !FindResourceW(hInstance, lpTemplateName, RT_DIALOG)
		&& FindResourceW(g_rtMui, lpTemplateName, RT_DIALOG))
	{
		Log(L"resource fallback: dialog %u taken from the RT explorer.exe.mui", (unsigned)(ULONG_PTR)lpTemplateName);
		hInstance = g_rtMui;
	}
	return g_DialogBoxParamW(hInstance, lpTemplateName, hWndParent, lpDialogFunc, dwInitParam);
}

// Theme fallback: Windows 8 removed the start menu classes (StartPanel & co.) from aero.msstyles, so the
// menu's GetThemeFont(..., TMT_FONT) calls fail. CMorePrograms::_OnCreate then measures text with a NULL
// font, gets a zero height and refuses to create its window. Like RTShell, fall back to the system menu font.
typedef HRESULT(WINAPI* GetThemeFont_t)(HANDLE, HDC, int, int, int, LOGFONTW*);
static GetThemeFont_t g_GetThemeFont;
const int c_TMT_FONT = 210;

static HRESULT WINAPI Hook_GetThemeFont(HANDLE hTheme, HDC hdc, int iPartId, int iStateId, int iPropId, LOGFONTW* pFont)
{
	HRESULT hr = g_GetThemeFont(hTheme, hdc, iPartId, iStateId, iPropId, pFont);
	if (FAILED(hr) && iPropId == c_TMT_FONT && pFont)
	{
		NONCLIENTMETRICSW ncm = { sizeof(ncm) };
		if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0))
		{
			*pFont = ncm.lfMenuFont;
			Log(L"theme fallback: font for part %d/%d -> system menu font", iPartId, iStateId);
			hr = S_OK;
		}
	}
	return hr;
}

// ---------------------------------------------------------------------------------------------
// Theme diagnostics: remember which class each HTHEME was opened for, and log every failing property query.
// ---------------------------------------------------------------------------------------------
struct ThemeName { HANDLE theme; wchar_t cls[64]; };
static ThemeName g_themeNames[64];
static LONG g_themeNameNext;

static const wchar_t* ThemeClass(HANDLE hTheme)
{
	for (auto& t : g_themeNames)
		if (t.theme == hTheme)
			return t.cls;
	return L"?";
}

// ---------------------------------------------------------------------------------------------
// RT theme: the Windows 8.1 aero.msstyles still has the start menu classes, but lacks most of their parts
// (e.g. StartPanelPriv parts 13-32: margins, sizes, colours), so the menu's layout collapses to zero-width
// panes. The RT 8.1 Update 3 aero.msstyles (imported from the user's KB3033055 package into rt\theme\) has
// them. It is loaded privately - the same uxtheme private exports explorer7 uses - and only the start menu
// classes are opened from it; everything else keeps using the system theme.
// ---------------------------------------------------------------------------------------------
struct UXTHEMEFILE
{
	char header[7]; // "thmfile"
	LPVOID sharableSectionView;
	HANDLE hSharableSection;
	LPVOID nsSectionView;
	HANDLE hNsSection;
	char end[3];    // "end"
};
typedef HRESULT(WINAPI* GetThemeDefaults_t)(LPCWSTR, LPWSTR, DWORD, LPWSTR, DWORD);
typedef HRESULT(WINAPI* LoaderLoadTheme_t)(HANDLE, HINSTANCE, LPCWSTR, LPCWSTR, LPCWSTR, HANDLE*, LPWSTR, int, HANDLE*, LPWSTR, int, PVOID, HANDLE*, int, int, BOOL);
typedef HANDLE(WINAPI* OpenThemeDataFromFile_t)(UXTHEMEFILE*, HWND, LPCWSTR, DWORD);

static UXTHEMEFILE* g_rtTheme;
static OpenThemeDataFromFile_t g_OpenThemeDataFromFile;

static bool LoadRtTheme()
{
	wchar_t path[MAX_PATH];
	HMODULE self = NULL;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&LoadRtTheme, &self);
	GetModuleFileNameW(self, path, ARRAYSIZE(path));
	PathRemoveFileSpecW(path);
	PathAppendW(path, L"rt\\theme\\aero.msstyles");
	if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES)
	{
		Log(L"RT theme not found (%s) - run rtstart81.exe --import again", path);
		return false;
	}

	HMODULE ux = GetModuleHandleW(L"uxtheme.dll");
	auto pGetThemeDefaults = (GetThemeDefaults_t)GetProcAddress(ux, (LPCSTR)7);
	auto pLoaderLoadTheme = (LoaderLoadTheme_t)GetProcAddress(ux, (LPCSTR)92);
	g_OpenThemeDataFromFile = (OpenThemeDataFromFile_t)GetProcAddress(ux, (LPCSTR)16);
	if (!pGetThemeDefaults || !pLoaderLoadTheme || !g_OpenThemeDataFromFile)
	{
		Log(L"RT theme: uxtheme private exports missing");
		return false;
	}

	wchar_t color[MAX_PATH], size[MAX_PATH];
	HRESULT hr = pGetThemeDefaults(path, color, ARRAYSIZE(color), size, ARRAYSIZE(size));
	HANDLE hSharable = NULL, hNonSharable = NULL;
	if (SUCCEEDED(hr))
		hr = pLoaderLoadTheme(NULL, NULL, path, color, size, &hSharable, NULL, 0, &hNonSharable, NULL, 0, NULL, NULL, 0, 0, FALSE);
	if (FAILED(hr))
	{
		Log(L"RT theme: loading %s failed 0x%08X", path, hr);
		return false;
	}

	auto file = (UXTHEMEFILE*)calloc(1, sizeof(UXTHEMEFILE));
	memcpy(file->header, "thmfile", 7);
	memcpy(file->end, "end", 3);
	file->sharableSectionView = MapViewOfFile(hSharable, FILE_MAP_READ, 0, 0, 0);
	file->hSharableSection = hSharable;
	file->nsSectionView = MapViewOfFile(hNonSharable, FILE_MAP_READ, 0, 0, 0);
	file->hNsSection = hNonSharable;
	g_rtTheme = file;
	Log(L"RT theme: %s (%s, %s)", path, color, size);
	return true;
}

static bool IsStartMenuThemeClass(LPCWSTR cls)
{
	return cls && (StrStrIW(cls, L"StartPanel") || StrStrIW(cls, L"StartMenu") || StrStrIW(cls, L"SearchBox"));
}

typedef HANDLE(WINAPI* OpenThemeData_t)(HWND, LPCWSTR);
static OpenThemeData_t g_OpenThemeData;
static HANDLE WINAPI Hook_OpenThemeData(HWND hwnd, LPCWSTR cls)
{
	HANDLE h = NULL;
	if (g_rtTheme && IsStartMenuThemeClass(cls) && Settings_IsStartMenuEnabled())
	{
		HDC hdc = GetDC(NULL);
		int dpi = hdc ? GetDeviceCaps(hdc, LOGPIXELSX) : 96;
		if (hdc)
			ReleaseDC(NULL, hdc);
		h = g_OpenThemeDataFromFile(g_rtTheme, hwnd, cls, 2 | (dpi != 96 ? 1 : 0)); // same flags as explorer7
		Log(L"RT theme: %s -> %p", cls, h);
	}
	if (!h)
		h = g_OpenThemeData(hwnd, cls);
	if (h && cls)
	{
		LONG i = InterlockedIncrement(&g_themeNameNext) % ARRAYSIZE(g_themeNames);
		g_themeNames[i].theme = h;
		lstrcpynW(g_themeNames[i].cls, cls, ARRAYSIZE(g_themeNames[i].cls));
	}
	return h;
}

#define THEME_MISS(fn) Log(L"theme miss: " fn L"(%s, part %d, state %d, prop %d) -> 0x%08X", ThemeClass(hTheme), iPartId, iStateId, iPropId, hr)

typedef HRESULT(WINAPI* GetThemeMetric_t)(HANDLE, HDC, int, int, int, int*);
static GetThemeMetric_t g_GetThemeMetric;
static HRESULT WINAPI Hook_GetThemeMetric(HANDLE hTheme, HDC hdc, int iPartId, int iStateId, int iPropId, int* piVal)
{
	HRESULT hr = g_GetThemeMetric(hTheme, hdc, iPartId, iStateId, iPropId, piVal);
	if (FAILED(hr)) THEME_MISS(L"GetThemeMetric");
	return hr;
}

typedef HRESULT(WINAPI* GetThemeInt_t)(HANDLE, int, int, int, int*);
static GetThemeInt_t g_GetThemeInt;
static HRESULT WINAPI Hook_GetThemeInt(HANDLE hTheme, int iPartId, int iStateId, int iPropId, int* piVal)
{
	HRESULT hr = g_GetThemeInt(hTheme, iPartId, iStateId, iPropId, piVal);
	if (FAILED(hr)) THEME_MISS(L"GetThemeInt");
	return hr;
}

typedef HRESULT(WINAPI* GetThemeMargins_t)(HANDLE, HDC, int, int, int, LPCRECT, void*);
static GetThemeMargins_t g_GetThemeMargins;
static HRESULT WINAPI Hook_GetThemeMargins(HANDLE hTheme, HDC hdc, int iPartId, int iStateId, int iPropId, LPCRECT prc, void* pMargins)
{
	HRESULT hr = g_GetThemeMargins(hTheme, hdc, iPartId, iStateId, iPropId, prc, pMargins);
	if (FAILED(hr)) THEME_MISS(L"GetThemeMargins");
	return hr;
}

typedef HRESULT(WINAPI* GetThemeColor_t)(HANDLE, int, int, int, COLORREF*);
static GetThemeColor_t g_GetThemeColor;
static HRESULT WINAPI Hook_GetThemeColor(HANDLE hTheme, int iPartId, int iStateId, int iPropId, COLORREF* pColor)
{
	HRESULT hr = g_GetThemeColor(hTheme, iPartId, iStateId, iPropId, pColor);
	if (FAILED(hr)) THEME_MISS(L"GetThemeColor");
	return hr;
}

typedef HRESULT(WINAPI* GetThemePartSize_t)(HANDLE, HDC, int, int, LPCRECT, int, SIZE*);
static GetThemePartSize_t g_GetThemePartSize;
static HRESULT WINAPI Hook_GetThemePartSize(HANDLE hTheme, HDC hdc, int iPartId, int iStateId, LPCRECT prc, int eSize, SIZE* psz)
{
	HRESULT hr = g_GetThemePartSize(hTheme, hdc, iPartId, iStateId, prc, eSize, psz);
	int iPropId = eSize;
	if (FAILED(hr)) THEME_MISS(L"GetThemePartSize");
	return hr;
}

// Replaces an imported function (looked up by name, in any imported DLL) in one module's IAT
void* PatchImport(HMODULE module, const char* name, void* replacement)
{
	BYTE* base = (BYTE*)module;
	auto nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
	auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if (!dir.VirtualAddress)
		return nullptr;

	for (auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; imp++)
	{
		if (!imp->OriginalFirstThunk)
			continue;
		auto names = (IMAGE_THUNK_DATA*)(base + imp->OriginalFirstThunk);
		auto slots = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
		for (; names->u1.AddressOfData; names++, slots++)
		{
			if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal))
				continue;
			auto ibn = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
			if (strcmp((const char*)ibn->Name, name) != 0)
				continue;

			void* original = (void*)slots->u1.Function;
			DWORD old;
			if (VirtualProtect(&slots->u1.Function, sizeof(void*), PAGE_READWRITE, &old))
			{
				slots->u1.Function = (ULONG_PTR)replacement;
				VirtualProtect(&slots->u1.Function, sizeof(void*), old, &old);
				return original;
			}
			return nullptr;
		}
	}
	return nullptr;
}

// Indirect strings "@shell32.dll,-N" that only the RT shell32.dll.mui has. The "Customize Start Menu" tree
// (shell32 CRegTreeOptions) takes its labels from HKLM\...\Explorer\StartMenu\StartPanel\*\Text, e.g.
// "@shell32.dll,-30609" (x64 8.1 already has these keys, but not the strings, so the tree showed key names).
// Both ways of resolving such a string are covered: SHLoadIndirectString and RegLoadMUIStringW. The RT string is
// only used when the stock one fails.
static bool LoadRtShell32String(const wchar_t* source, wchar_t* out, UINT cchOut)
{
	if (!g_rtShell32Mui || !source || source[0] != L'@' || !out || !cchOut)
		return false;
	const wchar_t* comma = wcsrchr(source, L',');
	if (!comma || comma[1] != L'-' || !StrStrIW(source, L"shell32.dll"))
		return false;
	int id = StrToIntW(comma + 2);
	if (id <= 0)
		return false;
	return g_LoadStringW(g_rtShell32Mui, (UINT)id, out, (int)cchOut) > 0;
}

// two separate implementations: shlwapi's own, and kernelbase's (api-ms-win-core-shlwapi-obsolete, used by shell32)
typedef HRESULT(WINAPI* SHLoadIndirectString_t)(PCWSTR, PWSTR, UINT, void**);
static SHLoadIndirectString_t g_SHLoadIndirectString;
static SHLoadIndirectString_t g_SHLoadIndirectStringKB;

static HRESULT WINAPI Hook_SHLoadIndirectString(PCWSTR source, PWSTR out, UINT cchOut, void** reserved)
{
	HRESULT hr = g_SHLoadIndirectString(source, out, cchOut, reserved);
	if (FAILED(hr) && LoadRtShell32String(source, out, cchOut))
		hr = S_OK;
	return hr;
}

static HRESULT WINAPI Hook_SHLoadIndirectStringKB(PCWSTR source, PWSTR out, UINT cchOut, void** reserved)
{
	HRESULT hr = g_SHLoadIndirectStringKB(source, out, cchOut, reserved);
	if (FAILED(hr) && LoadRtShell32String(source, out, cchOut))
		hr = S_OK;
	return hr;
}

typedef LSTATUS(WINAPI* RegLoadMUIStringW_t)(HKEY, LPCWSTR, LPWSTR, DWORD, LPDWORD, DWORD, LPCWSTR);
static RegLoadMUIStringW_t g_RegLoadMUIStringW;

static LSTATUS WINAPI Hook_RegLoadMUIStringW(HKEY hKey, LPCWSTR value, LPWSTR out, DWORD cbOut, LPDWORD pcbData, DWORD flags, LPCWSTR dir)
{
	LSTATUS st = g_RegLoadMUIStringW(hKey, value, out, cbOut, pcbData, flags, dir);
	if (st != ERROR_SUCCESS && st != ERROR_MORE_DATA && out && cbOut >= sizeof(wchar_t))
	{
		wchar_t source[MAX_PATH];
		DWORD cb = sizeof(source) - sizeof(wchar_t), type = 0;
		if (RegQueryValueExW(hKey, value, NULL, &type, (BYTE*)source, &cb) == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ))
		{
			source[cb / sizeof(wchar_t)] = 0;
			if (LoadRtShell32String(source, out, cbOut / sizeof(wchar_t)))
			{
				if (pcbData)
					*pcbData = (lstrlenW(out) + 1) * sizeof(wchar_t);
				st = ERROR_SUCCESS;
			}
		}
	}
	return st;
}


static void HookExport(const wchar_t* module, const char* name, void* detour, void** original)
{
	HMODULE m = LoadLibraryW(module);
	void* target = m ? (void*)GetProcAddress(m, name) : nullptr; // resolves forwarders to the real code
	if (!target || MH_CreateHook(target, detour, original) != MH_OK)
		Log(L"could not hook %S", name);
}

// Windows.UI.Search resources: the x64 Windows.UI.Search.dll already has the Start menu search pane
// (StartMenuSearchPane, placement 3), but the x64 PRI files lack its resources (StartMenuSearchPane.xbf,
// StartMenuSearchBoxControl.xbf, "Start Menu Search", ...) - only RT 8.1 Update 3 shipped them, and MRM fails with
// ERROR_MRM_NO_CANDIDATE... (0x80073B0C). PRI files are architecture neutral, so when anything in explorer opens
//     %SystemRoot%\SystemResources\Windows.UI.Search\Windows.UI.Search.pri
//     %SystemRoot%\SystemResources\Windows.UI.Search\pris\Windows.UI.Search.<lang>.pri
// the user's RT copies (rt\search\windows.ui.search[.<lang>].pri, from --import) are opened instead.
// Nothing on disk is changed.
static wchar_t g_rtSearchDir[MAX_PATH];
static DWORD g_searchPriMode; // 1 = main + language PRIs, 2 = language PRIs only (pris\*.pri)

static bool MapSearchPri(LPCWSTR path, wchar_t* out, size_t cch)
{
	if (!*g_rtSearchDir || !path)
		return false;
	const wchar_t* tag = StrStrIW(path, L"\\SystemResources\\Windows.UI.Search\\");
	if (!tag)
		return false;
	if (g_searchPriMode == 2 && !StrStrIW(tag, L"\\pris\\"))
		return false; // keep the x64 main PRI (the Search charm's own XAML)
	const wchar_t* name = PathFindFileNameW(path);
	if (StrCmpNIW(name, L"Windows.UI.Search.", 18) != 0 || lstrcmpiW(PathFindExtensionW(name), L".pri") != 0)
		return false;
	wchar_t candidate[MAX_PATH];
	lstrcpynW(candidate, g_rtSearchDir, ARRAYSIZE(candidate));
	PathAppendW(candidate, name);
	if (GetFileAttributesW(candidate) == INVALID_FILE_ATTRIBUTES)
		return false;
	lstrcpynW(out, candidate, (int)cch);
	return true;
}

// MRT doesn't read a system component's PRI files directly: it uses a merged PRI built ahead of time
// (%SystemRoot%\rescache\_merged\<hash of the component>\<hash>.pri, or per user
// %LOCALAPPDATA%\Microsoft\Windows\PRICache\<hash>\...). That one holds the merged resource map with offsets into the data sections of the original
// files, and only the data is read from Windows.UI.Search[.<lang>].pri - so with the RT files swapped in, the x64 map
// points at the wrong strings (a font family resolves to "Web videos of ...") and has no candidates for the RT-only
// resources. The component's merge cache is redirected to a private folder, so MRT builds a fresh merge from the
// files it actually reads.
static const wchar_t c_searchMergeHash[] = L"\\2788343120\\"; // folder name MRT uses for Windows.UI.Search
static bool MapSearchMerge(LPCWSTR path, wchar_t* out, size_t cch)
{
	if (!*g_rtSearchDir || !path)
		return false;
	const wchar_t* hash = StrStrIW(path, c_searchMergeHash);
	if (!hash || !(StrStrIW(path, L"\\rescache\\_merged\\") || StrStrIW(path, L"\\PRICache\\")))
		return false;
	wchar_t candidate[MAX_PATH];
	lstrcpynW(candidate, g_rtSearchDir, ARRAYSIZE(candidate));
	PathAppendW(candidate, L"cache");
	PathAppendW(candidate, hash + lstrlenW(c_searchMergeHash));
	lstrcpynW(out, candidate, (int)cch);
	return true;
}

static bool g_searchTrace; // HKCU\Software\rtstart81\Trace=1: log PRI file traffic and WinRT failures

static bool IsPriTraffic(LPCWSTR path)
{
	return g_searchTrace && path && (StrStrIW(path, L".pri") || StrStrIW(path, L"rescache") || StrStrIW(path, L"PRICache"));
}

typedef HANDLE(WINAPI* CreateFileW_t)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
static CreateFileW_t g_CreateFileW;

static LPCWSTR MapSearchPath(LPCWSTR path, DWORD access, wchar_t* mapped, size_t cch)
{
	if (MapSearchMerge(path, mapped, cch))
		return mapped;
	if (!(access & (GENERIC_WRITE | FILE_WRITE_DATA)) && MapSearchPri(path, mapped, cch))
		return mapped;
	return path;
}

static HANDLE WINAPI Hook_CreateFileW(LPCWSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl)
{
	wchar_t mapped[MAX_PATH];
	LPCWSTR use = MapSearchPath(path, access, mapped, ARRAYSIZE(mapped));
	HANDLE h = g_CreateFileW(use, access, share, sa, disp, flags, tmpl);
	if (IsPriTraffic(path))
	{
		DWORD err = GetLastError();
		Log(L"CreateFileW(%s%s%s, acc 0x%X, disp %u) -> %s (%u)", path, use != path ? L" => " : L"", use != path ? use : L"",
			access, disp, h == INVALID_HANDLE_VALUE ? L"FAILED" : L"ok", err);
		SetLastError(err);
	}
	return h;
}

typedef HANDLE(WINAPI* CreateFile2_t)(LPCWSTR, DWORD, DWORD, DWORD, LPCREATEFILE2_EXTENDED_PARAMETERS);
static CreateFile2_t g_CreateFile2;

static HANDLE WINAPI Hook_CreateFile2(LPCWSTR path, DWORD access, DWORD share, DWORD disp, LPCREATEFILE2_EXTENDED_PARAMETERS ext)
{
	wchar_t mapped[MAX_PATH];
	LPCWSTR use = MapSearchPath(path, access, mapped, ARRAYSIZE(mapped));
	HANDLE h = g_CreateFile2(use, access, share, disp, ext);
	if (IsPriTraffic(path))
	{
		DWORD err = GetLastError();
		Log(L"CreateFile2(%s%s%s, acc 0x%X, disp %u) -> %s (%u)", path, use != path ? L" => " : L"", use != path ? use : L"",
			access, disp, h == INVALID_HANDLE_VALUE ? L"FAILED" : L"ok", err);
		SetLastError(err);
	}
	return h;
}

typedef BOOL(WINAPI* GetFileAttributesExW_t)(LPCWSTR, GET_FILEEX_INFO_LEVELS, LPVOID);
static GetFileAttributesExW_t g_GetFileAttributesExW;
static BOOL WINAPI Hook_GetFileAttributesExW(LPCWSTR path, GET_FILEEX_INFO_LEVELS level, LPVOID info)
{
	wchar_t mapped[MAX_PATH];
	LPCWSTR use = MapSearchPath(path, 0, mapped, ARRAYSIZE(mapped));
	BOOL ok = g_GetFileAttributesExW(use, level, info);
	if (IsPriTraffic(path))
	{
		DWORD err = GetLastError();
		Log(L"GetFileAttributesExW(%s%s) -> %d (%u)", path, use != path ? L" [mapped]" : L"", ok, err);
		SetLastError(err);
	}
	return ok;
}

typedef DWORD(WINAPI* GetFileAttributesW_t)(LPCWSTR);
static GetFileAttributesW_t g_GetFileAttributesW;
static DWORD WINAPI Hook_GetFileAttributesW(LPCWSTR path)
{
	wchar_t mapped[MAX_PATH];
	LPCWSTR use = MapSearchPath(path, 0, mapped, ARRAYSIZE(mapped));
	DWORD a = g_GetFileAttributesW(use);
	if (IsPriTraffic(path))
	{
		DWORD err = GetLastError();
		Log(L"GetFileAttributesW(%s%s) -> 0x%X", path, use != path ? L" [mapped]" : L"", a);
		SetLastError(err);
	}
	return a;
}

typedef HANDLE(WINAPI* FindFirstFileExW_t)(LPCWSTR, FINDEX_INFO_LEVELS, LPVOID, FINDEX_SEARCH_OPS, LPVOID, DWORD);
static FindFirstFileExW_t g_FindFirstFileExW;
static HANDLE WINAPI Hook_FindFirstFileExW(LPCWSTR path, FINDEX_INFO_LEVELS lvl, LPVOID data, FINDEX_SEARCH_OPS op, LPVOID filter, DWORD flags)
{
	wchar_t mapped[MAX_PATH];
	LPCWSTR use = MapSearchMerge(path, mapped, ARRAYSIZE(mapped)) ? mapped : path;
	HANDLE h = g_FindFirstFileExW(use, lvl, data, op, filter, flags);
	if (IsPriTraffic(path))
	{
		DWORD err = GetLastError();
		Log(L"FindFirstFileExW(%s%s) -> %s", path, use != path ? L" [mapped]" : L"", h == INVALID_HANDLE_VALUE ? L"none" : L"found");
		SetLastError(err);
	}
	return h;
}

// diagnostics for the search experiment: WinRT errors (XAML parse/bind errors are reported this way before
// Windows.UI.Xaml fails fast with STATUS_STOWED_EXCEPTION)
typedef BOOL(WINAPI* RoOriginateErrorW_t)(HRESULT, UINT, PCWSTR);
static RoOriginateErrorW_t g_RoOriginateErrorW;
static BOOL WINAPI Hook_RoOriginateErrorW(HRESULT hr, UINT len, PCWSTR msg)
{
	wchar_t text[512] = L"";
	if (msg)
		lstrcpynW(text, msg, (len && len + 1 < ARRAYSIZE(text)) ? (int)(len + 1) : (int)ARRAYSIZE(text));
	Log(L"WinRT error 0x%08X: %s", hr, text);
	return g_RoOriginateErrorW(hr, len, msg);
}
typedef BOOL(WINAPI* RoOriginateError_t)(HRESULT, void*);
static RoOriginateError_t g_RoOriginateError;
typedef PCWSTR(WINAPI* WindowsGetStringRawBuffer_t)(void*, UINT32*);
static BOOL WINAPI Hook_RoOriginateError(HRESULT hr, void* hstr)
{
	static WindowsGetStringRawBuffer_t raw = (WindowsGetStringRawBuffer_t)GetProcAddress(LoadLibraryW(L"combase.dll"), "WindowsGetStringRawBuffer");
	UINT32 n = 0;
	PCWSTR s = hstr && raw ? raw(hstr, &n) : L"";
	Log(L"WinRT error 0x%08X: %s", hr, s ? s : L"");
	return g_RoOriginateError(hr, hstr);
}

typedef void(WINAPI* RoFailFast_t)(HRESULT);
static RoFailFast_t g_RoFailFast;
static void WINAPI Hook_RoFailFast(HRESULT hr)
{
	void* frames[40];
	USHORT n = RtlCaptureStackBackTrace(0, ARRAYSIZE(frames), frames, NULL);
	wchar_t line[4096] = L"";
	for (USHORT i = 0; i < n; i++)
	{
		HMODULE mod = NULL;
		wchar_t name[MAX_PATH] = L"?", one[96];
		if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)frames[i], &mod))
			GetModuleFileNameW(mod, name, ARRAYSIZE(name));
		wsprintfW(one, L" %s+0x%X", PathFindFileNameW(name), (DWORD)((BYTE*)frames[i] - (BYTE*)mod));
		StrCatBuffW(line, one, ARRAYSIZE(line));
	}
	Log(L"RoFailFastWithErrorContext(0x%08X) on thread %lu:%s", hr, GetCurrentThreadId(), line);
	g_RoFailFast(hr);
}

typedef void(WINAPI* RaiseFailFast_t)(PEXCEPTION_RECORD, PCONTEXT, DWORD);
static RaiseFailFast_t g_RaiseFailFast;
static void WINAPI Hook_RaiseFailFast(PEXCEPTION_RECORD rec, PCONTEXT ctx, DWORD flags)
{
	void* frames[40];
	USHORT n = RtlCaptureStackBackTrace(0, ARRAYSIZE(frames), frames, NULL);
	wchar_t line[4096] = L"";
	for (USHORT i = 0; i < n; i++)
	{
		HMODULE mod = NULL;
		wchar_t name[MAX_PATH] = L"?", one[96];
		if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)frames[i], &mod))
			GetModuleFileNameW(mod, name, ARRAYSIZE(name));
		wsprintfW(one, L" %s+0x%X", PathFindFileNameW(name), (DWORD)((BYTE*)frames[i] - (BYTE*)mod));
		StrCatBuffW(line, one, ARRAYSIZE(line));
	}
	Log(L"RaiseFailFastException(code 0x%08X, params %lu: %IX %IX) on thread %lu:%s", rec ? rec->ExceptionCode : 0,
		rec ? rec->NumberParameters : 0, rec && rec->NumberParameters > 0 ? rec->ExceptionInformation[0] : 0,
		rec && rec->NumberParameters > 1 ? rec->ExceptionInformation[1] : 0, GetCurrentThreadId(), line);
	// stowed exceptions: ExceptionInformation[0] = array of STOWED_EXCEPTION_INFORMATION_V2*, [1] = count
	if (rec && rec->ExceptionCode == 0xC000027B && rec->NumberParameters >= 2)
	{
		void** stowed = (void**)rec->ExceptionInformation[0];
		for (ULONG_PTR i = 0; i < rec->ExceptionInformation[1] && i < 4; i++)
		{
			BYTE* info = (BYTE*)stowed[i];
			// V1/V2 header: size, signature; then ResultCode (HRESULT) at +8, ExceptionForm at +12 ...
			HRESULT code = *(HRESULT*)(info + 8);
			DWORD form = *(DWORD*)(info + 12) & 3;
			Log(L"  stowed[%Iu] hr 0x%08X form %lu nested type 0x%08X", i, code, form, *(DWORD*)(info + 40));
			if (form == 2 && *(PCWSTR*)(info + 16))
				Log(L"  stowed text: %s", *(PCWSTR*)(info + 16));
			if (form == 1) // stack trace form: ExceptionAddress +16, WordSize +24, Words +28, StackTrace +32
			{
				void** st = *(void***)(info + 32);
				DWORD cnt = *(DWORD*)(info + 28);
				wchar_t sline[4096] = L"";
				for (DWORD k = 0; k < cnt && k < 30; k++)
				{
					HMODULE mod = NULL;
					wchar_t name[MAX_PATH] = L"?", one[96];
					if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)st[k], &mod))
						GetModuleFileNameW(mod, name, ARRAYSIZE(name));
					wsprintfW(one, L" %s+0x%X", PathFindFileNameW(name), (DWORD)((BYTE*)st[k] - (BYTE*)mod));
					StrCatBuffW(sline, one, ARRAYSIZE(sline));
				}
				Log(L"  stowed stack:%s", sline);
			}
		}
	}
	g_RaiseFailFast(rec, ctx, flags);
}

static void InstallSearchResources()
{
	// On by default when the RT files were imported: only the language PRIs (pris\*.pri) are swapped, the main PRI
	// is the same file on RT and x64. HKCU\Software\rtstart81\SearchPri: 0 = off, 2 = language PRIs (default),
	// 1 = main PRI too (crashes the Search charm's XAML - developer use only).
	DWORD mode = 2, cb = sizeof(mode);
	RegGetValueW(HKEY_CURRENT_USER, L"Software\\rtstart81", L"SearchPri", RRF_RT_REG_DWORD, NULL, &mode, &cb);
	if (!mode)
	{
		Log(L"RT search resources: off (SearchPri=0)");
		return;
	}
	g_searchPriMode = mode;
	DWORD trace = 0;
	cb = sizeof(trace);
	RegGetValueW(HKEY_CURRENT_USER, L"Software\\rtstart81", L"Trace", RRF_RT_REG_DWORD, NULL, &trace, &cb);
	g_searchTrace = trace != 0;
	if (g_searchTrace)
	{
		HookExport(L"combase.dll", "RoOriginateErrorW", (void*)Hook_RoOriginateErrorW, (void**)&g_RoOriginateErrorW);
		HookExport(L"combase.dll", "RoOriginateError", (void*)Hook_RoOriginateError, (void**)&g_RoOriginateError);
		HookExport(L"combase.dll", "RoFailFastWithErrorContext", (void*)Hook_RoFailFast, (void**)&g_RoFailFast);
		HookExport(L"kernel32.dll", "RaiseFailFastException", (void*)Hook_RaiseFailFast, (void**)&g_RaiseFailFast);
	}

	HMODULE self = NULL;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&InstallSearchResources, &self);
	wchar_t dir[MAX_PATH];
	GetModuleFileNameW(self, dir, ARRAYSIZE(dir));
	PathRemoveFileSpecW(dir);
	PathAppendW(dir, L"rt\\search");
	wchar_t main[MAX_PATH];
	lstrcpynW(main, dir, ARRAYSIZE(main));
	PathAppendW(main, L"windows.ui.search.pri");
	if (GetFileAttributesW(main) == INVALID_FILE_ATTRIBUTES)
	{
		Log(L"RT search resources not found (%s) - search in the menu needs \"rtstart81.exe --import\"", main);
		return;
	}
	lstrcpynW(g_rtSearchDir, dir, ARRAYSIZE(g_rtSearchDir));
	Diag_ListMappedFiles(L"Windows.UI.Search"); // already loaded = too late for this explorer session
	HookExport(L"api-ms-win-core-file-l1-1-0.dll", "CreateFileW", (void*)Hook_CreateFileW, (void**)&g_CreateFileW);
	HookExport(L"api-ms-win-core-file-l1-2-0.dll", "CreateFile2", (void*)Hook_CreateFile2, (void**)&g_CreateFile2);
	HookExport(L"api-ms-win-core-file-l1-1-0.dll", "GetFileAttributesExW", (void*)Hook_GetFileAttributesExW, (void**)&g_GetFileAttributesExW);
	HookExport(L"api-ms-win-core-file-l1-1-0.dll", "GetFileAttributesW", (void*)Hook_GetFileAttributesW, (void**)&g_GetFileAttributesW);
	HookExport(L"api-ms-win-core-file-l1-1-0.dll", "FindFirstFileExW", (void*)Hook_FindFirstFileExW, (void**)&g_FindFirstFileExW);
	wchar_t cache[MAX_PATH];
	lstrcpynW(cache, dir, ARRAYSIZE(cache));
	PathAppendW(cache, L"cache");
	CreateDirectoryW(cache, NULL);
	Log(L"RT search resources: %s", dir);
}

// true when the RT language resources of Windows.UI.Search are served (the menu's search view can load)
bool Resources_SearchAvailable()
{
	return g_rtSearchDir[0] != 0;
}

// Loads rt\<UI language or en-US>\<file> as a resource-only module
static HMODULE LoadRtMui(const wchar_t* file)
{
	wchar_t dir[MAX_PATH];
	HMODULE self = NULL;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&LoadRtMui, &self);
	GetModuleFileNameW(self, dir, ARRAYSIZE(dir));
	PathRemoveFileSpecW(dir);
	PathAppendW(dir, L"rt");

	// UI language first, then en-US
	wchar_t locales[2][LOCALE_NAME_MAX_LENGTH] = { L"", L"en-US" };
	LCIDToLocaleName(MAKELCID(GetUserDefaultUILanguage(), SORT_DEFAULT), locales[0], LOCALE_NAME_MAX_LENGTH, 0);

	for (auto locale : locales)
	{
		if (!*locale)
			continue;
		wchar_t path[MAX_PATH];
		lstrcpynW(path, dir, ARRAYSIZE(path));
		PathAppendW(path, locale);
		PathAppendW(path, file);
		HMODULE h = LoadLibraryExW(path, NULL, LOAD_LIBRARY_AS_DATAFILE);
		if (h)
		{
			Log(L"RT resources: %s", path);
			return h;
		}
	}
	Log(L"RT %s not found under %s - run \"rtstart81.exe --import <folder with the extracted KB3033055>\"", file, dir);
	return NULL;
}

HMODULE Resources_GetRtMui()
{
	return g_rtMui;
}

HMODULE Resources_GetRtTwinuiMui()
{
	return g_rtTwinuiMui;
}

void Resources_Install()
{
	g_explorer = GetModuleHandleW(NULL);
	g_twinui = GetModuleHandleW(L"twinui.dll");
	g_rtMui = LoadRtMui(L"explorer.exe.mui");
	g_rtTwinuiMui = LoadRtMui(L"twinui.dll.mui");
	g_rtShell32Mui = LoadRtMui(L"shell32.dll.mui");
	LoadRtTheme();

	// the real LoadStringW, called by the hook whichever import the patched modules used
	g_LoadStringW = (LoadStringW_t)GetProcAddress(GetModuleHandleW(L"user32.dll"), "LoadStringW");
	// shell32: strings RT added there, e.g. "Pin to Start list" of the start menu pin handler (CStartMenuPin)
	g_shell32 = GetModuleHandleW(L"shell32.dll");
	const wchar_t* modules[] = { NULL /* explorer.exe */, L"twinui.dll", L"dui70.dll", L"shell32.dll" };
	for (auto name : modules)
	{
		HMODULE m = name ? GetModuleHandleW(name) : g_explorer;
		if (!m || !PatchImport(m, "LoadStringW", (void*)Hook_LoadStringW))
			Log(L"could not redirect LoadStringW in %s", name ? name : L"explorer.exe");
	}

	InstallSearchResources();

	if (g_rtShell32Mui)
	{
		HookExport(L"shlwapi.dll", "SHLoadIndirectString", (void*)Hook_SHLoadIndirectString, (void**)&g_SHLoadIndirectString);
		HookExport(L"api-ms-win-core-shlwapi-obsolete-l1-1-0.dll", "SHLoadIndirectString", (void*)Hook_SHLoadIndirectStringKB, (void**)&g_SHLoadIndirectStringKB);
		HookExport(L"advapi32.dll", "RegLoadMUIStringW", (void*)Hook_RegLoadMUIStringW, (void**)&g_RegLoadMUIStringW);
	}

	g_DialogBoxParamW = (DialogBoxParamW_t)PatchImport(g_explorer, "DialogBoxParamW", (void*)Hook_DialogBoxParamW);
	if (!g_DialogBoxParamW)
		Log(L"could not redirect explorer's DialogBoxParamW import");

	g_GetThemeFont = (GetThemeFont_t)PatchImport(g_explorer, "GetThemeFont", (void*)Hook_GetThemeFont);
	if (!g_GetThemeFont)
		Log(L"could not redirect explorer's GetThemeFont import");

	// diagnostics only
	g_OpenThemeData = (OpenThemeData_t)PatchImport(g_explorer, "OpenThemeData", (void*)Hook_OpenThemeData);
	g_GetThemeMetric = (GetThemeMetric_t)PatchImport(g_explorer, "GetThemeMetric", (void*)Hook_GetThemeMetric);
	g_GetThemeInt = (GetThemeInt_t)PatchImport(g_explorer, "GetThemeInt", (void*)Hook_GetThemeInt);
	g_GetThemeMargins = (GetThemeMargins_t)PatchImport(g_explorer, "GetThemeMargins", (void*)Hook_GetThemeMargins);
	g_GetThemeColor = (GetThemeColor_t)PatchImport(g_explorer, "GetThemeColor", (void*)Hook_GetThemeColor);
	g_GetThemePartSize = (GetThemePartSize_t)PatchImport(g_explorer, "GetThemePartSize", (void*)Hook_GetThemePartSize);
	Log(L"theme diagnostics: OpenThemeData %s, Metric %s, Int %s, Margins %s, Color %s, PartSize %s",
		g_OpenThemeData ? L"ok" : L"-", g_GetThemeMetric ? L"ok" : L"-", g_GetThemeInt ? L"ok" : L"-",
		g_GetThemeMargins ? L"ok" : L"-", g_GetThemeColor ? L"ok" : L"-", g_GetThemePartSize ? L"ok" : L"-");
}
