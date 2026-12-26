#include "common.h"

// Re-implementation of the Windows RT 8.1 Update 3 (KB3033055) start menu switch.
// Reconstructed from the ARM explorer.exe 6.3.9600.18010 (RTEnhancements::AllowRTEnhancements,
// QueryStartMenuUserSetting, IsStartMenuEnabled):
//
//   IsStartMenuEnabled = AllowRTEnhancements && QueryStartMenuUserSetting
//   AllowRTEnhancements       = HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Explorer\Advanced\AllowRTEnhancements
//   QueryStartMenuUserSetting = HKCU\...\Explorer\Advanced\EnableStartMenu, if present;
//                               else, if HKCU\...\Explorer\AllowStartMenuToDefaultOn != 0,
//                                    HKLM\...\Explorer\EnableStartMenu;
//                               else off.
//
// Deviation: AllowRTEnhancements is also accepted from HKCU, so the menu can be tried without admin rights.

static const wchar_t c_szExplorer[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer";
static const wchar_t c_szAdvanced[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Advanced";

static bool ReadDword(HKEY root, const wchar_t* subkey, const wchar_t* value, DWORD* out)
{
	DWORD data = 0, cb = sizeof(data);
	if (RegGetValueW(root, subkey, value, RRF_RT_REG_DWORD, NULL, &data, &cb) != ERROR_SUCCESS)
		return false;
	*out = data;
	return true;
}

static bool AllowRTEnhancements()
{
	DWORD v = 0;
	if (ReadDword(HKEY_LOCAL_MACHINE, c_szAdvanced, L"AllowRTEnhancements", &v) && v)
		return true;
	return ReadDword(HKEY_CURRENT_USER, c_szAdvanced, L"AllowRTEnhancements", &v) && v;
}

static bool QueryStartMenuUserSetting()
{
	DWORD v = 0;
	if (ReadDword(HKEY_CURRENT_USER, c_szAdvanced, L"EnableStartMenu", &v))
		return v != 0;

	DWORD allowDefaultOn = 0;
	if (ReadDword(HKEY_CURRENT_USER, c_szExplorer, L"AllowStartMenuToDefaultOn", &allowDefaultOn) && allowDefaultOn)
		return ReadDword(HKEY_LOCAL_MACHINE, c_szExplorer, L"EnableStartMenu", &v) && v;

	return false;
}

bool Settings_IsStartMenuEnabled()
{
	return AllowRTEnhancements() && QueryStartMenuUserSetting();
}
