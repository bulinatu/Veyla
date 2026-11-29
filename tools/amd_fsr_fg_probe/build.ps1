param(
    [switch]$Clean
)

$ErrorActionPreference = "Stop"

# The machine PATH contains a quoted directory which makes the Visual Studio
# developer-command scripts fail to parse. Strip stray quotes before invoking
# vcvars64.bat.
$env:PATH = (($env:PATH -split ';') | Where-Object { $_ } |
             ForEach-Object { $_.Trim('"') }) -join ';'

$repoRoot = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$buildDir = Join-Path $env:TEMP "opencode\fsr_fg_probe_build"
$vcvars = "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"

if ($Clean) {
    Remove-Item -Recurse -Force $buildDir -ErrorAction SilentlyContinue
}
New-Item -ItemType Directory -Force -Path $buildDir | Out-Null

if (-not (Test-Path $vcvars)) {
    throw "vcvars64.bat not found at $vcvars"
}

$apiInclude = Join-Path $repoRoot "third_party\amd-fsr\api\include"
$fgInclude = Join-Path $repoRoot "third_party\amd-fsr\framegeneration\include"
$source = Join-Path $PSScriptRoot "main.cpp"

$bat = Join-Path $buildDir "build.bat"
@"
@echo off
call "$vcvars" >nul
cd /d "$buildDir"
cl /nologo /std:c++17 /EHsc /O2 /MD /W4 /D_CRT_SECURE_NO_WARNINGS ^
  /I"$apiInclude" /I"$fgInclude" ^
  "$source" /Fe:fsr_fg_probe.exe ^
  /link d3d12.lib dxgi.lib user32.lib
"@ | Set-Content -Encoding ASCII $bat

& cmd.exe /c "`"$bat`""
if ($LASTEXITCODE -ne 0) {
    throw "build failed with exit code $LASTEXITCODE"
}

$exe = Join-Path $buildDir "fsr_fg_probe.exe"
Write-Host "Built: $exe"
