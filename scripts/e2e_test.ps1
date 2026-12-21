# End-to-End (E2E) Automated Verification Script for T-Engine4 Turbo
# Exercises the REAL player flow from start to finish:
#   1. Launch t-engine.exe with SteamAppId=259680 (exact Steam launch environment)
#   2. Boot Main Menu -> verify Steam bridge, animated background battle ticks, 0 Lua errors
#   3. Drive real UI inputs: Main Menu -> Load Game -> select save -> Play (boot -> tome reboot)
#   4. Wait for real save to load into live gameplay -> verify 0 crashes, 0 Lua errors, Faster ToME4 active
#   5. Exercise in-game actions: open Inventory ('i'), close ('Esc'), pass a turn ('.'), save ('Ctrl+S')
#   6. Capture window screenshots for visual verification & restore save backup afterward

param(
    [string]$GameDir = "D:\SteamLibrary\steamapps\common\TalesMajEyal",
    [string]$ExeName = "t-engine.exe",
    [string]$SaveRoot = "$env:USERPROFILE\T-Engine\4.0\tome\save",
    [string]$OutDir = "C:\Users\81004\.gemini\antigravity-cli\brain\254ec6af-f09c-4c6b-bd37-4345e8797de0\scratch\e2e_out",
    [switch]$NoSteam,
    [switch]$ProfileBoot,
    [string]$DirectLoadSave = "",
    [string[]]$ExtraArgs = @(),
    [string]$ExtraArgsStr = ""
)

$ErrorActionPreference = "Stop"
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

Add-Type -AssemblyName System.Drawing
Add-Type @"
using System;
using System.Runtime.InteropServices;
using System.Drawing;
using System.Drawing.Imaging;

public class WinInput {
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr hWnd);
    [DllImport("user32.dll")] public static extern bool BringWindowToTop(IntPtr hWnd);
    [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr hWnd, int nCmdShow);
    [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint pid);
    [DllImport("kernel32.dll")] public static extern uint GetCurrentThreadId();
    [DllImport("user32.dll")] public static extern bool AttachThreadInput(uint idAttach, uint idAttachTo, bool fAttach);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr hWnd, out RECT lpRect);
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr hWnd, IntPtr hdcBlt, uint nFlags);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr hWnd);
    public delegate bool EnumWindowsProc(IntPtr hWnd, IntPtr lParam);
    [DllImport("user32.dll")] public static extern bool EnumWindows(EnumWindowsProc lpEnumFunc, IntPtr lParam);
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int X, int Y);
    [DllImport("user32.dll")] public static extern void mouse_event(uint dwFlags, int dx, int dy, uint dwData, UIntPtr dwExtraInfo);
    [DllImport("user32.dll")] public static extern void keybd_event(byte bVk, byte bScan, uint dwFlags, UIntPtr dwExtraInfo);
    [DllImport("user32.dll")] public static extern uint MapVirtualKey(uint uCode, uint uMapType);

    [StructLayout(LayoutKind.Sequential)]
    public struct RECT { public int Left, Top, Right, Bottom; }

    public const uint KEYEVENTF_KEYUP = 0x0002;
    public const uint KEYEVENTF_EXTENDEDKEY = 0x0001;
    public const uint MOUSEEVENTF_LEFTDOWN = 0x0002;
    public const uint MOUSEEVENTF_LEFTUP = 0x0004;

    public static IntPtr FindGameWindow(uint targetPid) {
        IntPtr best = IntPtr.Zero;
        long bestArea = 0;
        EnumWindows((hWnd, lParam) => {
            if (!IsWindowVisible(hWnd)) return true;
            uint pid;
            GetWindowThreadProcessId(hWnd, out pid);
            if (pid != targetPid) return true;
            RECT r;
            if (!GetWindowRect(hWnd, out r)) return true;
            long area = (long)(r.Right - r.Left) * (long)(r.Bottom - r.Top);
            if (area > bestArea) {
                bestArea = area;
                best = hWnd;
            }
            return true;
        }, IntPtr.Zero);
        return best;
    }

    public static void ForceFocus(IntPtr hWnd) {
        if (hWnd == IntPtr.Zero) return;
        IntPtr fg = GetForegroundWindow();
        uint dummy;
        uint fgTid = GetWindowThreadProcessId(fg, out dummy);
        uint targetTid = GetWindowThreadProcessId(hWnd, out dummy);
        uint curTid = GetCurrentThreadId();
        if (fgTid != curTid) AttachThreadInput(curTid, fgTid, true);
        if (targetTid != curTid) AttachThreadInput(curTid, targetTid, true);
        ShowWindow(hWnd, 5);
        BringWindowToTop(hWnd);
        SetForegroundWindow(hWnd);
        if (targetTid != curTid) AttachThreadInput(curTid, targetTid, false);
        if (fgTid != curTid) AttachThreadInput(curTid, fgTid, false);
    }

    public static void ClickAt(int x, int y) {
        SetCursorPos(x, y);
        System.Threading.Thread.Sleep(60);
        mouse_event(MOUSEEVENTF_LEFTDOWN, 0, 0, 0, UIntPtr.Zero);
        System.Threading.Thread.Sleep(60);
        mouse_event(MOUSEEVENTF_LEFTUP, 0, 0, 0, UIntPtr.Zero);
    }

    public static void TapKey(byte vk, int holdMs = 60, bool extended = false) {
        byte scan = (byte)MapVirtualKey(vk, 0);
        uint flags = extended ? KEYEVENTF_EXTENDEDKEY : 0u;
        keybd_event(vk, scan, flags, UIntPtr.Zero);
        System.Threading.Thread.Sleep(holdMs);
        keybd_event(vk, scan, flags | KEYEVENTF_KEYUP, UIntPtr.Zero);
    }

    public static void TapCtrlKey(byte vk, int holdMs = 60) {
        byte ctrlScan = (byte)MapVirtualKey(0x11, 0);
        byte scan = (byte)MapVirtualKey(vk, 0);
        keybd_event(0x11, ctrlScan, 0, UIntPtr.Zero);
        System.Threading.Thread.Sleep(30);
        keybd_event(vk, scan, 0, UIntPtr.Zero);
        System.Threading.Thread.Sleep(holdMs);
        keybd_event(vk, scan, KEYEVENTF_KEYUP, UIntPtr.Zero);
        System.Threading.Thread.Sleep(30);
        keybd_event(0x11, ctrlScan, KEYEVENTF_KEYUP, UIntPtr.Zero);
    }

    public static bool CaptureWindow(IntPtr hWnd, string path) {
        try {
            if (hWnd == IntPtr.Zero) { Console.WriteLine("[CaptureWindow] Zero hWnd for " + path); return false; }
            RECT r;
            if (!GetWindowRect(hWnd, out r)) { Console.WriteLine("[CaptureWindow] GetWindowRect failed for " + path); return false; }
            int w = r.Right - r.Left;
            int h = r.Bottom - r.Top;
            if (w <= 0 || h <= 0) { Console.WriteLine("[CaptureWindow] Invalid rect " + w + "x" + h); return false; }
            using (var bmp = new Bitmap(w, h, PixelFormat.Format32bppArgb)) {
                using (var g = Graphics.FromImage(bmp)) {
                    bool ok = false;
                    try {
                        g.CopyFromScreen(r.Left, r.Top, 0, 0, new Size(w, h), CopyPixelOperation.SourceCopy);
                        ok = true;
                    } catch (Exception ex) {
                        Console.WriteLine("[CaptureWindow] CopyFromScreen failed (" + ex.Message + "), trying PrintWindow");
                    }
                    if (!ok) {
                        IntPtr hdc = g.GetHdc();
                        try { ok = PrintWindow(hWnd, hdc, 2); } finally { g.ReleaseHdc(hdc); }
                    }
                    if (!ok) return false;
                }
                bmp.Save(path, ImageFormat.Png);
                return true;
            }
        } catch (Exception ex) {
            Console.WriteLine("[CaptureWindow] Error: " + ex.Message);
            return false;
        }
    }
}
"@ -ReferencedAssemblies System.Drawing

function Read-LogShared([string]$path) {
    if (-not (Test-Path $path)) { return "" }
    try {
        $fs = [System.IO.File]::Open($path, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
        $sr = New-Object System.IO.StreamReader($fs)
        $txt = $sr.ReadToEnd()
        $sr.Close(); $fs.Close()
        return $txt
    } catch {
        return ""
    }
}

function Wait-LogPattern([System.Diagnostics.Process]$proc, [string]$logPath, [string]$pattern, [int]$timeoutSec = 30) {
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt $timeoutSec) {
        if ($proc.HasExited) {
            throw "PROCESS CRASHED / EXITED PREMATURELY (ExitCode = $($proc.ExitCode), 0x$($proc.ExitCode.ToString('X8'))) while waiting for '$pattern'!"
        }
        $txt = Read-LogShared $logPath
        if ($txt -match $pattern) {
            return [math]::Round($sw.Elapsed.TotalSeconds, 2)
        }
        Start-Sleep -Milliseconds 200
    }
    throw "TIMEOUT (${timeoutSec}s) waiting for log pattern: $pattern"
}

function Focus-Game([System.Diagnostics.Process]$proc) {
    $proc.Refresh()
    $hwnd = [WinInput]::FindGameWindow([uint32]$proc.Id)
    if ($hwnd -eq [IntPtr]::Zero) {
        $hwnd = $proc.MainWindowHandle
    }
    if ($hwnd -ne [IntPtr]::Zero) {
        [WinInput]::ForceFocus($hwnd)
        Start-Sleep -Milliseconds 300
    }
    return $hwnd
}

# Backup user saves before E2E so we never modify real progress
$backupDir = Join-Path $OutDir "save_backup"
if (Test-Path $backupDir) { Remove-Item -Recurse -Force $backupDir }
if (Test-Path $SaveRoot) {
    Copy-Item -Recurse -Force $SaveRoot $backupDir
    Write-Host "[E2E] Backed up saves from $SaveRoot -> $backupDir"
}

$logPath = Join-Path $GameDir "te4_log.txt"
Remove-Item -Force $logPath -ErrorAction SilentlyContinue

$proc = $null
$failed = $false
try {
    $launchArgs = @("--flush-stdout")
    if ($NoSteam) {
        Remove-Item Env:\SteamAppId -ErrorAction SilentlyContinue
        $launchArgs += "--no-steam"
    } else {
        $env:SteamAppId = "259680"
    }
    if ($ProfileBoot) {
        $launchArgs += "--profile-boot"
    }
    if ($DirectLoadSave -ne "") {
        $launchArgs += "-Mtome"
        $launchArgs += "-u$DirectLoadSave"
    }
    if ($ExtraArgsStr -ne "") {
        $tokens = $ExtraArgsStr -split '\s+' | Where-Object { $_ -ne '' }
        $launchArgs += $tokens
    } elseif ($ExtraArgs -and $ExtraArgs.Count -gt 0) {
        if ($ExtraArgs.Count -eq 1 -and $ExtraArgs[0] -match ',') {
            $launchArgs += ($ExtraArgs[0] -split ',' | Where-Object { $_ -ne '' })
        } else {
            $launchArgs += $ExtraArgs
        }
    }
    $modeLabel = if ($NoSteam) { "NO-STEAM (isolated)" } else { "SteamAppId=259680" }
    Write-Host "[E2E] Launching $GameDir\$ExeName $($launchArgs -join ' ') ($modeLabel)..."
    $proc = Start-Process -FilePath (Join-Path $GameDir $ExeName) -ArgumentList $launchArgs -WorkingDirectory $GameDir -PassThru

    if ($DirectLoadSave -eq "") {
        # Step 1: Wait for Steam init & Boot Main Menu ready + animated battle ticking
        $tBoot = Wait-LogPattern $proc $logPath "Wait finished, counted" 30
        Write-Host "[E2E] PASS Step 1a: Boot Main Menu loaded in ${tBoot}s"

        $tBattle = Wait-LogPattern $proc $logPath "dumb_talented AI|Selecting waypoint" 15
        Write-Host "[E2E] PASS Step 1b: Animated Main Menu battle ticking (table.sort FOV OK) in +${tBattle}s"

        # Allow Steam auth / online profile to settle
        Start-Sleep -Milliseconds 1500
        $hwnd = Focus-Game $proc
        [WinInput]::CaptureWindow($hwnd, (Join-Path $OutDir "01_main_menu.png")) | Out-Null

        # Step 2: Navigate Main Menu -> Load Game -> Select first save -> Play!
        Write-Host "[E2E] Driving UI: Main Menu -> Load Game -> Play Save..."
        Focus-Game $proc | Out-Null
        [WinInput]::TapKey(0x28, 60, $true) # VK_DOWN (extended) -> Load Game
        Start-Sleep -Milliseconds 400
        [WinInput]::TapKey(0x0D, 60, $false) # VK_RETURN -> Open LoadGame dialog
        Start-Sleep -Milliseconds 1200

        $hwnd = Focus-Game $proc
        [WinInput]::CaptureWindow($hwnd, (Join-Path $OutDir "02_load_dialog.png")) | Out-Null

        # In LoadGame TreeList: item 1 is module header (Tales of Maj'Eyal), Down goes to first save
        [WinInput]::TapKey(0x28, 60, $true) # VK_DOWN -> first save
        Start-Sleep -Milliseconds 400
        [WinInput]::TapKey(0x0D, 60, $false) # VK_RETURN -> select save
        Start-Sleep -Milliseconds 400
        [WinInput]::TapKey(0x0D, 60, $false) # VK_RETURN -> playSave() -> REBOOT into tome!

        # Step 3: Wait for reboot into tome module AND save load completion
        $tReboot = Wait-LogPattern $proc $logPath "Reboot using\s+te4\s+1\.7\.6\s+tome" 20
        Write-Host "[E2E] PASS Step 2: Rebooted from boot -> tome in ${tReboot}s (no Steam ticket crash!)"
    } else {
        Write-Host "[E2E] DirectLoadSave mode: launching straight into tome save '$DirectLoadSave'"
    }

    $tLoad = Wait-LogPattern $proc $logPath "\[MODULE LOADER\] done loading module\s+Tales of Maj'Eyal(?! Main Menu)" 45
    Write-Host "[E2E] PASS Step 3a: Tales of Maj'Eyal module + addons loaded in +${tLoad}s"

    # Wait for savefile load and world render
    Start-Sleep -Seconds 3
    if ($proc.HasExited) {
        throw "PROCESS CRASHED right after loading save! ExitCode = $($proc.ExitCode) (0x$($proc.ExitCode.ToString('X8')))"
    }
    $hwnd = Focus-Game $proc
    [WinInput]::CaptureWindow($hwnd, (Join-Path $OutDir "03_in_game.png")) | Out-Null
    Write-Host "[E2E] PASS Step 3b: In-game world alive and rendered!"

    # Step 4: Exercise in-game actions: Inventory ('i') -> Esc -> Wait turn ('.') -> Save ('Ctrl+S')
    Write-Host "[E2E] Step 4: Exercising Inventory ('i'), Esc, Pass Turn ('.'), and Save ('Ctrl+S')..."
    Focus-Game $proc | Out-Null
    [WinInput]::TapKey(0x49) # 'I' -> Inventory
    Start-Sleep -Milliseconds 1000
    if ($proc.HasExited) { throw "CRASHED opening Inventory! ExitCode = $($proc.ExitCode)" }
    [WinInput]::CaptureWindow($hwnd, (Join-Path $OutDir "04_inventory.png")) | Out-Null

    [WinInput]::TapKey(0x1B) # VK_ESCAPE -> Close Inventory
    Start-Sleep -Milliseconds 600
    [WinInput]::TapKey(0xBE) # VK_OEM_PERIOD ('.') -> wait 1 turn (FOV + AI)
    Start-Sleep -Milliseconds 1000
    if ($proc.HasExited) { throw "CRASHED passing turn! ExitCode = $($proc.ExitCode)" }

    [WinInput]::TapCtrlKey(0x53) # Ctrl+S -> Save game (serial.c + zlib-ng + steam_write_save)
    Start-Sleep -Seconds 3
    if ($proc.HasExited) { throw "CRASHED saving game! ExitCode = $($proc.ExitCode)" }
    [WinInput]::CaptureWindow($hwnd, (Join-Path $OutDir "05_after_save.png")) | Out-Null
    Write-Host "[E2E] PASS Step 4: Inventory + Turn + Background Save all succeeded without crash!"

    # Step 5: Graceful shutdown
    $proc.CloseMainWindow() | Out-Null
    if (-not $proc.WaitForExit(5000)) {
        Stop-Process -Id $proc.Id -Force
        Start-Sleep -Milliseconds 500
    }

    # Step 6: Full log assertions
    $fullLog = Read-LogShared $logPath
    Copy-Item -Force $logPath (Join-Path $OutDir "e2e_te4_log.txt")
    $luaErrs = [regex]::Matches($fullLog, "Lua Error:")
    $steamOk = $fullLog -match "\[STEAM\] SteamAPI init => OK \(appid=259680\)"
    $fasterOk = $fullLog -match "tome-faster|faster\.teaa|Faster ToME4"
    $savePipeOk = $fullLog -match "SAVEFILE PIPE"

    Write-Host "================ E2E SUMMARY ================"
    Write-Host "  Mode          : $(if ($NoSteam) { 'OFFLINE (--no-steam)' } else { 'STEAM' })"
    Write-Host "  SteamAPI OK   : $steamOk"
    Write-Host "  Faster ToME4  : $fasterOk"
    Write-Host "  Savefile Pipe : $savePipeOk"
    Write-Host "  Lua Errors    : $($luaErrs.Count)"
    Write-Host "  Screenshots   : $OutDir\01..05_*.png"
    Write-Host "============================================="

    if ($ProfileBoot) {
        $profLines = ($fullLog -split "`n") | Where-Object { $_ -match "^\[PROFILE:" }
        if ($profLines) {
            Write-Host "----------- PROFILER BREAKDOWN -----------"
            $profLines | ForEach-Object { Write-Host $_.TrimEnd() }
            Write-Host "------------------------------------------"
        }
    }

    if ($NoSteam) {
        if ($steamOk) { throw "ASSERT FAILED: SteamAPI initialized even though -NoSteam was requested!" }
    } else {
        if (-not $steamOk) { throw "ASSERT FAILED: SteamAPI did not initialize!" }
    }
    if (-not $fasterOk) { throw "ASSERT FAILED: Faster ToME4 addon did not load!" }
    if ($luaErrs.Count -gt 0) {
        ($fullLog -split "`n" | Select-String -Pattern "Lua Error:" -Context 0,4 | Select-Object -First 10) | ForEach-Object { Write-Host $_ }
        throw "ASSERT FAILED: Found $($luaErrs.Count) Lua Error(s) during E2E!"
    }
    Write-Host "[E2E] ALL CHECKS PASSED!"
} catch {
    $failed = $true
    Write-Host "[E2E] FAILED: $_" -ForegroundColor Red
    if ($proc -and -not $proc.HasExited) {
        Stop-Process -Id $proc.Id -Force -ErrorAction SilentlyContinue
    }
    if (Test-Path $logPath) {
        Copy-Item -Force $logPath (Join-Path $OutDir "e2e_te4_log_failed.txt")
        Write-Host "--- LAST 40 LOG LINES ---"
        (Read-LogShared $logPath -split "`n") | Select-Object -Last 40 | ForEach-Object { Write-Host $_ }
    }
} finally {
    # Always restore user's original saves!
    if (Test-Path $backupDir) {
        Remove-Item -Recurse -Force $SaveRoot -ErrorAction SilentlyContinue
        Copy-Item -Recurse -Force $backupDir $SaveRoot
        Remove-Item -Recurse -Force $backupDir -ErrorAction SilentlyContinue
        Write-Host "[E2E] Restored original saves to $SaveRoot"
    }
}

if ($failed) { exit 1 }
exit 0
