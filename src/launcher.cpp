#include "common.h"
#include "MinHook.h"
#include <servprov.h>

// The immersive launcher (twinui) - where Windows 8.1 sends "show Start": the Windows key, the Start charm,
// the hot corner, the start button.
//
// RT 8.1 Update 3 (ARM twinui 6.3.9600.17958) CImmersiveLauncher::ShowStartView:
//     if (IsStartMenuEnabled()) { PostTaskbarMessage(0x568, showMethod); return S_OK; }
//     ... show the Start screen ...
// x64 explorer still handles 0x568 (CTray::_OnShowStartMenu: opens the start menu, or closes it for the
// "toggle" show methods); only the twinui half is compiled out. It is put back here.
//
// Finding CImmersiveLauncher::ShowStartView in the running twinui (its build has no public symbols):
//   - the immersive shell's service provider hands out a CImmersiveLauncherWrapper; every wrapper method is
//         return _CallWithRetryWorker(this, &lambda, &args, ..., slot);
//     and the lambda calls the same slot on the real launcher, which it receives as its 2nd argument;
//   - so the lambda of the harmless IsVisible is hooked for a moment, IsVisible is called through the wrapper,
//     and the real launcher object - and with it the real vtable - is caught in the lambda.
// Interface layout (IImmersiveLauncher, 8.1) from the ARM twinui vftable; explorer's CPearl::ShowStartPage calls
// slot 12 (OnStartButtonPressed) with the same layout on x64.

static const CLSID c_CLSID_ImmersiveShell = { 0xc2f03a33, 0x21f5, 0x47fa, { 0xb4, 0xbb, 0x15, 0x63, 0x62, 0xa2, 0xf2, 0x39 } };
static const GUID c_SID_ImmersiveLauncher = { 0x6f86e01c, 0xc649, 0x4d61, { 0xbe, 0x23, 0xf1, 0x32, 0x2d, 0xde, 0xca, 0x9d } };
static const IID c_IID_IImmersiveLauncher = { 0x93f91f5a, 0xa4ca, 0x4205, { 0x9b, 0xeb, 0xce, 0x4d, 0x17, 0xc7, 0x08, 0xf9 } };

const int c_slotShowStartView = 3;
const int c_slotIsVisible = 10;

const UINT c_msgShowStartMenu = 0x568; // tray: CTray::_OnShowStartMenu(IMMERSIVELAUNCHERSHOWMETHOD)

typedef HRESULT(__fastcall* IsVisible_t)(IUnknown* self, BOOL* visible);
typedef HRESULT(__fastcall* ShowStartView_t)(IUnknown* self, int method, int flags);
typedef HRESULT(__fastcall* WrapperLambda_t)(void* args, IUnknown* inner);

static WrapperLambda_t g_IsVisibleLambda;
static IUnknown* volatile g_innerLauncher;
static ShowStartView_t g_ShowStartView;

static HMODULE ModuleOf(const void* p)
{
	HMODULE mod = NULL;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)p, &mod);
	return mod;
}

// "lea rdx,[rip+rel32]" near the start of a wrapper method: the lambda passed to _CallWithRetryWorker
static BYTE* FindWrapperLambda(BYTE* method)
{
	for (int i = 0; i < 40; i++)
	{
		if (method[i] == 0x48 && method[i + 1] == 0x8D && method[i + 2] == 0x15)
			return method + i + 7 + *(INT32*)(method + i + 3);
		if (method[i] == 0xC3)
			break;
	}
	return nullptr;
}

static HRESULT __fastcall Hook_IsVisibleLambda(void* args, IUnknown* inner)
{
	if (!g_innerLauncher)
		g_innerLauncher = inner;
	return g_IsVisibleLambda(args, inner);
}

static HRESULT __fastcall Hook_ShowStartView(IUnknown* self, int method, int flags)
{
	if (StartMenu_IsMenuModeActive())
	{
		HWND tray = StartMenu_GetTrayWindow();
		Log(L"ShowStartView(method %d, flags 0x%X) -> start menu", method, flags);
		if (tray && PostMessageW(tray, c_msgShowStartMenu, (WPARAM)method, 0))
			return S_OK;
	}
	return g_ShowStartView(self, method, flags);
}

static IUnknown* GetLauncherWrapper()
{
	IServiceProvider* sp = nullptr;
	IUnknown* launcher = nullptr;
	HRESULT hr = CoCreateInstance(c_CLSID_ImmersiveShell, NULL, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&sp));
	if (SUCCEEDED(hr))
	{
		hr = sp->QueryService(c_SID_ImmersiveLauncher, c_IID_IImmersiveLauncher, (void**)&launcher);
		sp->Release();
	}
	if (FAILED(hr))
		Log(L"launcher: immersive launcher not available (0x%08X)", hr);
	return launcher;
}

static bool FindAndHookShowStartView()
{
	HMODULE twinui = GetModuleHandleW(L"twinui.dll");
	IUnknown* wrapper = GetLauncherWrapper();
	if (!wrapper || !twinui)
	{
		SafeRelease(&wrapper);
		return false;
	}

	void** wrapperVtbl = *(void***)wrapper;
	BYTE* lambda = FindWrapperLambda((BYTE*)wrapperVtbl[c_slotIsVisible]);
	if (!lambda || ModuleOf(lambda) != twinui)
	{
		Log(L"launcher: IsVisible wrapper not recognised (%p)", wrapperVtbl[c_slotIsVisible]);
		wrapper->Release();
		return false;
	}

	// catch the real launcher
	bool ok = MH_CreateHook(lambda, (void*)Hook_IsVisibleLambda, (void**)&g_IsVisibleLambda) == MH_OK
		&& MH_EnableHook(lambda) == MH_OK;
	if (ok)
	{
		BOOL visible = FALSE;
		HRESULT hr = ((IsVisible_t)wrapperVtbl[c_slotIsVisible])(wrapper, &visible);
		MH_DisableHook(lambda);
		MH_RemoveHook(lambda);
		Log(L"launcher: IsVisible through the wrapper -> 0x%08X, real launcher %p", hr, g_innerLauncher);
	}
	wrapper->Release();

	IUnknown* inner = g_innerLauncher;
	if (!inner)
		return false;
	void** innerVtbl = *(void***)inner;
	BYTE* showStartView = (BYTE*)innerVtbl[c_slotShowStartView];
	if (innerVtbl == wrapperVtbl || ModuleOf(innerVtbl) != twinui || ModuleOf(showStartView) != twinui
		|| showStartView == (BYTE*)wrapperVtbl[c_slotShowStartView])
	{
		wchar_t mod[MAX_PATH] = L"?";
		GetModuleFileNameW(ModuleOf(innerVtbl), mod, ARRAYSIZE(mod));
		Log(L"launcher: ShowStartView at %p (vtable %p in %s) is not the twinui launcher - not hooked", showStartView, innerVtbl, mod);
		return false;
	}

	MH_STATUS st = MH_CreateHook(showStartView, (void*)Hook_ShowStartView, (void**)&g_ShowStartView);
	if (st == MH_OK)
		st = MH_EnableHook(showStartView);
	Log(L"launcher: CImmersiveLauncher::ShowStartView = twinui+0x%IX, hook %S", showStartView - (BYTE*)twinui, MH_StatusToString(st));
	return st == MH_OK;
}

// The real launcher lives in the immersive shell's STA; from any other thread the wrapper hands its lambdas a
// COM proxy. So the search runs on the immersive shell thread (the one with the edge UI / desktop shell windows):
// a WH_GETMESSAGE hook on that thread picks up a marker message and does the work there.
const WPARAM c_probeMagic = 0x52545338;
static HANDLE g_probeDone;
static volatile bool g_probeResult;

static LRESULT CALLBACK ProbeGetMsgProc(int code, WPARAM wParam, LPARAM lParam)
{
	MSG* m = (MSG*)lParam;
	if (code == HC_ACTION && wParam == PM_REMOVE && m->message == WM_NULL && m->wParam == c_probeMagic && m->lParam == (LPARAM)c_probeMagic)
	{
		g_probeResult = FindAndHookShowStartView();
		SetEvent(g_probeDone);
	}
	return CallNextHookEx(NULL, code, wParam, lParam);
}

static HWND FindImmersiveShellWindow()
{
	const wchar_t* classes[] = { L"ApplicationManager_DesktopShellWindow", L"EdgeUiInputTopWndClass" };
	for (const wchar_t* cls : classes)
	{
		for (HWND h = FindWindowExW(NULL, NULL, cls, NULL); h; h = FindWindowExW(NULL, h, cls, NULL))
		{
			DWORD pid = 0;
			GetWindowThreadProcessId(h, &pid);
			if (pid == GetCurrentProcessId())
				return h;
		}
	}
	return NULL;
}

static bool ProbeOnImmersiveShellThread()
{
	HWND hwnd = FindImmersiveShellWindow();
	if (!hwnd)
		return false;
	HMODULE self = ModuleOf((void*)&ProbeGetMsgProc);
	HHOOK hook = SetWindowsHookExW(WH_GETMESSAGE, ProbeGetMsgProc, self, GetWindowThreadProcessId(hwnd, NULL));
	if (!hook)
	{
		Log(L"launcher: SetWindowsHookEx(WH_GETMESSAGE) failed (%lu)", GetLastError());
		return false;
	}
	ResetEvent(g_probeDone);
	g_probeResult = false;
	bool done = PostMessageW(hwnd, WM_NULL, c_probeMagic, (LPARAM)c_probeMagic)
		&& WaitForSingleObject(g_probeDone, 10000) == WAIT_OBJECT_0;
	UnhookWindowsHookEx(hook);
	if (!done)
		Log(L"launcher: the immersive shell thread did not respond");
	return done && g_probeResult;
}

bool Launcher_Install()
{
	g_probeDone = CreateEventW(NULL, TRUE, FALSE, NULL);

	// Right after explorer starts, the launcher is still initialising and calls into it from the immersive shell
	// thread block (with the tray waiting on that thread). Wait until explorer has run for a while.
	FILETIME created, exited, kernel, user, now;
	if (GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user))
	{
		GetSystemTimeAsFileTime(&now);
		ULONGLONG ageMs = (((ULARGE_INTEGER&)now).QuadPart - ((ULARGE_INTEGER&)created).QuadPart) / 10000;
		const ULONGLONG c_minAgeMs = 20000;
		if (ageMs < c_minAgeMs)
		{
			Log(L"launcher: explorer started %I64u ms ago, waiting for the immersive shell", ageMs);
			Sleep((DWORD)(c_minAgeMs - ageMs));
		}
	}

	bool ok = false;
	// the immersive shell starts a little after the taskbar when explorer has just been started
	for (int attempt = 0; attempt < 30 && !ok; attempt++)
	{
		if (attempt)
			Sleep(1000);
		ok = ProbeOnImmersiveShellThread();
		if (!ok && g_innerLauncher)
			break; // found the launcher but not a hookable function: retrying won't help
	}
	if (!ok)
		Log(L"launcher: not hooked - the Windows key and the Start charm will show the Start screen");
	return ok;
}
