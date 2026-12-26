$ErrorActionPreference = 'Stop'
$engDir = $PSScriptRoot
$srcDir = Join-Path $engDir 'src'
$objDir = Join-Path $engDir '_obj'
$batPath = Join-Path $engDir '_do_build.bat'

function Find-VcVars32 {
    if ($env:VCVARS32 -and (Test-Path -LiteralPath $env:VCVARS32)) {
        return $env:VCVARS32
    }
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (Test-Path -LiteralPath $vswhere) {
        $vsRoot = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
        if ($vsRoot) {
            $cand = Join-Path $vsRoot.Trim() 'VC\Auxiliary\Build\vcvars32.bat'
            if (Test-Path -LiteralPath $cand) { return $cand }
        }
    }
    foreach ($drive in @('C:', 'D:', 'E:')) {
        foreach ($ver in @('2022', '2019')) {
            foreach ($ed in @('Enterprise', 'Professional', 'Community', 'BuildTools')) {
                $cand = "$drive\Program Files\Microsoft Visual Studio\$ver\$ed\VC\Auxiliary\Build\vcvars32.bat"
                if (Test-Path -LiteralPath $cand) { return $cand }
                $cand86 = "$drive\Program Files (x86)\Microsoft Visual Studio\$ver\$ed\VC\Auxiliary\Build\vcvars32.bat"
                if (Test-Path -LiteralPath $cand86) { return $cand86 }
            }
        }
    }
    return $null
}

$vcvars = Find-VcVars32
if (-not $vcvars) {
    throw "Cannot locate Visual Studio x86 toolchain (vcvars32.bat). Install MSVC Build Tools or set VCVARS32."
}

$srcFiles = @(Get-ChildItem -Path $srcDir -Filter '*.cpp' | Sort-Object Name | ForEach-Object { "src\$($_.Name)" })
if ($srcFiles.Count -eq 0) {
    throw "No .cpp files found under $srcDir"
}
$srcArgs = $srcFiles -join ' '

New-Item -ItemType Directory -Force -Path $objDir | Out-Null

$bat = @"
@echo off
call "$vcvars" >nul
if errorlevel 1 exit /b 1
cd /d "$engDir"
cl.exe /nologo /MP /utf-8 /O2 /EHsc /MT /W3 /std:c++17 /I"." /I"src" /LD /Fo"_obj\\" $srcArgs /Fe:RA3RevoEngine.dll /link /SUBSYSTEM:WINDOWS winmm.lib user32.lib synchronization.lib
if errorlevel 1 exit /b 1
cl.exe /nologo /utf-8 /O2 /EHsc /MT /W3 /std:c++17 /Fo"_obj\\" ra3revo_inject.cpp /Fe:ra3revo_inject.exe /link /SUBSYSTEM:CONSOLE
if errorlevel 1 exit /b 1
del /q *.exp *.lib 2>nul
echo [BUILD OK] RA3RevoEngine.dll ($($srcFiles.Count) modules) + ra3revo_inject.exe
"@

Set-Content -Path $batPath -Value $bat -Encoding ASCII
try {
    & cmd.exe /c "`"$batPath`""
    if ($LASTEXITCODE -ne 0) {
        throw "MSVC build failed with exit code $LASTEXITCODE"
    }
} finally {
    Remove-Item $batPath -ErrorAction SilentlyContinue
    Remove-Item $objDir -Recurse -Force -ErrorAction SilentlyContinue
}

Get-Item "$engDir\RA3RevoEngine.dll", "$engDir\ra3revo_inject.exe" | Select-Object Name, Length, LastWriteTime
