# rtstart81

Brings the Windows RT 8.1 Update 3 (KB3033055) Start menu to **x64** Windows 8.1.

The menu itself is not new code: x64 Windows 8.1 already ships the whole "DesktopV2" start menu engine
(`CPearl`, `CDesktopHost`, `CStartMenuGridPane`, `DesktopV2_Create/Build` in `explorer.exe`). On ARM, RT 8.1
Update 3 switched it on through `AllowRTEnhancements`; in the x64 builds the switch was compiled out, together
with the few places that decide "menu or Start screen". rtstart81 puts those decision points back.

## Status

* Stage 1 - done: the menu (header with user picture and power button, programs list with jump lists,
  All Apps, search box) opens from the Start button and the Windows key; a second press closes it.
* Stage 2 - done: "Taskbar and Start Menu Properties" with the RT "Start menu" tab ("Use the Start menu instead of
  the Start screen", privacy, jump list count, Customize). Known gap: the Customize tree shows raw registry names -
  the RT update also writes the tree's `Text` values to HKLM (from its explorer component manifest); not imported yet.
* Header: user picture and name sized like RT (the tile gets the twinui "StartMenu" class and the RT name metrics).
* Windows key, Ctrl+Esc, the Start charm and the hot corner: routed exactly like on RT - twinui's
  `CImmersiveLauncher::ShowStartView` posts tray message 0x568 instead of showing the Start screen (the x64 explorer
  still handles 0x568 in `CTray::_OnShowStartMenu`). The function is found at run time through the launcher's COM
  interface, so no twinui addresses are hard-coded. A second press closes the menu.
* Colour: computed like RT (shell32 `CDesktopBrowser::_EnsureImmersiveColorIfNoAutoColor` +
  `StartMenuColor::ApplyLuminanceCap`): the DWM window colour with its HLS luminance capped at 35%; follows changes
  of the window colour. The 1px border (top/right, 25% black from the RT theme) is drawn by the
  menu itself.
* Pin by drag and drop: dropping a program on the Start button pins it to the top of the menu (RT CPearl::DragEnter /
  Drop, "Pin to Start list"); hovering over the button while dragging opens the menu.
* "Customize Start Menu" shows proper labels: the `@shell32.dll,-306xx` strings x64 lacks come from the RT
  shell32.dll.mui (no admin rights, nothing written to the registry).
* Tiles: the menu's twinui tile grid (CStartMenuHost) shows the Start tiles. Its data provider was blocked by the
  compiled-out RT branch in CLiveTileDataProvider::SubscribeToTiles (`if (kind != 0) return`); rtstart81 finds the
  function by signature and lets the menu's provider through. Live content: the same compiled-out branch in
  CLiveTileDataProvider::SetResourceSelectors (the tile cache manager was only created for the Start screen's
  provider) is restored the same way, so live tiles update and cycle in the menu. Both patches are in memory
  only and found by (masked) signatures. Still to do: tile context menu items that need CStartMenuApps.
* "Pin to / Unpin from Start list" (RT shell32 CStartMenuPin::v_ShouldHideMenu): on Shift+right-click in the
  menu, like RT; the strings come from the RT shell32.dll.mui. Desktop app tiles get the RT association
  (Launcher.AllAppsDesktopApplication). Tiles themselves don't offer it (x64 twinui has no handler for that verb).
* Search inside the menu (RT StartMenuSearchPane of Windows.UI.Search): start typing in the open menu; Esc goes
  back to the menu, the Windows key / a click outside closes it.

Search details: the x64 Windows.UI.Search.dll already has the menu search view, but its x64 *language* PRI
(pris\Windows.UI.Search.<lang>.pri) is older and lacks the view's strings. explorer opens the RT language PRIs
instead (rt\search, from --import; the main PRI is the same file on RT and x64), and MRT's precomputed merge for
Windows.UI.Search (%SystemRoot%\rescache\_merged\2788343120) is redirected to rt\search\cache so MRT merges the files
it actually reads (the stock merge holds offsets into the x64 files). x64 type-to-search opens the Search charm
instead of the menu view, so the first character typed in the menu activates the view and is re-sent to it.
Needs explorer to be injected early (the watcher does that); otherwise the menu is built without search.
`HKCU\Software\rtstart81\Search=0` turns it off, `SearchPri=0` stops serving the RT search resources.

## First-time setup

The menu needs the RT resources (strings, dialogs, theme) from your own copy of KB3033055, expanded with `expand`:

    rtstart81.exe --import "C:\path\to\expanded\KB3033055"

This copies `explorer.exe.mui`, `twinui.dll.mui`, `shell32.dll.mui` (all languages), `aero.msstyles` and the
Windows.UI.Search PRI files into `rt\` next to the exe.

## Supported build

Only `explorer.exe` **6.3.9600.18460** (PDB `{1DEAE52F-DCC8-498F-84B7-14874B0930BB}`, age 2). On any other build
the DLL logs "not supported" and changes nothing.

## Build

Visual Studio 2019 (C++ workload) and CMake:

    build.cmd

Output: `build\Release\rtstart81.exe` and `rtstart81.dll` (keep them together).

## Use

    rtstart81.exe --enable    turn the start menu on  (HKCU only, no admin rights needed)
    rtstart81.exe             load into the running explorer
    rtstart81.exe --disable   turn it off again
    rtstart81.exe --status    show settings / whether it is loaded
    rtstart81.exe --install   start with Windows: a small background watcher (HKCU Run, "rtstart81.exe --watch")
                              loads the DLL into explorer right after every (re)start
    rtstart81.exe --uninstall remove the autostart and stop the watcher

Without --install the DLL is loaded into the running explorer only; after an explorer restart, run it again.
rtstart81.exe is a GUI-subsystem program (no console window at logon); from a console it prints there.
Log: `%LOCALAPPDATA%\rtstart81\rtstart81.log` (also visible in DebugView).

## Recovery

* `rtstart81.exe --disable` - back to the Start screen, immediately.
* Restart explorer (Task Manager -> File -> Run new task -> `explorer.exe`) - unloads the DLL completely.
* If building the menu crashes, rtstart81 catches it, logs it and falls back to the Start screen until explorer restarts.

## Settings (same semantics as RT 8.1 Update 3)

`IsStartMenuEnabled = AllowRTEnhancements && EnableStartMenu`

| Value | Where |
|---|---|
| `AllowRTEnhancements` (DWORD) | `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Explorer\Advanced` (rtstart81 also accepts HKCU) |
| `EnableStartMenu` (DWORD) | `HKCU\...\Explorer\Advanced`; if absent and `HKCU\...\Explorer\AllowStartMenuToDefaultOn` != 0, `HKLM\...\Explorer\EnableStartMenu` |

## Third-party

MinHook 1.3.4 (BSD 2-clause, see `third_party/minhook/LICENSE.txt`).

No Microsoft code or resources are included; only offsets into the user's own `explorer.exe`.
