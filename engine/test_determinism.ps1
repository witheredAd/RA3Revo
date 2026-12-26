<#
.SYNOPSIS
    RA3Revo Automated Determinism / Lockstep Self-Test (`RA3REVO_VERIFY=1`).

.DESCRIPTION
    Launches vanilla `ra3_1.12.game` into a heavy `.RA3Skirmish` stress savegame
    with `RA3REVO_VERIFY=1`, which performs live byte-exact shadow verification of
    every RA3Revo optimization directly against the original vanilla functions:
      - AIUpdateInterface::onCollide skips (Mode0, Mode3, 1A9Skip, Cooldown, GoalPass)
      - Direct handleCollisionWithUnit (0x00786210) argument parity
      - CrushCollide (0x007A34E0) & CollideMod_7C8940 skips
      - Parallel Coll_Stage1_Reset (0x00998010) bucket/state invariants
      - Squad AIGroup reuse (0x0070CAC0) predicate parity
      - SSE2 Team::update (0x00842D90) fast-skip parity

    Exits with code 0 ONLY if TotalChecks > 0 and Mismatches == 0.
#>

[CmdletBinding()]
param(
    [string]$SaveFile = "",
    [int]$DurationSec = 25,
    [int]$LoadTimeoutSec = 90,
    [string]$GameExe = "",
    [string]$SkuDef = "",
    [switch]$Corona,
    [string]$CoronaDir = "",
    [switch]$NoF7
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$EngineDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$RepoRoot  = Split-Path -Parent $EngineDir
if (-not $SaveFile) { $SaveFile = Join-Path $RepoRoot "benchmarks\saves\seed_origin_phase3.RA3Skirmish" }
if (-not $GameExe -or -not $SkuDef) {
    $ra3Dir = $env:RA3_DIR
    if (-not $ra3Dir) {
        foreach ($regPath in @(
            'HKLM:\SOFTWARE\WOW6432Node\Electronic Arts\Electronic Arts\Red Alert 3',
            'HKLM:\SOFTWARE\Electronic Arts\Electronic Arts\Red Alert 3'
        )) {
            if (Test-Path $regPath) {
                $v = (Get-ItemProperty -Path $regPath -Name 'Install Dir' -ErrorAction SilentlyContinue).'Install Dir'
                if ($v) { $ra3Dir = $v.TrimEnd('\'); break }
            }
        }
    }
    if (-not $ra3Dir) { $ra3Dir = 'C:\Program Files (x86)\Electronic Arts\Red Alert 3' }
    if (-not $GameExe) { $GameExe = Join-Path $ra3Dir 'Data\ra3_1.12.game' }
    if (-not $SkuDef) {
        $skus = @(Get-ChildItem -Path $ra3Dir -Filter 'RA3_*_1.12.SkuDef' -ErrorAction SilentlyContinue)
        $SkuDef = if ($skus.Count -gt 0) { $skus[0].FullName } else { Join-Path $ra3Dir 'RA3_english_1.12.SkuDef' }
    }
}
$InjectorExe = Join-Path $EngineDir "ra3revo_inject.exe"
$LiveLog = Join-Path $EngineDir "ra3revo_profile.log"
$LiveCsv = Join-Path $EngineDir "ra3revo_frames.csv"

if (-not (Test-Path -LiteralPath $SaveFile)) { throw "SaveFile not found: $SaveFile" }
if (-not (Test-Path -LiteralPath $GameExe))  { throw "GameExe not found: $GameExe" }
if (-not (Test-Path -LiteralPath $InjectorExe)) { throw "Missing $InjectorExe. Run .\engine\build.ps1 first." }

$existing = @(Get-Process | Where-Object { $_.ProcessName -like "ra3_1.12*" })
if ($existing.Count -gt 0) { throw "ra3_1.12.game is already running (PID=$($existing.Id -join ',')). Close it first." }

if (Test-Path -LiteralPath $LiveLog) { Remove-Item -LiteralPath $LiveLog -Force -ErrorAction SilentlyContinue }
if (Test-Path -LiteralPath $LiveCsv) { Remove-Item -LiteralPath $LiveCsv -Force -ErrorAction SilentlyContinue }

$saveAbs = (Resolve-Path -LiteralPath $SaveFile).Path
Write-Host "================ RA3Revo Live Shadow Determinism Self-Test ================" -ForegroundColor Cyan
Write-Host "  Mode     : $(if ($Corona) { 'CoronaLauncher --launch' } else { 'Vanilla RA3 1.12' })"
Write-Host "  Seed     : $saveAbs"
Write-Host "  Duration : ${DurationSec}s (shadow-checking EVERY skip vs vanilla functions!)"

$proc = $null
$launcherProc = $null
$coronaCfgPath = $null
$coronaCfgOrigBytes = $null
$createdFlags = New-Object System.Collections.Generic.List[string]
try {
    if ($Corona) {
        if (-not $CoronaDir) { $CoronaDir = Join-Path $env:APPDATA "CoronaLauncher" }
        $coronaExe = Join-Path $CoronaDir "CoronaLauncher.exe"
        $coronaCfgPath = Join-Path $CoronaDir "CoronaData\Config.json"
        if (-not (Test-Path -LiteralPath $coronaExe)) { throw "CoronaLauncher.exe not found: $coronaExe" }
        if (-not (Test-Path -LiteralPath $coronaCfgPath)) { throw "Corona Config.json not found: $coronaCfgPath" }

        $vf = Join-Path $EngineDir "ra3revo_verify.flag"
        Set-Content -LiteralPath $vf -Value "1" -Encoding ASCII
        $createdFlags.Add($vf)
        if ($NoF7) {
            $nf = Join-Path $EngineDir "ra3revo_no_f7.flag"
            Set-Content -LiteralPath $nf -Value "1" -Encoding ASCII
            $createdFlags.Add($nf)
        }

        $coronaCfgOrigBytes = [System.IO.File]::ReadAllBytes($coronaCfgPath)
        $cfgObj = ([System.Text.Encoding]::UTF8.GetString($coronaCfgOrigBytes)) | ConvertFrom-Json
        $cfgObj.GameParameter = "-win -xres 800 -yres 600 -file `"$saveAbs`""
        $cfgObj.UpdateAtLaunch = $false
        $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
        [System.IO.File]::WriteAllText($coronaCfgPath, ($cfgObj | ConvertTo-Json -Depth 10), $utf8NoBom)

        $launcherProc = Start-Process -FilePath $coronaExe -ArgumentList "--launch" -WorkingDirectory $CoronaDir -PassThru
        $spawnStart = Get-Date
        while (((Get-Date) - $spawnStart).TotalSeconds -lt $LoadTimeoutSec) {
            $found = @(Get-Process | Where-Object { $_.ProcessName -like "ra3_1.12*" })
            if ($found.Count -gt 0) { $proc = $found[0]; break }
            Start-Sleep -Milliseconds 400
        }
        if ($null -eq $proc) { throw "Timed out waiting for CoronaLauncher --launch to spawn ra3_1.12.game." }
        Start-Sleep -Milliseconds 3000
    } else {
        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = $GameExe
        $psi.Arguments = "-win -xres 800 -yres 600 -config `"$SkuDef`" -file `"$saveAbs`""
        $psi.WorkingDirectory = (Split-Path -Parent $SkuDef)
        $psi.UseShellExecute = $false
        $psi.EnvironmentVariables["RA3REVO_VERIFY"] = "1"
        if ($NoF7) { $psi.EnvironmentVariables["RA3REVO_NO_F7"] = "1" }
        $proc = [System.Diagnostics.Process]::Start($psi)
        Start-Sleep -Milliseconds 2500
    }

    if ($proc.HasExited) { throw "ra3_1.12.game exited prematurely" }
    & $InjectorExe --no-tail
    if ($LASTEXITCODE -ne 0) { throw "Injector failed (exit=$LASTEXITCODE)" }

    $t0 = Get-Date
    $started = $false
    while (((Get-Date) - $t0).TotalSeconds -lt $LoadTimeoutSec) {
        if ($proc.HasExited) { throw "ra3_1.12.game exited while loading savegame" }
        if (Test-Path -LiteralPath $LiveLog) {
            $txt = Get-Content -LiteralPath $LiveLog -Raw -ErrorAction SilentlyContinue
            if ($txt -and $txt -match "\[VERIFY\] TotalChecks=(\d+)" -and [int64]$Matches[1] -gt 0) {
                $started = $true
                break
            }
        }
        Start-Sleep -Milliseconds 500
    }
    if (-not $started) { throw "Timed out waiting for live verification checks to begin." }

    Write-Host "[Running] Live shadow verification active..." -ForegroundColor Green
    $runStart = Get-Date
    while (((Get-Date) - $runStart).TotalSeconds -lt $DurationSec) {
        if ($proc.HasExited) { break }
        Start-Sleep -Milliseconds 1000
    }
}
finally {
    if ($null -ne $coronaCfgOrigBytes -and $null -ne $coronaCfgPath) {
        try { [System.IO.File]::WriteAllBytes($coronaCfgPath, $coronaCfgOrigBytes) } catch {}
    }
    foreach ($f in $createdFlags) {
        Remove-Item -LiteralPath $f -Force -ErrorAction SilentlyContinue
    }
    if ($null -ne $proc -and (-not $proc.HasExited)) {
        try { $proc.Kill(); $proc.WaitForExit(5000) | Out-Null } catch {}
    }
    if ($null -ne $launcherProc -and (-not $launcherProc.HasExited)) {
        try { $launcherProc.Kill(); $launcherProc.WaitForExit(3000) | Out-Null } catch {}
    }
}

Start-Sleep -Milliseconds 300
$lines = Get-Content -LiteralPath $LiveLog -ErrorAction Stop
$verifyLines = @($lines | Where-Object { $_ -match "^\[VERIFY\]" })
$mismatchLines = @($lines | Where-Object { $_ -match "^\[VERIFY-MISMATCH\]" })

if ($verifyLines.Count -eq 0) {
    throw "FAIL: No [VERIFY] lines recorded in $LiveLog"
}

$lastLine = $verifyLines[$verifyLines.Count - 1]
Write-Host ""
Write-Host $lastLine -ForegroundColor Yellow

if ($mismatchLines.Count -gt 0) {
    Write-Host ""
    Write-Host "--- MISMATCH DETAILS (first 20) ---" -ForegroundColor Red
    $mismatchLines | Select-Object -First 20 | ForEach-Object { Write-Host $_ -ForegroundColor Red }
}

if ($lastLine -match "TotalChecks=(\d+)\s*\|\s*Mismatches=(\d+)") {
    $total = [int64]$Matches[1]
    $mism  = [int64]$Matches[2]
    if ($total -gt 0 -and $mism -eq 0) {
        Write-Host ""
        Write-Host ("[PASS] 100% BIT-EXACT DETERMINISM VERIFIED: {0:N0} live checks, 0 mismatches!" -f $total) -ForegroundColor Green
        exit 0
    } else {
        Write-Host ""
        Write-Host ("[FAIL] Determinism check failed: TotalChecks={0:N0}, Mismatches={1:N0}" -f $total, $mism) -ForegroundColor Red
        exit 1
    }
}
throw "FAIL: Could not parse [VERIFY] line: $lastLine"
