<#
.SYNOPSIS
    RA3Revo automated A/B benchmark runner & telemetry analyzer.

.DESCRIPTION
    Supports three workflows:
      Mode A (Vanilla Auto-Run):
        Launches vanilla `ra3_1.12.game` directly into a `.RA3Skirmish` savegame
        (`-win -xres 800 -yres 600 -file "<SaveFile>"`), injects `RA3RevoEngine.dll`,
        waits for simulation frames to start, records for `-DurationSec` seconds,
        stops the game cleanly, archives CSV/log to `benchmarks\`, and prints a summary.

      Mode B (Corona / Manual Attach):
        Waits for a user-launched `ra3_1.12.game` (e.g. via CoronaLauncher), injects
        `RA3RevoEngine.dll`, records for `-DurationSec` seconds once in-game, archives
        CSV/log (leaving the game running), and prints a summary.

      Mode C (Offline Report / A-B Compare):
        Analyzes an archived `*_frames.csv` file and optionally compares it against a
        baseline CSV (`-CompareWith`), printing exact FPS / SimHz / subsystem deltas.

.EXAMPLE
    # Mode A: Fully automated 60s vanilla stress benchmark from a saved RA3Skirmish
    .\engine\bench_auto.ps1 -SaveFile "$env:USERPROFILE\Documents\Red Alert 3\SaveGames\stress_seed.RA3Skirmish" -DurationSec 60 -Label "p2v2_stress"

.EXAMPLE
    # Mode B: Attach to CoronaLauncher match and capture 60s of live telemetry
    .\engine\bench_auto.ps1 -AttachOnly -DurationSec 60 -Label "corona_p2v2"

.EXAMPLE
    # Mode C: Compare two archived benchmark runs
    .\engine\bench_auto.ps1 -ReportOnly "benchmarks\phase2_v1_frames.csv" -CompareWith "benchmarks\baseline_frames.csv"
#>

[CmdletBinding()]
param(
    [string]$SaveFile = "",
    [switch]$AttachOnly,
    [switch]$Corona,
    [string]$CoronaDir = "",
    [switch]$NoMT,
    [switch]$NoF7,
    [switch]$XRay,
    [string]$ReportOnly = "",
    [string]$CompareWith = "",
    [string]$Label = "run",
    [int]$DurationSec = 60,
    [int]$WarmupSec = 4,
    [int]$LoadTimeoutSec = 90,
    [int]$MinUpdMods = 0,
    [string]$GameExe = "",
    [string]$SkuDef = "",
    [int]$Width = 800,
    [int]$Height = 600,
    [switch]$KeepGameOpen
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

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

$EngineDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$RepoRoot = Split-Path -Parent $EngineDir
$BenchDir = Join-Path $RepoRoot "benchmarks"
$InjectorExe = Join-Path $EngineDir "ra3revo_inject.exe"
$DllPath = Join-Path $EngineDir "RA3RevoEngine.dll"
$LiveCsv = Join-Path $EngineDir "ra3revo_frames.csv"
$LiveLog = Join-Path $EngineDir "ra3revo_profile.log"

function Read-SharedLines {
    param([string]$Path)
    if (-not (Test-Path -LiteralPath $Path)) { return @() }
    $lines = New-Object System.Collections.Generic.List[string]
    $fs = $null
    $sr = $null
    try {
        $fs = [System.IO.File]::Open(
            $Path,
            [System.IO.FileMode]::Open,
            [System.IO.FileAccess]::Read,
            [System.IO.FileShare]::ReadWrite
        )
        $sr = New-Object System.IO.StreamReader($fs)
        while (-not $sr.EndOfStream) {
            $lines.Add($sr.ReadLine())
        }
    }
    finally {
        if ($null -ne $sr) { $sr.Dispose() }
        if ($null -ne $fs) { $fs.Dispose() }
    }
    return $lines.ToArray()
}

function Parse-CsvRows {
    param([string]$Path)
    $lines = @(Read-SharedLines -Path $Path)
    if ($lines.Count -lt 2) { return @() }
    $header = $lines[0].Split(",")
    $rows = New-Object System.Collections.Generic.List[hashtable]
    for ($i = 1; $i -lt $lines.Count; $i++) {
        $line = $lines[$i].Trim()
        if ([string]::IsNullOrEmpty($line)) { continue }
        $cols = $line.Split(",")
        if ($cols.Count -lt $header.Count) { continue }
        $obj = @{}
        for ($c = 0; $c -lt $header.Count; $c++) {
            $k = $header[$c].Trim()
            $v = 0.0
            if ([double]::TryParse($cols[$c], [System.Globalization.NumberStyles]::Float, [System.Globalization.CultureInfo]::InvariantCulture, [ref]$v)) {
                $obj[$k] = $v
            }
            else {
                $obj[$k] = 0.0
            }
        }
        $rows.Add($obj)
    }
    return $rows.ToArray()
}

function Get-Percentile {
    param([double[]]$Values, [double]$P)
    if ($Values.Count -eq 0) { return 0.0 }
    $sorted = $Values | Sort-Object
    $idx = [int][Math]::Floor(($sorted.Count - 1) * $P)
    if ($idx -lt 0) { $idx = 0 }
    if ($idx -ge $sorted.Count) { $idx = $sorted.Count - 1 }
    return [double]$sorted[$idx]
}

function Get-Mean {
    param([double[]]$Values)
    if ($Values.Count -eq 0) { return 0.0 }
    $sum = 0.0
    foreach ($v in $Values) { $sum += $v }
    return $sum / $Values.Count
}

function Summarize-Csv {
    param(
        [string]$Path,
        [int]$SkipRows = 0,
        [int]$MinUpd = 0
    )
    $allRows = Parse-CsvRows -Path $Path
    # Keep live simulation rows (SimFrame > 0 and SimHz > 0)
    $simRows = @($allRows | Where-Object { $_["SimFrame"] -gt 0 -and $_["SimHz"] -gt 0 })
    if ($SkipRows -gt 0 -and $simRows.Count -gt $SkipRows) {
        $simRows = @($simRows | Select-Object -Skip $SkipRows)
    }
    if ($MinUpd -gt 0) {
        $filtered = @($simRows | Where-Object { $_["UpdMods"] -ge $MinUpd })
        if ($filtered.Count -gt 0) { $simRows = $filtered }
    }
    if ($simRows.Count -eq 0) {
        return $null
    }

    $fps = [double[]]@($simRows | ForEach-Object { $_["RenderFPS"] })
    $hz = [double[]]@($simRows | ForEach-Object { $_["SimHz"] })
    $upd = [double[]]@($simRows | ForEach-Object { $_["UpdMods"] })
    $logic = [double[]]@($simRows | ForEach-Object { $_["B05"] })
    $p1 = [double[]]@($simRows | ForEach-Object { $_["B06"] })
    $coll = [double[]]@($simRows | ForEach-Object { $_["B13"] })
    $aiArr = [double[]]@($simRows | ForEach-Object { $_["B14"] })
    $pathArr = [double[]]@($simRows | ForEach-Object { $_["B15"] })
    $scriptArr = [double[]]@($simRows | ForEach-Object { $_["B11"] })
    $updModPct = [double[]]@($simRows | ForEach-Object {
        $b2 = $_["B10"] - $_["B14"] - $_["B15"] - $_["B16"]
        if ($b2 -lt 0) { $b2 = 0.0 }
        $_["B08"] + $_["B09"] + $b2
    })

    $hasV2 = $simRows[0].ContainsKey("B37")
    $hasV1 = (-not $hasV2) -and $simRows[0].ContainsKey("B26")
    $hasPathQ = $simRows[0].ContainsKey("PathQ2Max")

    $aiBuildAvg = $null
    $aiStratAvg = $null
    $teamUpdAvg = $null
    $placeScanAvg = $null
    if ($hasV2) {
        $aiBuildAvg = Get-Mean ([double[]]@($simRows | ForEach-Object { $_["B27"] }))
        $aiStratAvg = Get-Mean ([double[]]@($simRows | ForEach-Object { $_["B28"] }))
        $teamUpdAvg = Get-Mean ([double[]]@($simRows | ForEach-Object { $_["B20"] }))
        $placeScanAvg = Get-Mean ([double[]]@($simRows | ForEach-Object { $_["B37"] }))
    }
    elseif ($hasV1) {
        $aiBuildAvg = Get-Mean ([double[]]@($simRows | ForEach-Object { $_["B22"] }))
        $aiStratAvg = Get-Mean ([double[]]@($simRows | ForEach-Object { $_["B23"] }))
    }

    $q2Peak = $null
    $cellsPeak = $null
    if ($hasPathQ) {
        $q2Peak = ($simRows | ForEach-Object { $_["PathQ2Max"] } | Measure-Object -Maximum).Maximum
        $cellsPeak = ($simRows | ForEach-Object { $_["PathCellsMax"] } | Measure-Object -Maximum).Maximum
    }

    return [ordered]@{
        Path         = $Path
        Schema       = if ($hasV2) { "Phase2-v2" } elseif ($hasV1) { "Phase2-v1" } else { "Baseline" }
        Samples      = $simRows.Count
        StartFrame   = [int]$simRows[0]["SimFrame"]
        EndFrame     = [int]$simRows[$simRows.Count - 1]["SimFrame"]
        AvgFPS       = Get-Mean $fps
        P10FPS       = Get-Percentile $fps 0.10
        MinFPS       = ($fps | Measure-Object -Minimum).Minimum
        AvgSimHz     = Get-Mean $hz
        P10SimHz     = Get-Percentile $hz 0.10
        MinSimHz     = ($hz | Measure-Object -Minimum).Minimum
        AvgUpdMods   = Get-Mean $upd
        PeakUpdMods  = ($upd | Measure-Object -Maximum).Maximum
        LogicPct     = Get-Mean $logic
        UpdModPct    = Get-Mean $updModPct
        TheAIPct     = Get-Mean $aiArr
        LogicP1Pct   = Get-Mean $p1
        ScriptPct    = Get-Mean $scriptArr
        PathPct      = Get-Mean $pathArr
        CollPct      = Get-Mean $coll
        AIBuildPct   = $aiBuildAvg
        AIStratPct   = $aiStratAvg
        TeamUpdPct   = $teamUpdAvg
        PlaceScanPct = $placeScanAvg
        PathQ2Peak   = $q2Peak
        PathCellsMax = $cellsPeak
    }
}

function Format-Delta {
    param([double]$Cur, [double]$Base, [bool]$HigherIsBetter)
    if ([Math]::Abs($Base) -lt 1e-6) { return "n/a" }
    $diff = $Cur - $Base
    $pct = ($diff / $Base) * 100.0
    $sign = if ($diff -ge 0) { "+" } else { "" }
    $tag = ""
    if ($HigherIsBetter) {
        if ($pct -ge 2.0) { $tag = " [BETTER]" } elseif ($pct -le -2.0) { $tag = " [SLOWER]" }
    }
    else {
        if ($pct -le -2.0) { $tag = " [BETTER]" } elseif ($pct -ge 2.0) { $tag = " [HIGHER]" }
    }
    return ("{0}{1:F2} ({0}{2:F1}%){3}" -f $sign, $diff, $pct, $tag)
}

function Print-Summary {
    param($Cur, $Base)
    Write-Host ""
    Write-Host "================ RA3Revo Benchmark Summary ================" -ForegroundColor Cyan
    Write-Host ("  Target : {0} ({1}, {2} samples, SimFrame {3}..{4})" -f (Split-Path -Leaf $Cur.Path), $Cur.Schema, $Cur.Samples, $Cur.StartFrame, $Cur.EndFrame)
    if ($null -ne $Base) {
        Write-Host ("  Base   : {0} ({1}, {2} samples, SimFrame {3}..{4})" -f (Split-Path -Leaf $Base.Path), $Base.Schema, $Base.Samples, $Base.StartFrame, $Base.EndFrame)
    }
    Write-Host "-----------------------------------------------------------"

    $metrics = @(
        @("RenderFPS (Avg)",    "AvgFPS",       "F2", $true),
        @("RenderFPS (P10)",    "P10FPS",       "F2", $true),
        @("RenderFPS (Min)",    "MinFPS",       "F2", $true),
        @("SimHz     (Avg)",    "AvgSimHz",     "F2", $true),
        @("SimHz     (P10)",    "P10SimHz",     "F2", $true),
        @("SimHz     (Min)",    "MinSimHz",     "F2", $true),
        @("UpdMods   (Avg)",    "AvgUpdMods",   "F0", $true),
        @("UpdMods   (Peak)",   "PeakUpdMods",  "F0", $true),
        @("GameLogic (%Wall)",  "LogicPct",     "F2", $false),
        @("  UpdMods (%Wall)",  "UpdModPct",    "F2", $false),
        @("  TheAI   (%Wall)",  "TheAIPct",     "F2", $false),
        @("  LogicP1 (%Wall)",  "LogicP1Pct",   "F2", $false),
        @("  Scripts (%Wall)",  "ScriptPct",    "F2", $false),
        @("  Pathfnd (%Wall)",  "PathPct",      "F2", $false),
        @("  Collisn (%Wall)",  "CollPct",      "F2", $false)
    )

    if ($null -ne $Cur.AIBuildPct)   { $metrics += ,@("  AI.Build (%Wall)", "AIBuildPct",   "F2", $false) }
    if ($null -ne $Cur.AIStratPct)   { $metrics += ,@("  AI.Strat (%Wall)", "AIStratPct",   "F2", $false) }
    if ($null -ne $Cur.TeamUpdPct)   { $metrics += ,@("  Team.Upd (%Wall)", "TeamUpdPct",   "F2", $false) }
    if ($null -ne $Cur.PlaceScanPct) { $metrics += ,@("  Bld.Scan (%Wall)", "PlaceScanPct", "F2", $false) }

    if ($null -eq $Base) {
        Write-Host ("  {0,-20} {1,12}" -f "Metric", "Value")
        foreach ($m in $metrics) {
            $val = $Cur[$m[1]]
            $fmt = "{0:" + $m[2] + "}"
            Write-Host ("  {0,-20} {1,12}" -f $m[0], ($fmt -f $val))
        }
    }
    else {
        Write-Host ("  {0,-20} {1,10} {2,10}   {3}" -f "Metric", "Base", "Current", "Delta")
        foreach ($m in $metrics) {
            $cv = $Cur[$m[1]]
            $bv = $Base[$m[1]]
            $fmt = "{0:" + $m[2] + "}"
            if ($null -eq $bv) {
                Write-Host ("  {0,-20} {1,10} {2,10}   {3}" -f $m[0], "-", ($fmt -f $cv), "n/a")
            }
            else {
                $delta = Format-Delta -Cur $cv -Base $bv -HigherIsBetter $m[3]
                Write-Host ("  {0,-20} {1,10} {2,10}   {3}" -f $m[0], ($fmt -f $bv), ($fmt -f $cv), $delta)
            }
        }
    }

    if ($null -ne $Cur.PathQ2Peak) {
        Write-Host ("  Pathfind Peak Queue : Q2Max={0:F0}, CellsMax={1:F0}" -f $Cur.PathQ2Peak, $Cur.PathCellsMax)
    }
    Write-Host "===========================================================" -ForegroundColor Cyan

    # If a matching _profile.log exists, print the Peak-UpdMods detailed report snapshot
    $logGuess = $Cur.Path -replace "_frames\.csv$", "_profile.log"
    if ($logGuess -ne $Cur.Path -and (Test-Path -LiteralPath $logGuess)) {
        $logLines = Read-SharedLines -Path $logGuess
        $bestIdx = -1
        $bestUpd = -1
        for ($i = 0; $i -lt $logLines.Count; $i++) {
            if ($logLines[$i] -match "^================ \[RA3Revo") {
                if (($i + 1) -lt $logLines.Count -and $logLines[$i + 1] -match "UpdMods:\s*(\d+)") {
                    $u = [int]$Matches[1]
                    if ($u -ge $bestUpd) {
                        $bestUpd = $u
                        $bestIdx = $i
                    }
                }
            }
        }
        if ($bestIdx -ge 0 -and $bestUpd -gt 0) {
            Write-Host ""
            Write-Host ("--- Peak-Load Detailed Report Snapshot ({0}, UpdMods={1}) ---" -f (Split-Path -Leaf $logGuess), $bestUpd) -ForegroundColor DarkCyan
            for ($j = $bestIdx; $j -lt [Math]::Min($logLines.Count, $bestIdx + 48); $j++) {
                if ($j -gt $bestIdx -and $logLines[$j] -match "^================ \[RA3Revo") { break }
                Write-Host $logLines[$j]
            }
        }
    }
}

# ===========================================================================
# Mode C: Offline Report / Compare Only
# ===========================================================================
if (-not [string]::IsNullOrWhiteSpace($ReportOnly)) {
    if (-not (Test-Path -LiteralPath $ReportOnly)) {
        throw "CSV not found: $ReportOnly"
    }
    $curSum = Summarize-Csv -Path $ReportOnly -MinUpd $MinUpdMods
    if ($null -eq $curSum) { throw "No active simulation rows (SimFrame > 0) in $ReportOnly" }
    $baseSum = $null
    if (-not [string]::IsNullOrWhiteSpace($CompareWith)) {
        if (-not (Test-Path -LiteralPath $CompareWith)) {
            throw "Baseline CSV not found: $CompareWith"
        }
        $baseSum = Summarize-Csv -Path $CompareWith -MinUpd $MinUpdMods
    }
    Print-Summary -Cur $curSum -Base $baseSum
    exit 0
}

# ===========================================================================
# Modes A & B: Live Benchmark Capture
# ===========================================================================
if (-not (Test-Path -LiteralPath $InjectorExe)) {
    throw "Missing $InjectorExe. Run .\engine\build.ps1 first."
}
if (-not (Test-Path -LiteralPath $DllPath)) {
    throw "Missing $DllPath. Run .\engine\build.ps1 first."
}
if (-not (Test-Path -LiteralPath $BenchDir)) {
    New-Item -ItemType Directory -Path $BenchDir -Force | Out-Null
}

$launchedProc = $null
$launcherProc = $null
$coronaCfgPath = $null
$coronaCfgOrigBytes = $null
$createdFlags = New-Object System.Collections.Generic.List[string]
try {
    if ($NoMT) { $f = Join-Path $EngineDir "ra3revo_no_mt.flag"; Set-Content -LiteralPath $f -Value "1" -Encoding ASCII; $createdFlags.Add($f) }
    if ($NoF7) { $f = Join-Path $EngineDir "ra3revo_no_f7.flag"; Set-Content -LiteralPath $f -Value "1" -Encoding ASCII; $createdFlags.Add($f) }
    if ($XRay) { $f = Join-Path $EngineDir "ra3revo_xray.flag"; Set-Content -LiteralPath $f -Value "1" -Encoding ASCII; $createdFlags.Add($f) }

    if ($AttachOnly) {
        Write-Host "[Mode B] Waiting for ra3_1.12.game (launch via CoronaLauncher or vanilla)..." -ForegroundColor Yellow
        & $InjectorExe --wait --no-tail
        if ($LASTEXITCODE -ne 0) { throw "ra3revo_inject.exe failed (exit=$LASTEXITCODE)" }
    }
    elseif ($Corona) {
        if (-not $CoronaDir) { $CoronaDir = Join-Path $env:APPDATA "CoronaLauncher" }
        $coronaExe = Join-Path $CoronaDir "CoronaLauncher.exe"
        $coronaCfgPath = Join-Path $CoronaDir "CoronaData\Config.json"
        if (-not (Test-Path -LiteralPath $coronaExe)) { throw "CoronaLauncher.exe not found: $coronaExe" }
        if (-not (Test-Path -LiteralPath $coronaCfgPath)) { throw "Corona Config.json not found: $coronaCfgPath" }

        $existing = @(Get-Process | Where-Object { $_.ProcessName -like "ra3_1.12*" })
        if ($existing.Count -gt 0) {
            throw "ra3_1.12.game is already running (PID=$($existing.Id -join ',')). Close it or use -AttachOnly."
        }
        if (Test-Path -LiteralPath $LiveCsv) { Remove-Item -LiteralPath $LiveCsv -Force -ErrorAction SilentlyContinue }
        if (Test-Path -LiteralPath $LiveLog) { Remove-Item -LiteralPath $LiveLog -Force -ErrorAction SilentlyContinue }

        # Backup Config.json verbatim and inject temporary -win/-file GameParameter
        $coronaCfgOrigBytes = [System.IO.File]::ReadAllBytes($coronaCfgPath)
        $cfgText = [System.Text.Encoding]::UTF8.GetString($coronaCfgOrigBytes)
        $cfgObj = $cfgText | ConvertFrom-Json
        $gp = "-win -xres $Width -yres $Height"
        if (-not [string]::IsNullOrWhiteSpace($SaveFile)) {
            if (-not (Test-Path -LiteralPath $SaveFile)) { throw "SaveFile not found: $SaveFile" }
            $saveAbs = (Resolve-Path -LiteralPath $SaveFile).Path
            $gp = "$gp -file `"$saveAbs`""
        }
        $cfgObj.GameParameter = $gp
        $cfgObj.UpdateAtLaunch = $false
        $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
        [System.IO.File]::WriteAllText($coronaCfgPath, ($cfgObj | ConvertTo-Json -Depth 10), $utf8NoBom)

        Write-Host "[Mode Corona] Launching official CoronaLauncher --launch ..." -ForegroundColor Green
        Write-Host "              GameParameter = $gp"
        $launcherProc = Start-Process -FilePath $coronaExe -ArgumentList "--launch" -WorkingDirectory $CoronaDir -PassThru

        # Wait up to LoadTimeoutSec for CoronaLauncher to spawn ra3_1.12.game
        $spawnStart = Get-Date
        while (((Get-Date) - $spawnStart).TotalSeconds -lt $LoadTimeoutSec) {
            $found = @(Get-Process | Where-Object { $_.ProcessName -like "ra3_1.12*" })
            if ($found.Count -gt 0) {
                $launchedProc = $found[0]
                break
            }
            Start-Sleep -Milliseconds 400
        }
        if ($null -eq $launchedProc) {
            throw "Timed out waiting for CoronaLauncher --launch to spawn ra3_1.12.game."
        }
        Start-Sleep -Milliseconds 3000
        if ($launchedProc.HasExited) {
            throw "ra3_1.12.game exited prematurely after CoronaLauncher launch."
        }
        Write-Host "[Inject] Attaching RA3RevoEngine.dll to Corona ra3_1.12.game (PID=$($launchedProc.Id))..." -ForegroundColor Green
        & $InjectorExe --no-tail
        if ($LASTEXITCODE -ne 0) { throw "ra3revo_inject.exe failed (exit=$LASTEXITCODE)" }
    }
    else {
        if ([string]::IsNullOrWhiteSpace($SaveFile)) {
            throw "Specify -SaveFile <path.RA3Skirmish> (Mode A), -Corona (Mode Corona), -AttachOnly (Mode B), or -ReportOnly <csv> (Mode C)."
        }
        if (-not (Test-Path -LiteralPath $SaveFile)) {
            throw "SaveFile not found: $SaveFile"
        }
        if (-not (Test-Path -LiteralPath $GameExe)) {
            throw "GameExe not found: $GameExe"
        }
        $existing = @(Get-Process | Where-Object { $_.ProcessName -like "ra3_1.12*" })
        if ($existing.Count -gt 0) {
            throw "ra3_1.12.game is already running (PID=$($existing.Id -join ',')). Close it or use -AttachOnly."
        }

        # Clear stale live logs before launching
        if (Test-Path -LiteralPath $LiveCsv) { Remove-Item -LiteralPath $LiveCsv -Force -ErrorAction SilentlyContinue }
        if (Test-Path -LiteralPath $LiveLog) { Remove-Item -LiteralPath $LiveLog -Force -ErrorAction SilentlyContinue }

        $saveAbs = (Resolve-Path -LiteralPath $SaveFile).Path
        $argStr = "-win -xres $Width -yres $Height -config `"$SkuDef`" -file `"$saveAbs`""
        Write-Host "[Mode A] Launching vanilla RA3 1.12..." -ForegroundColor Green
        Write-Host "         $GameExe $argStr"

        $psi = New-Object System.Diagnostics.ProcessStartInfo
        $psi.FileName = $GameExe
        $psi.Arguments = $argStr
        $psi.WorkingDirectory = (Split-Path -Parent $SkuDef)
        $psi.UseShellExecute = $false
        $launchedProc = [System.Diagnostics.Process]::Start($psi)
        if ($null -eq $launchedProc) { throw "Failed to launch $GameExe" }

        Start-Sleep -Milliseconds 2500
        if ($launchedProc.HasExited) {
            throw "ra3_1.12.game exited prematurely with code $($launchedProc.ExitCode)"
        }
        Write-Host "[Inject] Attaching RA3RevoEngine.dll to PID=$($launchedProc.Id)..." -ForegroundColor Green
        & $InjectorExe --no-tail
        if ($LASTEXITCODE -ne 0) { throw "ra3revo_inject.exe failed (exit=$LASTEXITCODE)" }
    }

    # Wait for live simulation to start (SimFrame advancing)
    Write-Host "[Wait] Waiting for match simulation to start (timeout ${LoadTimeoutSec}s)..." -ForegroundColor Yellow
    $loadStart = Get-Date
    $initialRows = @(Parse-CsvRows -Path $LiveCsv)
    $baselineSimFrame = 0
    if ($initialRows.Count -gt 0) {
        $baselineSimFrame = [int]$initialRows[$initialRows.Count - 1]["SimFrame"]
    }

    $simStarted = $false
    while (((Get-Date) - $loadStart).TotalSeconds -lt $LoadTimeoutSec) {
        if ($null -ne $launchedProc -and $launchedProc.HasExited) {
            throw "ra3_1.12.game exited while loading savegame (code $($launchedProc.ExitCode))."
        }
        $rows = @(Parse-CsvRows -Path $LiveCsv)
        if ($rows.Count -gt 0) {
            $last = $rows[$rows.Count - 1]
            if ([int]$last["SimFrame"] -gt $baselineSimFrame -and $last["SimHz"] -gt 0) {
                $simStarted = $true
                break
            }
        }
        Start-Sleep -Milliseconds 500
    }
    if (-not $simStarted) {
        throw "Timed out waiting for SimFrame to advance after ${LoadTimeoutSec}s."
    }

    Write-Host ("[Run] Simulation live! Capturing {0}s (warmup={1}s)..." -f $DurationSec, $WarmupSec) -ForegroundColor Green
    $runStart = Get-Date
    $lastPrintedRep = -1
    while (((Get-Date) - $runStart).TotalSeconds -lt $DurationSec) {
        if ($null -ne $launchedProc -and $launchedProc.HasExited) {
            Write-Host "[Warn] ra3_1.12.game exited early during benchmark." -ForegroundColor Yellow
            break
        }
        $rows = @(Parse-CsvRows -Path $LiveCsv)
        if ($rows.Count -gt 0) {
            $r = $rows[$rows.Count - 1]
            $rep = [int]$r["Report"]
            if ($rep -ne $lastPrintedRep -and $r["SimFrame"] -gt 0) {
                $lastPrintedRep = $rep
                $elap = [int]((Get-Date) - $runStart).TotalSeconds
                Write-Host ("  [{0,3}s/{1}s] Rep#{2,-3} Frame={3,-6} FPS={4,5:F1} SimHz={5,5:F1} UpdMods={6,6:F0} Logic={7,5:F1}% AI={8,4:F1}% Path={9,4:F1}%" -f `
                    $elap, $DurationSec, $rep, $r["SimFrame"], $r["RenderFPS"], $r["SimHz"], $r["UpdMods"], $r["B05"], $r["B14"], $r["B15"])
            }
        }
        Start-Sleep -Milliseconds 1000
    }
}
finally {
    if ($null -ne $coronaCfgOrigBytes -and $null -ne $coronaCfgPath) {
        try { [System.IO.File]::WriteAllBytes($coronaCfgPath, $coronaCfgOrigBytes) } catch { }
    }
    foreach ($f in $createdFlags) {
        Remove-Item -LiteralPath $f -Force -ErrorAction SilentlyContinue
    }
    if ($null -ne $launchedProc -and (-not $KeepGameOpen) -and (-not $launchedProc.HasExited)) {
        Write-Host "[Stop] Closing ra3_1.12.game (PID=$($launchedProc.Id))..." -ForegroundColor Yellow
        try {
            $launchedProc.Kill()
            $launchedProc.WaitForExit(5000) | Out-Null
        }
        catch { }
    }
    if ($null -ne $launcherProc -and (-not $KeepGameOpen) -and (-not $launcherProc.HasExited)) {
        try { $launcherProc.Kill(); $launcherProc.WaitForExit(3000) | Out-Null } catch { }
    }
}

# Archive CSV and profile log
$stamp = Get-Date -Format "yyyyMMdd_HHmmss"
$safeLabel = ($Label -replace "[^A-Za-z0-9_\-]", "_")
$archCsv = Join-Path $BenchDir ("{0}_{1}_frames.csv" -f $stamp, $safeLabel)
$archLog = Join-Path $BenchDir ("{0}_{1}_profile.log" -f $stamp, $safeLabel)

Start-Sleep -Milliseconds 400
if (Test-Path -LiteralPath $LiveCsv) {
    $csvLines = Read-SharedLines -Path $LiveCsv
    [System.IO.File]::WriteAllLines($archCsv, $csvLines)
}
if (Test-Path -LiteralPath $LiveLog) {
    $logLines = Read-SharedLines -Path $LiveLog
    [System.IO.File]::WriteAllLines($archLog, $logLines)
}

Write-Host "[Saved] $archCsv" -ForegroundColor Green
Write-Host "[Saved] $archLog" -ForegroundColor Green

$skipRows = [int][Math]::Floor($WarmupSec / 2)
$curSum = Summarize-Csv -Path $archCsv -SkipRows $skipRows -MinUpd $MinUpdMods
if ($null -eq $curSum) {
    throw "No simulation samples captured in $archCsv"
}
$baseSum = $null
if (-not [string]::IsNullOrWhiteSpace($CompareWith) -and (Test-Path -LiteralPath $CompareWith)) {
    $baseSum = Summarize-Csv -Path $CompareWith -MinUpd $MinUpdMods
}
Print-Summary -Cur $curSum -Base $baseSum
