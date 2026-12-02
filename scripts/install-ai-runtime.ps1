# Installs the optional, user-supplied AI runtimes into Veyla's worker layout.
#
# The NeuralScreen NR worker/DLL and the DLSSG-SM86 proxy are not redistributed
# by Veyla. This script only copies files the user already has. It validates the
# required layout, preserves existing files, and writes the same marker the
# engine's automatic importer uses.
#
# Usage:
#   .\scripts\install-ai-runtime.ps1 -Source "C:\Downloads\NeuralScreen\native"
#   .\scripts\install-ai-runtime.ps1 -Source "C:\Downloads\runtime.zip" -AppDir "$env:LOCALAPPDATA\Programs\Veyla"
#   .\scripts\install-ai-runtime.ps1 -Source ... -AppDir ".\build-perf\Release"
#
# You can also drop the extracted native folder into
#   %APPDATA%\BetterRemotePlayNext\runtime-import
# and restart Veyla; the engine performs the same merge automatically.

param(
    [Parameter(Mandatory = $true)][string]$Source,
    [string]$AppDir = "",
    [switch]$Force
)

$ErrorActionPreference = "Stop"

function Resolve-SourceRoot([string]$path) {
    $item = Get-Item -LiteralPath $path
    if ($item.PSIsContainer) { return $item.FullName }
    $temp = Join-Path ([System.IO.Path]::GetTempPath()) ("veyla-ai-runtime-" + [guid]::NewGuid().ToString("N"))
    New-Item -ItemType Directory -Force -Path $temp | Out-Null
    Expand-Archive -LiteralPath $item.FullName -DestinationPath $temp -Force
    return $temp
}

$root = Resolve-SourceRoot $Source
$native = $root
foreach ($candidate in @(
    (Join-Path $root "native"),
    (Join-Path $root "nr\native"),
    (Join-Path $root "Veyla\nr\native")
)) {
    if (Test-Path (Join-Path $candidate "nvngx.dll") -PathType Leaf) {
        $native = $candidate
        break
    }
}

$hasNr = (Test-Path (Join-Path $native "nvngx.dll") -PathType Leaf) -and
         (Test-Path (Join-Path $native "nvngx_dlssnr.dll") -PathType Leaf)
$hasProxy = (Test-Path (Join-Path $native "fg\winmm.dll") -PathType Leaf) -and
            (Test-Path (Join-Path $native "fg\dlssg_sm86\runtime\nvngx_dlssg.dll") -PathType Leaf) -and
            (Test-Path (Join-Path $native "fg\dlssg_sm86\backend\sm86_backend.dll") -PathType Leaf)
if (-not $hasNr -and -not $hasProxy) {
    throw "Source contains neither a complete NeuralScreen runtime nor the DLSSG-SM86 proxy."
}

function Copy-Missing([string]$from, [string]$to) {
    if ((Test-Path -LiteralPath $to) -and -not $Force) { return }
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $to) | Out-Null
    Copy-Item -LiteralPath $from -Destination $to -Force
}

function Copy-Tree([string]$from, [string]$to) {
    if (-not (Test-Path -LiteralPath $from)) { return }
    Get-ChildItem -LiteralPath $from -Recurse -File | ForEach-Object {
        $relative = $_.FullName.Substring($from.Length).TrimStart('\', '/')
        if ($_.Name -like '*.bak' -or $_.Name -like '*.log') { return }
        if ($_.DirectoryName -match '\\logs$') { return }
        Copy-Missing $_.FullName (Join-Path $to $relative)
    }
}

$targets = New-Object System.Collections.Generic.List[string]
if (-not [string]::IsNullOrWhiteSpace($AppDir)) {
    $targets.Add((Join-Path ([System.IO.Path]::GetFullPath($AppDir)) "nr\native"))
} else {
    $targets.Add((Join-Path ([Environment]::GetFolderPath("ApplicationData")) "BetterRemotePlayNext\runtime-import"))
    $targets.Add((Join-Path $PSScriptRoot "..\third_party\neuralscreen\native"))
}
if (-not [string]::IsNullOrWhiteSpace($env:VEYLA_INSTALL_DIR)) {
    $targets.Add((Join-Path $env:VEYLA_INSTALL_DIR "nr\native"))
}

foreach ($target in $targets) {
    $target = [System.IO.Path]::GetFullPath($target)
    New-Item -ItemType Directory -Force -Path $target | Out-Null
    if ($hasNr) {
        foreach ($name in @("nvngx.dll", "nvngx_dlssnr.dll", "nvngx.dll_ns-forwarder.dll",
                            "Spout.dll", "SpoutDX.dll", "neuralscreen.ico")) {
            $from = Join-Path $native $name
            if (Test-Path $from -PathType Leaf) {
                Copy-Missing $from (Join-Path $target $name)
            }
        }
        Copy-Tree (Join-Path $native "libraries") (Join-Path $target "libraries")
    }
    if ($hasProxy) {
        Copy-Tree (Join-Path $native "fg") (Join-Path $target "fg")
        $proxy = Join-Path $target "fg\winmm.dll"
        $copy = Join-Path $target "fg\veyla_fg_proxy.dll"
        if ((Test-Path $proxy -PathType Leaf) -and
            ((-not (Test-Path $copy -PathType Leaf)) -or $Force)) {
            Copy-Item -LiteralPath $proxy -Destination $copy -Force
        }
    }
    @(
        "VEYLA-AI-RUNTIME 1"
        "source=$native"
        "proxy=$([int]$hasProxy)"
        "neural_rendering=$([int]$hasNr)"
        "installed=true"
    ) | Set-Content -LiteralPath (Join-Path $target "veyla-runtime.txt") -Encoding UTF8
    Write-Host "AI runtime installed to $target"
}

if ($hasProxy) {
    $ini = Join-Path $native "fg\dlssg_sm86.ini"
    if (Test-Path $ini -PathType Leaf) {
        $max = Select-String -LiteralPath $ini -Pattern '^\s*MaxGeneratedFrames\s*=\s*(\d+)' |
            Select-Object -First 1
        if ($max) {
            Write-Host "Proxy generated-frame ceiling: $($max.Matches[0].Groups[1].Value) (5 = up to 6x)"
        }
    }
}
Write-Host "Restart Veyla. The engine discovers the runtime from nr\native; no path editing is required."
