# Builds the unified Veyla setup executable for a release.
#
#   powershell -File tools\build_setup.ps1
#
# Uses the same neutral path remapping as the launcher build so panic locations
# do not embed the builder's home directory or Cargo registry paths.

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
$remap = "--remap-path-prefix=$($env:USERPROFILE)=veyla"
if ([string]::IsNullOrWhiteSpace($env:RUSTFLAGS)) {
    $env:RUSTFLAGS = $remap
} elseif ($env:RUSTFLAGS -notmatch 'remap-path-prefix') {
    $env:RUSTFLAGS = "$($env:RUSTFLAGS) $remap"
}

Push-Location (Join-Path $PSScriptRoot "..\installer")
$cargoExit = 1
try {
    $ErrorActionPreference = "Continue"
    & $cargo build --release
    $cargoExit = $LASTEXITCODE
    if ($null -eq $cargoExit) { $cargoExit = 1 }
} finally {
    $ErrorActionPreference = "Stop"
    Pop-Location
}
if ($cargoExit -ne 0) { exit $cargoExit }
