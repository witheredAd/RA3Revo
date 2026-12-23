$ErrorActionPreference = 'Stop'
$vcvars = 'C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat'
$engDir = '.\engine'
$batPath = Join-Path $engDir '_do_build.bat'

if (-not (Test-Path $vcvars)) {
    throw "Cannot find vcvars32.bat at $vcvars"
}

$bat = @"
@echo off
call "$vcvars" >nul
if errorlevel 1 exit /b 1
cd /d "$engDir"
cl.exe /nologo /utf-8 /O2 /EHsc /MT /W3 /std:c++17 /LD RA3RevoEngine.cpp /Fe:RA3RevoEngine.dll /link /SUBSYSTEM:WINDOWS winmm.lib user32.lib synchronization.lib
if errorlevel 1 exit /b 1
cl.exe /nologo /utf-8 /O2 /EHsc /MT /W3 /std:c++17 ra3revo_inject.cpp /Fe:ra3revo_inject.exe /link /SUBSYSTEM:CONSOLE
if errorlevel 1 exit /b 1
del /q *.obj *.exp *.lib 2>nul
echo [BUILD OK] RA3RevoEngine.dll + ra3revo_inject.exe
"@

Set-Content -Path $batPath -Value $bat -Encoding ASCII
try {
    & cmd.exe /c "`"$batPath`""
    if ($LASTEXITCODE -ne 0) {
        throw "MSVC build failed with exit code $LASTEXITCODE"
    }
} finally {
    Remove-Item $batPath -ErrorAction SilentlyContinue
}

Get-Item "$engDir\RA3RevoEngine.dll", "$engDir\ra3revo_inject.exe" | Select-Object Name, Length, LastWriteTime
