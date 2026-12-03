# Writes a local release provenance report for the Veyla Windows artifacts.
#
#   powershell -File tools\make_provenance.ps1 -Version 3.0.0-beta21
#
# The report binds the final payload binaries, setup and source archive to the
# current commit and working-tree snapshot. It records uncommitted entries
# (normally the vendored chiaki patch state) and never claims a tag exists.

param(
    [string]$Version = "",
    [string]$SourceArchive = "",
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
$package = Join-Path $dist "Veyla"
if ([string]::IsNullOrWhiteSpace($SourceArchive)) {
    $SourceArchive = Join-Path $dist "Veyla-$Version-source.zip"
} elseif (-not [System.IO.Path]::IsPathRooted($SourceArchive)) {
    $SourceArchive = Join-Path $root $SourceArchive
}
if ([string]::IsNullOrWhiteSpace($Out)) {
    $Out = Join-Path $dist "Veyla-$Version-provenance.json"
} elseif (-not [System.IO.Path]::IsPathRooted($Out)) {
    $Out = Join-Path $root $Out
}

function Get-Hash([string]$path) {
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) { return $null }
    return (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
}

function Get-Version([string]$exe, [string[]]$arguments) {
    if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) { return $null }
    try {
        return ((& $exe @arguments 2>$null | Select-Object -First 1) -join "").Trim()
    } catch {
        return $null
    }
}

$sourceHash = Get-Hash $SourceArchive
$sourceSidecar = "$SourceArchive.sha256"
$sourceSidecarHash = $null
if (Test-Path -LiteralPath $sourceSidecar -PathType Leaf) {
    $line = (Get-Content -LiteralPath $sourceSidecar -Raw).Trim()
    if ($line -match '^([0-9a-fA-F]{64})') {
        $sourceSidecarHash = $Matches[1].ToLowerInvariant()
    }
}
if (-not $sourceHash) {
    throw "Source archive is missing: $SourceArchive"
}
if (-not $sourceSidecarHash) {
    throw "Source archive SHA-256 sidecar is missing or malformed: $sourceSidecar"
}
if ($sourceHash -ne $sourceSidecarHash) {
    throw "Source archive hash does not match its sidecar."
}
$sourceSize = $null
if (Test-Path -LiteralPath $SourceArchive -PathType Leaf) {
    $sourceSize = (Get-Item -LiteralPath $SourceArchive).Length
}

$binaries = [ordered]@{}
foreach ($name in @("veyla.exe", "veyla-engine.exe", "veyla-ai-worker.exe")) {
    $binaries[$name] = Get-Hash (Join-Path $package $name)
}
$setup = Join-Path $dist "Veyla-$Version-setup.exe"
$signature = "$setup.sig"
$setupHash = Get-Hash $setup
$signatureHash = Get-Hash $signature
$componentsPath = Join-Path $dist "Veyla-Components-$Version.json"
$componentsSignature = "$componentsPath.sig"
$componentsHash = Get-Hash $componentsPath
$componentsSignatureHash = Get-Hash $componentsSignature
$componentsSize = if (Test-Path -LiteralPath $componentsPath) {
    (Get-Item -LiteralPath $componentsPath).Length
} else { $null }
$signatureVersion = $null
$signatureSetupHash = $null
if (Test-Path -LiteralPath $signature -PathType Leaf) {
    $lines = Get-Content -LiteralPath $signature -TotalCount 4
    foreach ($line in $lines) {
        if ($line -match '^version=(.+)$') { $signatureVersion = $Matches[1] }
        if ($line -match '^sha256=(.+)$') { $signatureSetupHash = $Matches[1] }
    }
}
if (-not $setupHash) { throw "Setup executable is missing: $setup" }
if ($signatureVersion -ne $Version) {
    throw "Detached signature version '$signatureVersion' does not match '$Version'."
}
if (-not $signatureSetupHash -or
    $signatureSetupHash.ToLowerInvariant() -ne $setupHash.ToLowerInvariant()) {
    throw "Detached signature does not cover the current setup hash."
}

$gitHead = (& git -C $root rev-parse HEAD 2>$null).Trim()
$dirtyEntries = @(& git -C $root status --porcelain 2>$null)
$gitDirty = $dirtyEntries.Count -gt 0
$chiakiBase = (& git -C (Join-Path $root "vendor\chiaki-ng") rev-parse HEAD 2>$null).Trim()
$patchPath = Join-Path $root "patches\chiaki-ng-veyla-beta20.patch"
$patchHash = Get-Hash $patchPath

$cmakeVersion = $null
$cmakeExe = Get-Command cmake.exe -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty Source
if (-not $cmakeExe -and (Test-Path "C:\Program Files\CMake\bin\cmake.exe")) {
    $cmakeExe = "C:\Program Files\CMake\bin\cmake.exe"
}
if ($cmakeExe) {
    try {
        $cmakeVersion = ((& $cmakeExe --version 2>$null | Select-Object -First 1) -join "").Trim()
    } catch { }
}
$rustcVersion = Get-Version (Join-Path $env:USERPROFILE ".cargo\bin\rustc.exe") @("--version")
$cargoVersion = Get-Version (Join-Path $env:USERPROFILE ".cargo\bin\cargo.exe") @("--version")
$msvcVersion = $null
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
if (Test-Path -LiteralPath $vswhere -PathType Leaf) {
    try {
        $vs = (& $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null).Trim()
        if ($vs) {
            $cl = Get-ChildItem (Join-Path $vs "VC\Tools\MSVC") -Directory -ErrorAction SilentlyContinue |
                Sort-Object Name -Descending | Select-Object -First 1 |
                ForEach-Object { Join-Path $_.FullName "bin\Hostx64\x64\cl.exe" }
            if (Test-Path -LiteralPath $cl -PathType Leaf) {
                $msvcVersion = (Get-Item -LiteralPath $cl).VersionInfo.FileVersion
            }
        }
    } catch { }
}
$windowsSdk = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\Include" -Directory -ErrorAction SilentlyContinue |
    Sort-Object Name -Descending | Select-Object -First 1 -ExpandProperty Name

$auth = [ordered]@{}
foreach ($relative in @("Veyla\veyla.exe", "Veyla\veyla-engine.exe",
                        "Veyla\veyla-ai-worker.exe", "Veyla-$Version-setup.exe")) {
    $path = Join-Path $dist $relative
    if (Test-Path -LiteralPath $path -PathType Leaf) {
        $sig = Get-AuthenticodeSignature -LiteralPath $path
        $signerSubject = $null
        if ($sig.SignerCertificate) {
            $signerSubject = $sig.SignerCertificate.Subject
        }
        $auth[$relative.Replace('\', '/')] = [ordered]@{
            status = $sig.Status.ToString()
            signer_subject = $signerSubject
        }
    }
}

$report = [ordered]@{
    product = "Veyla"
    version = $Version
    generated_utc = [DateTime]::UtcNow.ToString("o")
    platform = "Windows x64"
    build_configuration = "Release"
    git_head = $gitHead
    git_dirty = $gitDirty
    working_tree_entries = $dirtyEntries.Count
    note = "Source snapshot is based on commit $gitHead with $($dirtyEntries.Count) uncommitted working-tree entries (normally the vendored chiaki patch state). No tag or push was created; the source archive includes those entries."
    chiaki = [ordered]@{
        base = $chiakiBase
        patch = "patches/chiaki-ng-veyla-beta20.patch"
        patch_sha256 = $patchHash
    }
    source_archive = [ordered]@{
        file = "Veyla-$Version-source.zip"
        sha256 = $sourceHash
        sidecar_sha256 = $sourceSidecarHash
        size = $sourceSize
    }
    binaries = $binaries
    setup = [ordered]@{
        file = "Veyla-$Version-setup.exe"
        sha256 = $setupHash
        signature_file = "Veyla-$Version-setup.exe.sig"
        signature_sha256 = $signatureHash
        signature_version = $signatureVersion
        signature_setup_sha256 = $signatureSetupHash
    }
    components = [ordered]@{
        file = "Veyla-Components-$Version.json"
        size = $componentsSize
        sha256 = $componentsHash
        signature_file = "Veyla-Components-$Version.json.sig"
        signature_sha256 = $componentsSignatureHash
    }
    distribution = [ordered]@{
        offline_full = Get-Hash (Join-Path $dist "Veyla-$Version-Offline-Full.zip")
        online_installer = Get-Hash (Join-Path $dist "Veyla-$Version-Online-Installer.zip")
        release_manifest = Get-Hash (Join-Path $dist "Veyla-Release-Manifest.json")
        release_manifest_signature = Get-Hash (Join-Path $dist "Veyla-Release-Manifest.json.sig")
    }
    authenticode = $auth
    tools = [ordered]@{
        cmake = $cmakeVersion
        msvc = $msvcVersion
        windows_sdk = $windowsSdk
        rustc = $rustcVersion
        cargo = $cargoVersion
    }
    commands = @(
        "cmake -S . -B build-perf -DCMAKE_BUILD_TYPE=Release",
        "cmake --build build-perf --config Release --target veyla-engine veyla-ai-worker --parallel 8",
        "powershell -File tools\build_ui.ps1",
        "powershell -File tools\build_setup.ps1",
        "powershell -File tools\package_release.ps1 -NoZip",
        "powershell -File tools\build_installer.ps1 -Version $Version -SigningKey <release-key.b64>",
        "powershell -File tools\make_source_package.ps1 -Version $Version",
        "powershell -File tools\make_distribution_packages.ps1 -Version $Version -SigningKey <release-key.b64>",
        "powershell -File tools\make_provenance.ps1 -Version $Version",
        "powershell -File tools\make_checksums.ps1 -Version $Version"
    )
}

$json = $report | ConvertTo-Json -Depth 8
[System.IO.File]::WriteAllText($Out, $json + "`n", [System.Text.UTF8Encoding]::new($false))

$markdownPath = [System.IO.Path]::ChangeExtension($Out, ".md")
$md = @"
Veyla $Version - build provenance
=================================

Generated (UTC): $($report.generated_utc)
Platform: Windows x64, Release

Source snapshot
---------------
Git HEAD: $gitHead
Working tree dirty: $gitDirty ($($dirtyEntries.Count) entries)
chiaki-ng base: $chiakiBase
chiaki-ng patch: patches/chiaki-ng-veyla-beta20.patch
patch SHA-256: $patchHash
Source archive: Veyla-$Version-source.zip
source archive SHA-256: $sourceHash

This snapshot is based on commit $gitHead. The working tree has
$($dirtyEntries.Count) uncommitted entries (normally the vendored chiaki patch
state); the source archive includes them. A clean tag and clean rebuild remain
required for a fully reproducible published release.

Binaries
--------
veyla.exe: $($binaries['veyla.exe'])
veyla-engine.exe: $($binaries['veyla-engine.exe'])
veyla-ai-worker.exe: $($binaries['veyla-ai-worker.exe'])
setup: $setupHash
setup signature: $signatureHash
signature version: $signatureVersion
signature setup hash: $signatureSetupHash
component manifest: $componentsHash
component manifest signature: $componentsSignatureHash
offline full ZIP: $($report.distribution.offline_full)
online installer ZIP: $($report.distribution.online_installer)
release manifest: $($report.distribution.release_manifest)

Authenticode
------------
$((($auth.GetEnumerator() | ForEach-Object { "$($_.Key): $($_.Value.status)" }) -join "`n"))

Tools
-----
CMake: $cmakeVersion
MSVC: $msvcVersion
Windows SDK: $windowsSdk
rustc: $rustcVersion
cargo: $cargoVersion
"@
[System.IO.File]::WriteAllText($markdownPath, $md + "`n", [System.Text.UTF8Encoding]::new($false))

Write-Host "Provenance: $Out"
Write-Host "Report:     $markdownPath"
Write-Host "Source:     $sourceHash"
Write-Host "Setup:      $setupHash"
Write-Host "Dirty:      $gitDirty ($($dirtyEntries.Count) entries)"
