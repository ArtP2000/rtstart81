# Developer test loop: restart explorer, load rtstart81, open the start menu via the tray command,
# take a screenshot, print the log. If explorer stops responding, it is restarted (without rtstart81).
# Usage: powershell -ExecutionPolicy Bypass -File tools\test-menu.ps1 [-NoRestart] [-Screenshot <png>]
param([switch]$NoRestart, [string]$Screenshot)

$exe = Join-Path $PSScriptRoot "..\build\Release\rtstart81.exe"
$log = Join-Path $env:LOCALAPPDATA "rtstart81\rtstart81.log"

function Restart-Explorer {
    Stop-Process -Name explorer -Force -ErrorAction SilentlyContinue
    # winlogon restarts the shell automatically; start it ourselves if it didn't
    for ($i = 0; $i -lt 20 -and -not (Get-Process explorer -ErrorAction SilentlyContinue); $i++) { Start-Sleep -Milliseconds 500 }
    if (-not (Get-Process explorer -ErrorAction SilentlyContinue)) { Start-Process explorer.exe }
    Start-Sleep -Seconds 4
}

if (-not $NoRestart) { Restart-Explorer }

Remove-Item $log -ErrorAction SilentlyContinue
& $exe | Out-Null   # GUI-subsystem exe: piping makes PowerShell wait for it
Start-Sleep -Seconds 1

Add-Type -Namespace W -Name U -MemberDefinition @'
[DllImport("user32.dll")] public static extern System.IntPtr FindWindow(string c, string w);
[DllImport("user32.dll")] public static extern bool PostMessage(System.IntPtr h, uint m, System.IntPtr w, System.IntPtr l);
'@
$tray = [W.U]::FindWindow("Shell_TrayWnd", $null)
[W.U]::PostMessage($tray, 0x111, [IntPtr]0x132, [IntPtr]::Zero) | Out-Null   # WM_COMMAND 0x132 = show start menu
Start-Sleep -Seconds 3

if ($Screenshot) {
    Add-Type -AssemblyName System.Drawing, System.Windows.Forms
    $b = [System.Windows.Forms.Screen]::PrimaryScreen.Bounds
    $bmp = New-Object System.Drawing.Bitmap $b.Width, $b.Height
    [System.Drawing.Graphics]::FromImage($bmp).CopyFromScreen(0, 0, 0, 0, $bmp.Size)
    $bmp.Save($Screenshot)
    "screenshot: $Screenshot"
}

$ex = Get-Process explorer -ErrorAction SilentlyContinue | Select-Object -First 1
"explorer pid $($ex.Id) responding=$($ex.Responding)"
if ($ex -and -not $ex.Responding) {
    "explorer hung - restarting it without rtstart81"
    Restart-Explorer
}

Get-Content $log
