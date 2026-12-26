#include "common.h"
#include <stdio.h>
#include <stdarg.h>
#include <shlobj.h>

static SRWLOCK g_logLock = SRWLOCK_INIT;

void Log(const wchar_t* fmt, ...)
{
	wchar_t msg[1024];
	va_list args;
	va_start(args, fmt);
	_vsnwprintf_s(msg, _TRUNCATE, fmt, args);
	va_end(args);

	SYSTEMTIME st;
	GetLocalTime(&st);
	wchar_t line[1200];
	_snwprintf_s(line, _TRUNCATE, L"%02u:%02u:%02u.%03u [%lu] %s\r\n",
		st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentThreadId(), msg);

	OutputDebugStringW(L"rtstart81: ");
	OutputDebugStringW(line);

	AcquireSRWLockExclusive(&g_logLock);
	wchar_t path[MAX_PATH];
	if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA | CSIDL_FLAG_CREATE, NULL, 0, path)))
	{
		PathAppendW(path, L"rtstart81");
		CreateDirectoryW(path, NULL);
		PathAppendW(path, L"rtstart81.log");
		HANDLE h = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL);
		if (h != INVALID_HANDLE_VALUE)
		{
			char utf8[2400];
			int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, sizeof(utf8), NULL, NULL);
			DWORD written;
			if (n > 1)
				WriteFile(h, utf8, (DWORD)(n - 1), &written, NULL);
			CloseHandle(h);
		}
	}
	ReleaseSRWLockExclusive(&g_logLock);
}
