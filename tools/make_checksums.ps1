# Writes the SHA-256 checksum manifest for the exact set of Veyla release
# assets uploaded by tools\publish_release.ps1.
#
#   powershell -File tools\make_checksums.ps1 -Version 3.0.0-beta22
#
# The optional standalone ZIP and the release-notes source file are excluded:
# neither is a published release asset.

param(
    [string]$Version = "",
    [string]$Out = ""
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot

if ([string]::IsNullOrWhiteSpace($Version)) {
    $cmake = Get-Content -LiteralPath (Join-Path $root "CMakeLists.txt") -Raw
    if ($cmake -match 'set\(BRP_APP_VERSION_STRING\s+"([^"]+)"\)') {
        $Version = $Matches[1]
    } else {
        throw "Cannot determine the Veyla version."
    }
}

$dist = Join-Path $root "dist"
if ([string]::IsNullOrWhiteSpace($Out)) {
    $Out = Join-Path $dist "Veyla-$Version-SHA256SUMS.txt"
} elseif (-not [System.IO.Path]::IsPathRooted($Out)) {
    $Out = Join-Path $root $Out
}

$assets = @(
    "Veyla-$Version-setup.exe",
    "Veyla-$Version-setup.exe.sig",
    "Veyla-$Version-source.zip",
    "Veyla-$Version-source.zip.sha256",
    "Veyla-Components-$Version.json",
    "Veyla-Components-$Version.json.sig",
    "Veyla-Components-$Version.json.sha256",
    "Veyla-Release-Manifest.json",
    "Veyla-Release-Manifest.json.sig",
    "Veyla-$Version-Offline-Full.zip",
    "Veyla-$Version-Online-Installer.zip",
    "VEYRA-PARITY-MATRIX.md",
    "Veyla-$Version-provenance.json",
    "Veyla-$Version-provenance.md"
)
$entries = New-Object System.Collections.Generic.List[string]
foreach ($name in $assets) {
    $path = Join-Path $dist $name
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
        throw "Release asset is missing: $path"
    }
    $hash = (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
    $entries.Add("$hash  $name")
}

$componentZips = @(Get-ChildItem -LiteralPath (Join-Path $dist "components") -File `
    -Filter "Veyla-$Version-component-*.zip" -ErrorAction SilentlyContinue |
    Sort-Object Name)
if ($componentZips.Count -eq 0) {
    throw "No component ZIPs found for $Version. Run tools\make_component_manifest.ps1 first."
}
foreach ($zip in $componentZips) {
    $hash = (Get-FileHash -LiteralPath $zip.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
    $entries.Add("$hash  components/$($zip.Name)")
}

$lines = $entries | Sort-Object
[System.IO.File]::WriteAllText($Out, (($lines -join "`n") + "`n"),
    [System.Text.UTF8Encoding]::new($false))
Write-Host "Checksums:  $Out"
Write-Host "Assets:     $($lines.Count) ($($componentZips.Count) component ZIPs)"
