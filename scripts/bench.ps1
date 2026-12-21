# Benchmark script comparing stock t-engine.exe vs T-Engine4-Turbo t-engine.exe
# Measures real module + addon MD5 validation & savegame load time, and verifies bit-for-bit MD5 identity.
# Usage: pwsh scripts/bench.ps1 -GameDir "D:\SteamLibrary\steamapps\common\TalesMajEyal" -TurboExe ".\build-win32\t-engine.exe" -SaveName "_________"
param(
    [Parameter(Mandatory=$true)][string]$GameDir,
    [Parameter(Mandatory=$true)][string]$TurboExe,
    [string]$SaveName = "player"
)

[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

function Run-LoadBench {
    param([string]$Label, [string]$ExePath)
    $logFile = Join-Path $GameDir "te4_log.txt"
    Remove-Item $logFile -Force -ErrorAction SilentlyContinue

    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $ExePath
    $psi.WorkingDirectory = $GameDir
    $psi.Arguments = "--no-web -Mtome -u$SaveName"
    $psi.UseShellExecute = $false

    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $proc = [System.Diagnostics.Process]::Start($psi)

    # Wait until game reaches interactive loop (after All hashes validation + zone/UI ready)
    $readyMs = -1
    $deadline = (Get-Date).AddSeconds(60)
    while ((Get-Date) -lt $deadline) {
        if ($proc.HasExited) { break }
        if (Test-Path $logFile) {
            try {
                $fs = [System.IO.File]::Open($logFile, 'Open', 'Read', 'ReadWrite')
                $sr = New-Object System.IO.StreamReader($fs)
                $txt = $sr.ReadToEnd()
                $sr.Close(); $fs.Close()
                if ($txt -match '\[MODULE\] All hashes validation:' -and $txt -match '\[SAVEFILE PIPE\]|Loading savefile|Creating level|\[LOG\]') {
                    if ($txt -match '\[LOG\]' -or $txt -match 'Creating level' -or $txt -match 'Entering zone') {
                        $readyMs = $sw.ElapsedMilliseconds
                        break
                    }
                }
            } catch {}
        }
        Start-Sleep -Milliseconds 100
    }
    $sw.Stop()
    if (-not $proc.HasExited) {
        $proc.CloseMainWindow() | Out-Null
        if (-not $proc.WaitForExit(3000)) { $proc.Kill() }
    }
    Start-Sleep -Milliseconds 300

    $times = [ordered]@{}
    $hashes = [ordered]@{}
    $sum = 0
    $vm = ""
    $pthreads = 0
    if (Test-Path $logFile) {
        foreach ($l in (Get-Content $logFile)) {
            if ($l -match 'LuaVM:\s*(.+)') { if (-not $vm) { $vm = $Matches[1].Trim() } }
            if ($l -match 'Creating particles thread') { $pthreads++ }
            if ($l -match '\[MODULE LOADER\]\s+module MD5\s+([0-9a-f]+)\s+computed in\s+(\d+)') {
                $times["tome (main)"] = [int]$Matches[2]; $hashes["tome (main)"] = $Matches[1]; $sum += [int]$Matches[2]
            } elseif ($l -match '\[MODULE LOADER\]\s+addon\s+(\S+)\s+MD5\s+([0-9a-f]+)\s+computed in\s+(\d+)') {
                $times[$Matches[1]] = [int]$Matches[3]; $hashes[$Matches[1]] = $Matches[2]; $sum += [int]$Matches[3]
            }
        }
    }
    [PSCustomObject]@{
        Label = $Label; ReadyMs = $readyMs; WallMs = $sw.ElapsedMilliseconds;
        SumMd5Ms = $sum; LuaVM = $vm; ParticleThreads = $pthreads;
        Times = $times; Hashes = $hashes
    }
}

$stockExe = Join-Path $GameDir "t-engine.exe"
$turboCopy = Join-Path $GameDir "t-engine-turbo-bench.exe"
Copy-Item -Force $TurboExe $turboCopy
try {
    $r1 = Run-LoadBench -Label "stock" -ExePath $stockExe
    $r2 = Run-LoadBench -Label "turbo" -ExePath $turboCopy
} finally {
    Remove-Item $turboCopy -Force -ErrorAction SilentlyContinue
}

Write-Output "=== Benchmark Results ==="
Write-Output ("Stock : Ready={0} ms | Sum(MD5)={1} ms | LuaVM={2} | PThreads={3}" -f $r1.ReadyMs, $r1.SumMd5Ms, $r1.LuaVM, $r1.ParticleThreads)
Write-Output ("Turbo : Ready={0} ms | Sum(MD5)={1} ms | LuaVM={2} | PThreads={3}" -f $r2.ReadyMs, $r2.SumMd5Ms, $r2.LuaVM, $r2.ParticleThreads)
$allMatch = $true
foreach ($k in $r1.Times.Keys) {
    $s = $r1.Times[$k]
    $t = if ($r2.Times.Contains($k)) { $r2.Times[$k] } else { -1 }
    $sp = if ($t -gt 0) { "{0:N2}x" -f ($s / $t) } elseif ($t -eq 0) { "INF" } else { "N/A" }
    $hm = ($r1.Hashes[$k] -eq $r2.Hashes[$k])
    if (-not $hm) { $allMatch = $false }
    Write-Output ("  {0,-28} Stock={1,5} ms | Turbo={2,5} ms | Speedup={3,6} | MD5Match={4}" -f $k, $s, $t, $sp, $hm)
}
Write-Output "ALL MD5 HASHES IDENTICAL: $allMatch"
