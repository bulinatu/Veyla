# Prepares the vendored chiaki-ng tree in a corresponding-source archive for a
# CMake build. The archive deliberately omits Git metadata; the top-level
# CMakeLists requires vendor/chiaki-ng/.git so it can apply the tracked patch.
#
#   powershell -File tools\source-bootstrap.ps1
#
# This creates a local repository only. It does not contact a remote, change
# the Veyla repository, or create a Veyla commit/tag.

param(
    [string]$Root = ""
)

$ErrorActionPreference = "Stop"
if ([string]::IsNullOrWhiteSpace($Root)) {
    $Root = Split-Path -Parent $PSScriptRoot
}
$chiaki = Join-Path $Root "vendor\chiaki-ng"
if (-not (Test-Path -LiteralPath $chiaki -PathType Container)) {
    throw "vendor/chiaki-ng not found under $Root"
}
$gitDir = Join-Path $chiaki ".git"
if (Test-Path -LiteralPath $gitDir) {
    Write-Host "vendor/chiaki-ng already has Git metadata; nothing to do."
    exit 0
}
$git = Get-Command git.exe -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty Source
if (-not $git) {
    throw "Git is required to bootstrap vendor/chiaki-ng."
}
& $git -C $chiaki init --quiet
if ($LASTEXITCODE -ne 0) { throw "git init failed" }
& $git -C $chiaki add -A
if ($LASTEXITCODE -ne 0) { throw "git add failed" }
& $git -C $chiaki -c user.name="Veyla Source" -c user.email="source@localhost" `
    -c commit.gpgsign=false commit --quiet -m "Veyla corresponding-source base"
if ($LASTEXITCODE -ne 0) { throw "git commit failed" }
Write-Host "vendor/chiaki-ng initialized as a local Git tree."
Write-Host "CMake will apply patches\chiaki-ng-veyla-beta20.patch at configure time."
