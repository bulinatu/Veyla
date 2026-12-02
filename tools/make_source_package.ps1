# Builds a local corresponding-source archive for the Veyla release.
#
#   powershell -File tools\make_source_package.ps1 `
#       -Version 3.0.0-beta21 `
#       -Out dist\Veyla-3.0.0-beta21-source.zip
#
# The archive is never uploaded by this script. It contains the project source
# snapshot, the pinned chiaki-ng base and its Veyla patch, the chiaki-ng
# third-party sources used by the Windows build, build scripts and notices.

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
if ([string]::IsNullOrWhiteSpace($Out)) {
    $Out = Join-Path $root "dist\Veyla-$Version-source.zip"
} elseif (-not [System.IO.Path]::IsPathRooted($Out)) {
    $Out = Join-Path $root $Out
}

$head = (& git -C $root rev-parse HEAD 2>$null).Trim()
$dirtyEntries = @(& git -C $root status --porcelain 2>$null)
$dirty = $dirtyEntries.Count -gt 0
$chiakiBase = (& git -C (Join-Path $root "vendor\chiaki-ng") rev-parse HEAD 2>$null).Trim()
$patchRel = "patches\chiaki-ng-veyla-beta20.patch"
$patchPath = Join-Path $root $patchRel
if (-not (Test-Path -LiteralPath $patchPath -PathType Leaf)) {
    throw "chiaki-ng patch not found: $patchPath"
}
$patchHash = (Get-FileHash -LiteralPath $patchPath -Algorithm SHA256).Hash
if ([string]::IsNullOrWhiteSpace($chiakiBase)) {
    throw "vendor/chiaki-ng is not a checked-out submodule."
}

$work = Join-Path ([System.IO.Path]::GetTempPath()) ("veyla-source-" + [guid]::NewGuid().ToString("N"))
$sourceRoot = Join-Path $work "Veyla-$Version-source"
New-Item -ItemType Directory -Path $sourceRoot -Force | Out-Null

function Copy-Source([string]$relative) {
    $source = Join-Path $root $relative
    if (-not (Test-Path -LiteralPath $source)) { return }
    $destination = Join-Path $sourceRoot $relative
    if (Test-Path -LiteralPath $source -PathType Leaf) {
        New-Item -ItemType Directory -Path (Split-Path -Parent $destination) -Force | Out-Null
        Copy-Item -LiteralPath $source -Destination $destination -Force
        return
    }
    New-Item -ItemType Directory -Path $destination -Force | Out-Null
    $arguments = @(
        $source, $destination, "/E", "/NFL", "/NDL", "/NJH", "/NJS", "/NP",
        "/XD", "target", "build", "build-perf", "build-staging", "dist", ".git",
        ".vs", ".vscode", "__pycache__", "node_modules", "attic", "Users",
        "/XF", "*.pdb", "*.lib", "*.exp", "*.exe", "*.dll", "*.log", "*.tmp",
        "*.bak", "*.user", "*.suo", "*.zip", "*.7z", "*.rar", "*.mp4", "*.bmp",
        "*.pfx", "*.pem", "*.key", "private-key*", "release-key*"
    )
    & robocopy @arguments | Out-Null
    if ($LASTEXITCODE -ge 8) {
        throw "robocopy failed for $relative (exit $LASTEXITCODE)."
    }
}

try {
    foreach ($relative in @(
        "CMakeLists.txt", "README.md", ".gitattributes", ".gitmodules",
        "assets", "docs", "fonts", "generated", "installer", "patches",
        "scripts", "src", "third_party", "tools", "ui"
    )) {
        Copy-Source $relative
    }

    # Remove build products, caches, local settings and binary SDK payloads.
    $excludedDirectories = @(
        "ui\target", "installer\target", "third_party\ffmpeg",
        "third_party\neuralscreen", "third_party\nvidia-vfx",
        "third_party\nvidia-ngx\runtime", "third_party\amd-fsr\signedbin",
        "third_party\agility-sdk\x64", "tools\lsfg_probe\out"
    )
    foreach ($relative in $excludedDirectories) {
        $path = Join-Path $sourceRoot $relative
        if (Test-Path -LiteralPath $path) {
            Remove-Item -LiteralPath $path -Recurse -Force
        }
    }
    Get-ChildItem -LiteralPath $sourceRoot -Recurse -Force -Directory |
        Where-Object {
            $_.Name -in @(".git", ".vs", ".vscode", "__pycache__", "node_modules", "target", "dist", "build")
        } |
        Sort-Object FullName -Descending |
        Remove-Item -Recurse -Force -ErrorAction SilentlyContinue
    Get-ChildItem -LiteralPath $sourceRoot -Recurse -Force -File |
        Where-Object {
            $_.Name -in @("session.json", "next-settings.json", "ui.log", "next.log") -or
            $_.Name -match '(?i)private[._-]?key|release-key|\.pfx$|\.pem$|\.key$|\.pdb$|\.lib$|\.exp$|\.obj$|\.o$|\.ilk$|\.idb$|\.pch$|\.res$|\.bmp$|\.rar$|\.7z$|\.mp4$|\.log$|\.tmp$|\.bak$'
        } |
        Remove-Item -Force -ErrorAction SilentlyContinue

    # Include the exact chiaki-ng source tree, without submodule Git metadata.
    $chiakiDest = Join-Path $sourceRoot "vendor\chiaki-ng"
    New-Item -ItemType Directory -Path (Split-Path -Parent $chiakiDest) -Force | Out-Null
    Copy-Item -LiteralPath (Join-Path $root "vendor\chiaki-ng") -Destination $chiakiDest -Recurse -Force
    Get-ChildItem -LiteralPath $chiakiDest -Recurse -Force -Directory |
        Where-Object { $_.Name -eq ".git" } |
        Sort-Object FullName -Descending |
        Remove-Item -Recurse -Force -ErrorAction SilentlyContinue
    Get-ChildItem -LiteralPath $chiakiDest -Recurse -Force -File |
        Where-Object { $_.Name -eq ".git" } |
        Remove-Item -Force -ErrorAction SilentlyContinue

    # Include the generated notices that ship with the binary package, so the
    # source archive has the same FFmpeg/AMD/NVIDIA/font/source-offer texts.
    $packageLicenses = Join-Path $root "dist\Veyla\licenses"
    if (Test-Path -LiteralPath $packageLicenses -PathType Container) {
        Copy-Item -LiteralPath $packageLicenses -Destination (Join-Path $sourceRoot "licenses") -Recurse -Force
    }

    $sourceOffer = @"
Veyla $Version - corresponding source

This archive is the source snapshot used to build the Veyla $Version binaries.
It is a local release-compliance artifact and has not been published by this
script. The archive file is Veyla-$Version-source.zip; its SHA-256 sidecar must
be published next to it.

- Veyla working-tree snapshot: git HEAD $head (dirty=$dirty).
- chiaki-ng base: $chiakiBase (upstream).
- Veyla chiaki patch: $patchRel (SHA256 $patchHash). The patch is included;
  run tools\source-bootstrap.ps1 once to create a local Git tree for
  vendor/chiaki-ng, then CMake applies the tracked patch.
- The initialized chiaki-ng submodules nanopb, jerasure and gf-complete are
  included. Optional gui/console submodules are not needed by the Windows
  engine build.
- Build instructions, SDK pins and third-party notices are in
  docs/build-reproducibility.md, docs/dependency-manifest.md and licenses/.
- FFmpeg is dynamically linked and is not redistributed in source form here.
  Its exact LGPL shared source/build location is in
  docs/build-reproducibility.md and licenses/FFmpeg-SOURCE.txt.
- CMake fetches mbedTLS 2.28.10 from GitHub at configure time unless a
  populated FetchContent cache is supplied.
- No pairing data, session.json, next-settings.json, private signing key,
  PFX/PEM file, build output or local log is included.

The binary package remains conditional until this archive (or a compliant
written offer) is published with the binaries. See licenses/SOURCE-OFFER.txt
in the binary package.
"@
    [System.IO.File]::WriteAllText(
        (Join-Path $sourceRoot "SOURCE-OFFER.txt"),
        $sourceOffer + "`n",
        [System.Text.UTF8Encoding]::new($false))

    $readme = @"
Veyla $Version corresponding source
===================================

This is a source snapshot for the Veyla $Version binaries. It is intended for
AGPL compliance and reproducible Windows builds, not as a supported end-user
download.

Quick build
-----------
1. Install Visual Studio 2022 (Desktop C++), CMake 3.25+, Rust stable, Python 3,
   and the Windows SDK.
2. Provision the FFmpeg 9.1 LGPL shared SDK as documented in
   docs/build-reproducibility.md. The FFmpeg SDK itself is not included. The
   NVIDIA NGX headers needed for compilation are included; NVIDIA runtime DLLs
   are not.
3. Initialize the vendored chiaki tree so the top-level CMake can apply the
   tracked patch:
       powershell -File tools\source-bootstrap.ps1
   The archive intentionally omits Git metadata. This creates a local repo only;
   CMake applies patches\chiaki-ng-veyla-beta20.patch at configure time.
   (If you already applied the patch manually after initializing the tree, CMake
   detects it and skips the duplicate apply.)
4. Configure and build:
       cmake -S . -B build -DCMAKE_BUILD_TYPE=Release ``
         -DFFMPEG_ROOT=C:\path\to\ffmpeg ``
         -DNGX_SDK_INC=C:\path\to\DLSS\include
       cmake --build build --config Release --parallel
       powershell -File tools\build_ui.ps1
       powershell -File tools\build_setup.ps1
   CMake fetches mbedTLS 2.28.10 from GitHub at configure time unless a
   populated FetchContent cache is supplied.
5. Follow tools/package_release.ps1 and tools/build_installer.ps1 for the
   payload and signed setup. Release signing requires the private update key
   and a legitimate Authenticode certificate; neither is in this archive.

Licensing
---------
See docs/dependency-manifest.md for the complete component/license table and
licenses/ for the full FFmpeg/AMD/NVIDIA/Microsoft/font/source-offer texts.
chiaki-ng is AGPL-3.0-only-OpenSSL. Do not remove the source offer or
attribution when redistributing binaries.
"@
    [System.IO.File]::WriteAllText(
        (Join-Path $sourceRoot "SOURCE-README.md"),
        $readme + "`n",
        [System.Text.UTF8Encoding]::new($false))

    $buildInfo = [ordered]@{
        product = "Veyla"
        version = $Version
        git_head = $head
        git_dirty = $dirty
        chiaki_base = $chiakiBase
        chiaki_patch = $patchRel.Replace('\', '/')
        chiaki_patch_sha256 = $patchHash
        created_utc = [DateTime]::UtcNow.ToString("o")
    } | ConvertTo-Json
    [System.IO.File]::WriteAllText(
        (Join-Path $sourceRoot "build-info.json"),
        $buildInfo + "`n",
        [System.Text.UTF8Encoding]::new($false))

    # Fail closed if a secret or a build artifact slipped through.
    $forbidden = Get-ChildItem -LiteralPath $sourceRoot -Recurse -File -Force |
        Where-Object {
            $_.Name -match '(?i)private[._-]?key|release-key|\.pfx$|\.pem$|\.key$' -or
            $_.Name -in @("session.json", "next-settings.json")
        }
    if ($forbidden) {
        throw ("Source package contains forbidden files: " +
               (($forbidden | ForEach-Object { $_.FullName }) -join ", "))
    }
    $keyMarkers = Get-ChildItem -LiteralPath $sourceRoot -Recurse -File -Force |
        Where-Object { $_.Length -lt 2MB } |
        ForEach-Object {
            Select-String -LiteralPath $_.FullName `
                -Pattern 'BEGIN (RSA |EC |OPENSSH |)PRIVATE KEY' `
                -ErrorAction SilentlyContinue
        }
    if ($keyMarkers) {
        throw "Source package contains a private-key marker."
    }

    $manifestLines = New-Object System.Collections.Generic.List[string]
    $files = Get-ChildItem -LiteralPath $sourceRoot -Recurse -File -Force |
        Where-Object { $_.Name -ne "SOURCE-MANIFEST.sha256" } |
        Sort-Object FullName
    foreach ($file in $files) {
        $relative = $file.FullName.Substring($sourceRoot.Length).TrimStart('\', '/').Replace('\', '/')
        $hash = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
        $manifestLines.Add("$hash  $relative")
    }
    $manifestText = ($manifestLines -join "`n") + "`n"
    [System.IO.File]::WriteAllText(
        (Join-Path $sourceRoot "SOURCE-MANIFEST.sha256"),
        $manifestText,
        [System.Text.UTF8Encoding]::new($false))

    if (Test-Path -LiteralPath $Out) { Remove-Item -LiteralPath $Out -Force }
    New-Item -ItemType Directory -Path (Split-Path -Parent $Out) -Force | Out-Null
    Add-Type -AssemblyName System.IO.Compression
    Add-Type -AssemblyName System.IO.Compression.FileSystem
    $zipFiles = Get-ChildItem -LiteralPath $sourceRoot -Recurse -File -Force | Sort-Object FullName
    $zipStream = [System.IO.File]::Create($Out)
    $archive = New-Object System.IO.Compression.ZipArchive(
        $zipStream, [System.IO.Compression.ZipArchiveMode]::Create, $false)
    try {
        foreach ($file in $zipFiles) {
            $relative = $file.FullName.Substring($sourceRoot.Length).TrimStart('\', '/').Replace('\', '/')
            $entry = $archive.CreateEntry(
                $relative, [System.IO.Compression.CompressionLevel]::Optimal)
            $entryStream = $entry.Open()
            $fileStream = [System.IO.File]::OpenRead($file.FullName)
            try {
                $fileStream.CopyTo($entryStream)
            } finally {
                $fileStream.Dispose()
                $entryStream.Dispose()
            }
        }
    } finally {
        $archive.Dispose()
        $zipStream.Dispose()
    }
    $archiveHash = (Get-FileHash -LiteralPath $Out -Algorithm SHA256).Hash.ToLowerInvariant()
    [System.IO.File]::WriteAllText(
        "$Out.sha256",
        "$archiveHash  $([System.IO.Path]::GetFileName($Out))`n",
        [System.Text.UTF8Encoding]::new($false))
    $size = [math]::Round((Get-Item -LiteralPath $Out).Length / 1MB, 1)
    Write-Host "Source package: $Out"
    Write-Host "Files:          $($files.Count + 1)"
    Write-Host "Size:           $size MB"
    Write-Host "SHA256:         $archiveHash"
    Write-Host "chiaki base:    $chiakiBase"
    Write-Host "patch SHA256:   $patchHash"
    Write-Host "git HEAD:       $head (dirty=$dirty)"
} finally {
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
