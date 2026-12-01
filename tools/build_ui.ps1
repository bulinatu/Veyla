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

# Release hygiene: panic locations otherwise embed the builder's home path and
# Cargo registry path. Remap them to a neutral root before compiling; this does
# not change behavior or symbols, only the readable path prefix.
$remap = "--remap-path-prefix=$($env:USERPROFILE)=veyla"
if ([string]::IsNullOrWhiteSpace($env:RUSTFLAGS)) {
    $env:RUSTFLAGS = $remap
} elseif ($env:RUSTFLAGS -notmatch 'remap-path-prefix') {
    $env:RUSTFLAGS = "$($env:RUSTFLAGS) $remap"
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
