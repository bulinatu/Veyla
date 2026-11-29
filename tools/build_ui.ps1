# Builds the GPUI shell. GPUI's build script compiles its HLSL shaders with
# fxc.exe, which lives in the Windows SDK and is not on PATH by default.
$ErrorActionPreference = "Stop"
$sdk = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\bin" -Directory -ErrorAction SilentlyContinue |
    Where-Object { Test-Path (Join-Path $_.FullName "x64\fxc.exe") } |
    Sort-Object Name -Descending | Select-Object -First 1
if (-not $sdk) { throw "Windows SDK fxc.exe not found under Windows Kits\10\bin" }
$env:PATH = (Join-Path $sdk.FullName "x64") + ";" + $env:PATH

$cargo = Join-Path $env:USERPROFILE ".cargo\bin\cargo.exe"
if (-not (Test-Path -LiteralPath $cargo -PathType Leaf)) {
    throw "cargo.exe not found: $cargo"
}

Push-Location (Join-Path $PSScriptRoot "..\ui")
$cargoExit = 1
try {
    # Windows PowerShell 5.1 turns native stderr into ErrorRecord objects.
    # Cargo writes progress to stderr, so "Stop" would abort a successful
    # build at the first progress line. Keep the output visible and rely on
    # the real process exit code below.
    $ErrorActionPreference = "Continue"
    & $cargo build --release @args
    $cargoExit = $LASTEXITCODE
    if ($null -eq $cargoExit) { $cargoExit = 1 }
} finally {
    $ErrorActionPreference = "Stop"
    Pop-Location
}

if ($cargoExit -ne 0) { exit $cargoExit }
