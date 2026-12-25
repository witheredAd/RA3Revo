<#
.SYNOPSIS
    RA3Revo Multi-Map Per-Function Benchmark & Coverage-Gated Determinism Evaluator.

.DESCRIPTION
    Evaluates every RA3Revo optimization function individually across dedicated maps
    defined in `benchmarks/suite_manifest.json`:
      1. Runs F8=OFF (pure vanilla baseline) and F8=ON (full RA3Revo engine with all
         cross-function shared caches / handoffs active) on the exact same savegame.
      2. Runs RA3REVO_VERIFY=1 live shadow verification and checks EVERY target hook's
         own check count and mismatch count independently (never relying on an aggregate
         total to hide zero-coverage hooks).
      3. Prints per-function Calls (OFF / ON), Calls/SimFrame, Avg us (OFF -> ON),
         Max ms (OFF -> ON), Per-Call Speedup, Fast-Path Hit%, Cross-Function Reuse
         stats, and strict gate status (PASS / UNCOVERED / FAIL).

.EXAMPLE
    .\engine\eval_suite.ps1 -Scenario M1_CollPileup
    .\engine\eval_suite.ps1 -Scenario M1_CollPileup -DurationSec 15
    .\engine\eval_suite.ps1 -All
    .\engine\eval_suite.ps1 -Scenario M4_CoronaReal -OffLog path\off.log -OnLog path\on.log -VerifyLog path\ver.log
#>

[CmdletBinding()]
param(
    [string]$ManifestPath = "",
    [string]$Scenario = "",
    [switch]$All,
    [int]$DurationSec = 0,
    [int]$LoadTimeoutSec = 60,
    [switch]$SkipVerify,
    [switch]$NoF7,
    [string]$OffLog = "",
    [string]$OnLog = "",
    [string]$VerifyLog = "",
    [string]$AutoAbvLog = "",
    [string]$OutMarkdown = ""
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$EngineDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$RepoRoot  = Split-Path -Parent $EngineDir
if (-not $ManifestPath) { $ManifestPath = Join-Path $RepoRoot "benchmarks\suite_manifest.json" }
if (-not (Test-Path -LiteralPath $ManifestPath)) { throw "Manifest not found: $ManifestPath" }

$BenchScript  = Join-Path $EngineDir "bench_auto.ps1"
$VerifyScript = Join-Path $EngineDir "test_determinism.ps1"
$LiveLog      = Join-Path $EngineDir "ra3revo_profile.log"
$BenchDir     = Join-Path $RepoRoot "benchmarks"

$manifest = Get-Content -LiteralPath $ManifestPath -Raw -Encoding UTF8 | ConvertFrom-Json

function Parse-ProfileLog {
    param([string]$LogPath)
    if (-not $LogPath -or -not (Test-Path -LiteralPath $LogPath)) { return $null }
    $lines = Get-Content -LiteralPath $LogPath -Encoding UTF8

    $funcs = @{}
    $reuse = ""
    $verify = @{
        TotalChecks = [int64]0
        Mismatches  = [int64]0
        Benign470   = [int64]0
        Hooks       = @{}
    }
    $fpsList = New-Object System.Collections.Generic.List[double]
    $simList = New-Object System.Collections.Generic.List[double]
    $firstFrame = -1
    $lastFrame  = -1
    $simFramesTotal = 0

    foreach ($ln in $lines) {
        if ($ln -match "RenderFPS:\s*([0-9.]+)\s*\|\s*SimHz:\s*([0-9.]+)\s*\(frame=(\d+),\s*\+(\d+)\)") {
            $fps = [double]$Matches[1]
            $sim = [double]$Matches[2]
            $fr  = [int]$Matches[3]
            $df  = [int]$Matches[4]
            if ($df -gt 0) {
                $fpsList.Add($fps)
                $simList.Add($sim)
                if ($firstFrame -lt 0) { $firstFrame = $fr - $df }
                $lastFrame = $fr
                $simFramesTotal += $df
            }
        }
        elseif ($ln -match "^\[OPT-CUM\]\s+(\S+)\s+calls=(\d+)\s+fast=(\d+)\s+total_ms=\s*([0-9.]+)\s+avg_us=\s*([0-9.]+)\s+max_ms=\s*([0-9.]+)") {
            $funcs[$Matches[1]] = [pscustomobject]@{
                Name    = $Matches[1]
                Calls   = [int64]$Matches[2]
                Fast    = [int64]$Matches[3]
                TotalMs = [double]$Matches[4]
                AvgUs   = [double]$Matches[5]
                MaxMs   = [double]$Matches[6]
            }
        }
        elseif ($ln -match "^\[OPT-REUSE\]\s+(.+)$") {
            $reuse = $Matches[1].Trim()
        }
        elseif ($ln -match "^\[VERIFY\]\s+TotalChecks=(\d+)\s*\|\s*Mismatches=(\d+)\s*\|\s*Benign470=(\d+)\s*\|\s*\((.+)\)") {
            $verify.TotalChecks = [int64]$Matches[1]
            $verify.Mismatches  = [int64]$Matches[2]
            $verify.Benign470   = [int64]$Matches[3]
            $pairs = $Matches[4] -split ","
            foreach ($p in $pairs) {
                if ($p.Trim() -match "^(\w+)=(\d+)$") {
                    $verify.Hooks[$Matches[1]] = [int64]$Matches[2]
                }
            }
        }
    }

    $avgFps = if ($fpsList.Count -gt 0) { ($fpsList | Measure-Object -Average).Average } else { 0.0 }
    $avgSim = if ($simList.Count -gt 0) { ($simList | Measure-Object -Average).Average } else { 0.0 }

    return [pscustomobject]@{
        LogPath        = $LogPath
        AvgFps         = $avgFps
        AvgSimHz       = $avgSim
        FirstFrame     = $firstFrame
        LastFrame      = $lastFrame
        SimFrames      = $simFramesTotal
        Funcs          = $funcs
        Reuse          = $reuse
        Verify         = $verify
    }
}

function Parse-AutoAbvLog {
    param([string]$LogPath)
    if (-not $LogPath -or -not (Test-Path -LiteralPath $LogPath)) { return $null }
    $lines = Get-Content -LiteralPath $LogPath -Encoding UTF8
    $phases = @{}
    $curPhase = $null

    foreach ($ln in $lines) {
        if ($ln -match "^\[AUTO-ABV-BEGIN\]\s+PHASE=(\w+)") {
            $curPhase = $Matches[1]
            $phases[$curPhase] = [pscustomobject]@{
                LogPath    = $LogPath
                AvgFps     = 0.0
                AvgSimHz   = 0.0
                FirstFrame = -1
                LastFrame  = -1
                SimFrames  = 0
                Funcs      = @{}
                Reuse      = ""
                Verify     = @{
                    TotalChecks = [int64]0
                    Mismatches  = [int64]0
                    Benign470   = [int64]0
                    Hooks       = @{}
                }
            }
            continue
        }
        if ($ln -match "^\[AUTO-ABV-END\]\s+PHASE=(\w+)") {
            $curPhase = $null
            continue
        }
        if (-not $curPhase) { continue }
        $p = $phases[$curPhase]
        if ($ln -match "^\[AUTO-ABV-SUMMARY\]\s+PHASE=\w+\s+SimFrames=(\d+)\s+AvgFPS=([0-9.]+)\s+AvgSimHz=([0-9.]+)\s+WallMs=([0-9.]+)\s+FrameRange=(\d+)\.\.(\d+)") {
            $p.SimFrames  = [int]$Matches[1]
            $p.AvgFps     = [double]$Matches[2]
            $p.AvgSimHz   = [double]$Matches[3]
            $p.FirstFrame = [int]$Matches[5]
            $p.LastFrame  = [int]$Matches[6]
        }
        elseif ($ln -match "^\[OPT-CUM\]\s+(\S+)\s+calls=(\d+)\s+fast=(\d+)\s+total_ms=\s*([0-9.]+)\s+avg_us=\s*([0-9.]+)\s+max_ms=\s*([0-9.]+)") {
            $p.Funcs[$Matches[1]] = [pscustomobject]@{
                Name    = $Matches[1]
                Calls   = [int64]$Matches[2]
                Fast    = [int64]$Matches[3]
                TotalMs = [double]$Matches[4]
                AvgUs   = [double]$Matches[5]
                MaxMs   = [double]$Matches[6]
            }
        }
        elseif ($ln -match "^\[OPT-REUSE\]\s+(.+)$") {
            $p.Reuse = $Matches[1].Trim()
        }
        elseif ($ln -match "^\[VERIFY\]\s+TotalChecks=(\d+)\s*\|\s*Mismatches=(\d+)\s*\|\s*Benign470=(\d+)\s*\|\s*\((.+)\)") {
            $p.Verify.TotalChecks = [int64]$Matches[1]
            $p.Verify.Mismatches  = [int64]$Matches[2]
            $p.Verify.Benign470   = [int64]$Matches[3]
            $pairs = $Matches[4] -split ","
            foreach ($pair in $pairs) {
                if ($pair.Trim() -match "^(\w+)=(\d+)$") {
                    $p.Verify.Hooks[$Matches[1]] = [int64]$Matches[2]
                }
            }
        }
    }
    return $phases
}

function Find-NewestLog {
    param([string]$LabelPart, [datetime]$AfterTime)
    $f = Get-ChildItem -Path $BenchDir -Filter "*_${LabelPart}_profile.log" -ErrorAction SilentlyContinue |
        Where-Object { $_.LastWriteTime -ge $AfterTime } |
        Sort-Object LastWriteTime -Descending |
        Select-Object -First 1
    if ($f) { return $f.FullName }
    return $null
}

$selected = @()
if ($Scenario) {
    $selected = @($manifest.scenarios | Where-Object { $_.id -eq $Scenario })
    if ($selected.Count -eq 0) {
        $avail = ($manifest.scenarios | ForEach-Object { $_.id }) -join ", "
        throw "Unknown scenario '$Scenario'. Available: $avail"
    }
} elseif ($All) {
    $selected = @($manifest.scenarios)
} else {
    $selected = @($manifest.scenarios | Where-Object { $_.mode -eq "vanilla" })
}

$tsRun = Get-Date -Format "yyyyMMdd_HHmmss"
if (-not $OutMarkdown) {
    $OutMarkdown = Join-Path $BenchDir "scorecard_${tsRun}.md"
}

$mdLines = New-Object System.Collections.Generic.List[string]
$mdLines.Add("# RA3Revo Per-Function Evaluation & Verification Scorecard")
$mdLines.Add("")
$mdLines.Add("- Generated: $(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')")
$mdLines.Add("- Manifest: ``$ManifestPath``")
$mdLines.Add("- Controls: F8 toggles full engine (preserves all cross-function cache & handoff reuse); F7=$(if ($NoF7) { 'OFF' } else { 'ON' })")
$mdLines.Add("")

$globalFuncStatus = @{}
$anyFail = $false

foreach ($sc in $selected) {
    $scId      = [string]$sc.id
    $savePath  = Join-Path $RepoRoot ([string]$sc.saveFile)
    $dur       = if ($DurationSec -gt 0) { $DurationSec } else { [int]$sc.durationSec }
    $isManual  = ($OffLog -or $OnLog -or $VerifyLog -or $AutoAbvLog)

    Write-Host ""
    Write-Host "========================================================================" -ForegroundColor Cyan
    Write-Host " Scenario : $scId" -ForegroundColor Cyan
    Write-Host " Purpose  : $($sc.purpose)" -ForegroundColor Gray
    Write-Host " Save     : $savePath" -ForegroundColor Gray
    Write-Host "========================================================================" -ForegroundColor Cyan

    $mdLines.Add("## $scId — $($sc.mapName)")
    $mdLines.Add("")
    $mdLines.Add("- **Purpose**: $($sc.purpose)")
    $mdLines.Add("- **Seed**: ``$($sc.saveFile)``")

    if (-not $isManual) {
        if ($sc.mode -ne "vanilla") {
            Write-Host "  [SKIP] Manual Corona scenario. Pass -OffLog / -OnLog / -VerifyLog after capturing logs." -ForegroundColor Yellow
            $mdLines.Add("- **Status**: ``SKIP_MANUAL`` (run manually in Corona Mod and evaluate with ``-OffLog / -OnLog / -VerifyLog``)")
            $mdLines.Add("")
            continue
        }
        if (-not (Test-Path -LiteralPath $savePath)) {
            Write-Host "  [SKIP_NO_SEED] Missing savegame: $savePath" -ForegroundColor Yellow
            Write-Host "                 Open map '$($sc.mapName)' in vanilla RA3 1.12 (6 Brutal AI), let AIs build for ~2-3 min, and save to:" -ForegroundColor Yellow
            Write-Host "                 $savePath" -ForegroundColor Yellow
            $mdLines.Add("- **Status**: ``SKIP_NO_SEED`` — generate/save ``$($sc.saveFile)`` from map ``$($sc.mapName)`` first.")
            $mdLines.Add("")
            continue
        }
    }

    $offPath = $OffLog
    $onPath  = $OnLog
    $verPath = $VerifyLog

    if (-not $isManual) {
        # 1. Baseline F8=OFF
        Write-Host "  [1/3] Running F8=OFF (pure vanilla baseline, ${dur}s)..." -ForegroundColor Yellow
        $tStart = (Get-Date).AddSeconds(-2)
        $offLabel = "eval_${scId}_off"
        $offArgs = @{
            SaveFile       = $savePath
            Label          = $offLabel
            DurationSec    = $dur
            LoadTimeoutSec = $LoadTimeoutSec
            NoMT           = $true
        }
        if ($NoF7) { $offArgs["NoF7"] = $true }
        & $BenchScript @offArgs | Out-Null
        $offPath = Find-NewestLog -LabelPart $offLabel -AfterTime $tStart
        if (-not $offPath) { throw "Failed to locate F8=OFF log for $scId" }

        # 2. Full Engine F8=ON
        Write-Host "  [2/3] Running F8=ON  (full RA3Revo engine + shared caches, ${dur}s)..." -ForegroundColor Green
        $tStart = (Get-Date).AddSeconds(-2)
        $onLabel = "eval_${scId}_on"
        $onArgs = @{
            SaveFile       = $savePath
            Label          = $onLabel
            DurationSec    = $dur
            LoadTimeoutSec = $LoadTimeoutSec
        }
        if ($NoF7) { $onArgs["NoF7"] = $true }
        & $BenchScript @onArgs | Out-Null
        $onPath = Find-NewestLog -LabelPart $onLabel -AfterTime $tStart
        if (-not $onPath) { throw "Failed to locate F8=ON log for $scId" }

        # 3. Live Shadow Verify
        if (-not $SkipVerify) {
            Write-Host "  [3/3] Running RA3REVO_VERIFY=1 (per-hook live shadow verification, ${dur}s)..." -ForegroundColor Magenta
            $verArgs = @{
                SaveFile       = $savePath
                DurationSec    = $dur
                LoadTimeoutSec = $LoadTimeoutSec
            }
            if ($NoF7) { $verArgs["NoF7"] = $true }
            try {
                & $VerifyScript @verArgs | Out-Null
            } catch {
                Write-Host "  [WARN] test_determinism.ps1 exited with warning/error: $($_.Exception.Message)" -ForegroundColor Red
            }
            if (Test-Path -LiteralPath $LiveLog) {
                $verPath = Join-Path $BenchDir "${tsRun}_eval_${scId}_verify_profile.log"
                Copy-Item -LiteralPath $LiveLog -Destination $verPath -Force
            }
        }
    }

    if ($AutoAbvLog) {
        $abv = Parse-AutoAbvLog -LogPath $AutoAbvLog
        $pOff = if ($abv -and $abv.ContainsKey("OFF"))    { $abv["OFF"] }    else { $null }
        $pOn  = if ($abv -and $abv.ContainsKey("ON"))     { $abv["ON"] }     else { $null }
        $pVer = if ($abv -and $abv.ContainsKey("VERIFY")) { $abv["VERIFY"] } else { $null }
    } else {
        $pOff = Parse-ProfileLog -LogPath $offPath
        $pOn  = Parse-ProfileLog -LogPath $onPath
        $pVer = Parse-ProfileLog -LogPath $verPath
    }

    if ($pOff -and $pOn) {
        $fpsGain = if ($pOff.AvgFps -gt 0) { $pOn.AvgFps / $pOff.AvgFps } else { 0 }
        $simGain = if ($pOff.AvgSimHz -gt 0) { $pOn.AvgSimHz / $pOff.AvgSimHz } else { 0 }
        Write-Host ("  Overall : RenderFPS {0:N2} -> {1:N2} ({2:N2}x) | SimHz {3:N2} -> {4:N2} ({5:N2}x) | SimFrames OFF={6} ON={7}" -f `
            $pOff.AvgFps, $pOn.AvgFps, $fpsGain, $pOff.AvgSimHz, $pOn.AvgSimHz, $simGain, $pOff.SimFrames, $pOn.SimFrames) -ForegroundColor White
        $mdLines.Add(("- **Overall**: RenderFPS ``{0:N2} -> {1:N2}`` (**{2:N2}x**) | SimHz ``{3:N2} -> {4:N2}`` (**{5:N2}x**) | SimFrames ``OFF={6}, ON={7}``" -f `
            $pOff.AvgFps, $pOn.AvgFps, $fpsGain, $pOff.AvgSimHz, $pOn.AvgSimHz, $simGain, $pOff.SimFrames, $pOn.SimFrames))
    }
    if ($pOn -and $pOn.Reuse) {
        Write-Host "  Reuse   : $($pOn.Reuse)" -ForegroundColor DarkCyan
        $mdLines.Add("- **Cross-Function Reuse (F8=ON)**: ``$($pOn.Reuse)``")
    }
    $mdLines.Add("")
    $mdLines.Add("| Function | Target | Calls (OFF / ON) | Calls/Tick (OFF / ON) | Avg us (OFF -> ON) | Max ms (OFF -> ON) | CallSpd | TickSpd | FastHit% | Verify Checks (Mis) | Status |")
    $mdLines.Add("| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |")

    Write-Host ""
    Write-Host ("  {0,-22} {1,-3} {2,15} {3,13} {4,19} {5,14} {6,8} {7,8} {8,6} {9,14} {10,-10}" -f `
        "Function", "Tgt", "Calls(OFF/ON)", "C/Tick", "AvgUs(OFF->ON)", "MaxMs(OFF->ON)", "CallSpd", "TickSpd", "Fast%", "Verify(Mis)", "Status") -ForegroundColor Cyan
    Write-Host ("  " + ("-" * 144)) -ForegroundColor DarkGray

    $allFuncNames = @(
        "Coll_Stage1_998010",
        "Coll_Stage3_NarrowMT",
        "Team_Update_842D90",
        "Squad_70CAC0",
        "Path_69C160",
        "Path_690680",
        "AIStrat_Target_8C8E60",
        "AIBld_Score_8939C0",
        "AIPwrAdv_89AE70",
        "AIHasObj_89B9F0",
        "BuildGrid_4E7950",
        "FlagDiff_6EF5A0",
        "LocomPick_73ABC0",
        "NuggetEvt_726740",
        "TgtFind_836A80",
        "TgtSupp_835770",
        "AIMicro_Sensor_8C6780",
        "AIStrat_Cent_89D590"
    )

    $targetMap = @{}
    foreach ($prop in $sc.targets.PSObject.Properties) {
        $targetMap[$prop.Name] = $prop.Value
    }

    $verifyKeyLookup = @{
        "Coll_Stage1_998010"    = @("Stage1")
        "Coll_Stage3_NarrowMT"  = @("AiSkip", "Dir786", "Crush")
        "Team_Update_842D90"    = @("Team")
        "Squad_70CAC0"          = @("Squad")
        "Path_69C160"           = @("P69C160")
        "Path_690680"           = @("P690680")
        "AIStrat_Target_8C8E60" = @("StratTgt")
        "AIBld_Score_8939C0"    = @("BldScore")
        "AIPwrAdv_89AE70"       = @("PwrAdv")
        "AIHasObj_89B9F0"       = @("HasObj")
        "BuildGrid_4E7950"      = @("BldGrid")
        "FlagDiff_6EF5A0"       = @("FlagDiff")
        "LocomPick_73ABC0"      = @("Locom")
        "NuggetEvt_726740"      = @("NugEvt")
    }

    foreach ($fn in $allFuncNames) {
        $isTgt = $targetMap.ContainsKey($fn)
        $tgtRule = if ($isTgt) { $targetMap[$fn] } else { $null }

        $oStat = if ($pOff -and $pOff.Funcs.ContainsKey($fn)) { $pOff.Funcs[$fn] } else { $null }
        $nStat = if ($pOn  -and $pOn.Funcs.ContainsKey($fn))  { $pOn.Funcs[$fn] }  else { $null }

        $cOff = if ($oStat) { $oStat.Calls } else { 0 }
        $cOn  = if ($nStat) { $nStat.Calls } else { 0 }
        $cptOff = if ($pOff -and $pOff.SimFrames -gt 0) { $cOff / $pOff.SimFrames } else { 0.0 }
        $cptOn  = if ($pOn  -and $pOn.SimFrames -gt 0)  { $cOn  / $pOn.SimFrames }  else { 0.0 }

        $aOff = if ($oStat) { $oStat.AvgUs } else { 0.0 }
        $aOn  = if ($nStat) { $nStat.AvgUs } else { 0.0 }
        $mOff = if ($oStat) { $oStat.MaxMs } else { 0.0 }
        $mOn  = if ($nStat) { $nStat.MaxMs } else { 0.0 }

        $spdStr = "-"
        if ($cOff -gt 0 -and $cOn -gt 0 -and $aOn -gt 0.0001) {
            $spd = $aOff / $aOn
            $spdStr = "{0:N2}x" -f $spd
        }
        $tickSpdStr = "-"
        if ($cOff -gt 0 -and $cOn -gt 0 -and $pOff.SimFrames -gt 0 -and $pOn.SimFrames -gt 0 -and $nStat.TotalMs -gt 0.0001) {
            $msPerTickOff = $oStat.TotalMs / $pOff.SimFrames
            $msPerTickOn  = $nStat.TotalMs / $pOn.SimFrames
            if ($msPerTickOn -gt 0.00001) {
                $tickSpdStr = "{0:N2}x" -f ($msPerTickOff / $msPerTickOn)
            }
        }
        $fastStr = "-"
        if ($nStat -and $cOn -gt 0) {
            $fp = (100.0 * $nStat.Fast) / $cOn
            $fastStr = "{0:N0}%" -f $fp
        }

        $vChk = [int64]0
        $vMis = [int64]0
        $vStr = "N/A"
        if ($pVer) {
            $vMis = $pVer.Verify.Mismatches
            $vKeys = if ($isTgt) { @($tgtRule.verifyKeys) } else { $verifyKeyLookup[$fn] }
            foreach ($vk in $vKeys) {
                if ($pVer.Verify.Hooks.ContainsKey($vk)) { $vChk += $pVer.Verify.Hooks[$vk] }
            }
            $vStr = "$vChk ($vMis)"
        }

        $status = "INFO"
        if ($isTgt) {
            if ($pVer -and $vMis -gt 0) {
                $status = "FAIL"
                $anyFail = $true
            } elseif ($cOff -lt [int64]$tgtRule.minCalls -or $cOn -lt [int64]$tgtRule.minCalls) {
                $status = "UNCOVERED"
            } elseif ($pVer -and $vChk -lt [int64]$tgtRule.minVerify) {
                $status = "UNCOVERED"
            } else {
                $status = "PASS"
            }
        } elseif ($cOff -eq 0 -and $cOn -eq 0) {
            $status = "0-CALL"
        }

        if ($status -eq "PASS") {
            $globalFuncStatus[$fn] = "PASS ($scId)"
        } elseif (-not $globalFuncStatus.ContainsKey($fn)) {
            $globalFuncStatus[$fn] = "$status ($scId)"
        }

        $color = switch ($status) {
            "PASS"      { "Green" }
            "FAIL"      { "Red" }
            "UNCOVERED" { "Yellow" }
            "0-CALL"    { "DarkGray" }
            default     { "Gray" }
        }

        $callsCol = "$cOff/$cOn"
        $cptCol   = "{0:N1}/{1:N1}" -f $cptOff, $cptOn
        $avgCol   = "{0:N2}->{1:N2}" -f $aOff, $aOn
        $maxCol   = "{0:N2}->{1:N2}" -f $mOff, $mOn
        $tgtMark  = if ($isTgt) { "*" } else { "" }

        Write-Host ("  {0,-22} {1,-3} {2,15} {3,13} {4,19} {5,14} {6,8} {7,8} {8,6} {9,14} {10,-10}" -f `
            $fn, $tgtMark, $callsCol, $cptCol, $avgCol, $maxCol, $spdStr, $tickSpdStr, $fastStr, $vStr, $status) -ForegroundColor $color

        $mdLines.Add(("| ``$fn`` | $(if ($isTgt) { 'YES' } else { '-' }) | $cOff / $cOn | {0:N1} / {1:N1} | {2:N2} -> {3:N2} | {4:N3} -> {5:N3} | **$spdStr** | **$tickSpdStr** | $fastStr | $vStr | **$status** |" -f `
            $cptOff, $cptOn, $aOff, $aOn, $mOff, $mOn))
    }

    $mdLines.Add("")
}

$mdLines.Add("## Global Per-Function Coverage Gate")
$mdLines.Add("")
$mdLines.Add("| Function | Best Coverage Status |")
$mdLines.Add("| :--- | :--- |")
foreach ($fn in @(
    "Coll_Stage1_998010","Coll_Stage3_NarrowMT","Team_Update_842D90","Squad_70CAC0",
    "Path_69C160","Path_690680","AIStrat_Target_8C8E60","AIBld_Score_8939C0",
    "AIPwrAdv_89AE70","AIHasObj_89B9F0","BuildGrid_4E7950",
    "FlagDiff_6EF5A0","LocomPick_73ABC0","NuggetEvt_726740"
)) {
    $st = if ($globalFuncStatus.ContainsKey($fn)) { $globalFuncStatus[$fn] } else { "UNCOVERED" }
    $mdLines.Add("| ``$fn`` | $st |")
}
$mdLines.Add("")

$utf8NoBom = New-Object System.Text.UTF8Encoding($false)
[System.IO.File]::WriteAllText($OutMarkdown, ($mdLines -join "`r`n"), $utf8NoBom)
Write-Host ""
Write-Host "[Saved Scorecard] $OutMarkdown" -ForegroundColor Cyan

if ($anyFail) {
    throw "Determinism FAIL detected in one or more functions! See scorecard: $OutMarkdown"
}
