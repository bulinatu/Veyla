# Builds the signed component/dependency manifest for a packaged Veyla
# payload. The manifest is an inventory of every installed file grouped by
# component, with size + SHA-256, component version, dependencies, license and
# official upstream source URLs. Component ZIPs are generated beside it so an
# updater/repair tool can fetch only the damaged or missing component instead
# of the full setup.
#
#   powershell -File tools\make_component_manifest.ps1 `
#       -Version 3.0.0-beta22 `
#       -BaseUrl https://github.com/bulinatu/Veyla/releases/download/v3.0.0-beta22 `
#       -SigningKey C:\secure\veyla-release-key.b64
#
# The JSON is signed with the same RSA release key as the setup and release
# manifest. The private key never enters the repository or package.

param(
    [string]$Version = "",
    [string]$Channel = "beta",
    [string]$BaseUrl = "",
    [string]$PackageFolder = "dist\Veyla",
    [string]$Out = "",
    [string]$ComponentsFolder = "",
    [Parameter(Mandatory = $true)][string]$SigningKey
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
function Resolve-UnderRoot([string]$path) {
    if ([System.IO.Path]::IsPathRooted($path)) { return $path }
    return (Join-Path $root $path)
}
if ([string]::IsNullOrWhiteSpace($Version)) {
    $cmake = Get-Content -LiteralPath (Join-Path $root "CMakeLists.txt") -Raw
    if ($cmake -match 'set\(BRP_APP_VERSION_STRING\s+"([^"]+)"\)') {
        $Version = $Matches[1]
    } else {
        throw "Cannot determine the Veyla version."
    }
}
if ([string]::IsNullOrWhiteSpace($BaseUrl)) {
    $BaseUrl = "https://github.com/bulinatu/Veyla/releases/download/v$Version"
}
$BaseUrl = $BaseUrl.TrimEnd('/')
$package = Resolve-UnderRoot $PackageFolder
$keyPath = Resolve-UnderRoot $SigningKey
if (-not (Test-Path -LiteralPath $package -PathType Container)) {
    throw "Package folder not found: $package"
}
if (-not (Test-Path -LiteralPath $keyPath -PathType Leaf)) {
    throw "Release signing key not found: $keyPath"
}
if ([string]::IsNullOrWhiteSpace($Out)) {
    $Out = Join-Path $root "dist\Veyla-Components-$Version.json"
} else {
    $Out = Resolve-UnderRoot $Out
}
if ([string]::IsNullOrWhiteSpace($ComponentsFolder)) {
    $ComponentsFolder = Join-Path $root "dist\components"
} else {
    $ComponentsFolder = Resolve-UnderRoot $ComponentsFolder
}
New-Item -ItemType Directory -Force -Path $ComponentsFolder | Out-Null
foreach ($old in Get-ChildItem -LiteralPath $ComponentsFolder -File -Filter "Veyla-$Version-component-*.zip" -ErrorAction SilentlyContinue) {
    Remove-Item -LiteralPath $old.FullName -Force
}

$manifestPath = Join-Path $package "install-manifest.txt"
if (-not (Test-Path -LiteralPath $manifestPath -PathType Leaf)) {
    throw "install-manifest.txt is missing from $package. Build the signed setup manifest first."
}
$manifestBytes = [System.IO.File]::ReadAllBytes($manifestPath)
$manifestLines = [System.Text.Encoding]::UTF8.GetString($manifestBytes) -split "`r?`n"
$files = New-Object System.Collections.Generic.List[object]
foreach ($line in $manifestLines) {
    if ($line -notmatch '^file ([0-9a-fA-F]{64}) ([0-9]+) (.+)$') { continue }
    $hash = $Matches[1].ToLowerInvariant()
    $size = [uint64]$Matches[2]
    $relative = $Matches[3].Replace('\', '/')
    if ($relative -in @("install-manifest.txt", "install-manifest.sig", "install-state.txt", "veyla-setup.exe")) {
        continue
    }
    $source = Join-Path $package $relative.Replace('/', '\')
    if (-not (Test-Path -LiteralPath $source -PathType Leaf)) {
        throw "Manifest file is missing from the payload: $relative"
    }
    $script:files.Add([pscustomobject]@{
        path = $relative
        size = $size
        sha256 = $hash
        source = $source
    })
}
if ($files.Count -eq 0) { throw "The install manifest contains no files." }

function ComponentFor([string]$path) {
    $p = $path.ToLowerInvariant()
    if ($p -eq 'veyla.exe' -or $p -eq 'veyla-engine.exe' -or
        $p -eq 'version.txt' -or $p -eq 'app.ico' -or
        $p -eq 'readme.txt' -or $p -eq 'install-ai-runtime.ps1') {
        return 'app-core'
    }
    if ($p -eq 'veyla-ai-worker.exe') { return 'ai-worker' }
    if ($p -match '^(avcodec|avformat|avutil|swresample|swscale)-.*\.dll$') { return 'ffmpeg' }
    if ($p.StartsWith('licenses/ffmpeg')) { return 'ffmpeg' }
    if ($p.StartsWith('ffmpeg')) { return 'ffmpeg' }
    if ($p.StartsWith('d3d12/') -or $p -eq 'nvngx_dlss.dll' -or
        $p.StartsWith('amd-fsr/') -or $p.StartsWith('licenses/amd-fsr') -or
        $p.StartsWith('licenses/nvidia') -or $p.StartsWith('licenses/microsoft')) {
        return 'graphics-runtime'
    }
    if ($p -match '^(vcruntime|msvcp|concrt)') { return 'vc-runtime' }
    if ($p.StartsWith('fonts/')) { return 'fonts' }
    if ($p.StartsWith('licenses/')) { return 'documents' }
    return 'misc'
}

$sourceZipUrl = "$BaseUrl/Veyla-$Version-source.zip"
$definitions = [ordered]@{
    'app-core' = [ordered]@{
        version = $Version
        dependencies = @('vc-runtime', 'ffmpeg', 'graphics-runtime', 'fonts', 'documents', 'ai-worker')
        description = 'Launcher, DX12/streaming engine and core application metadata'
        license = 'AGPL-3.0-only with the chiaki-ng OpenSSL exception'
        sources = @(
            [ordered]@{ name = 'Veyla corresponding source'; version = $Version; url = $sourceZipUrl },
            [ordered]@{ name = 'chiaki-ng'; version = 'base 43728af2e639fecb8a7af1cd68c29820a40de973'; url = 'https://github.com/streetpea/chiaki-ng' }
        )
    }
    'ai-worker' = [ordered]@{
        version = $Version
        dependencies = @('vc-runtime', 'graphics-runtime')
        description = 'Disposable NGX/FSR/NR worker process'
        license = 'AGPL-3.0-only with the chiaki-ng OpenSSL exception'
        sources = @(
            [ordered]@{ name = 'Veyla corresponding source'; version = $Version; url = $sourceZipUrl }
        )
    }
    'ffmpeg' = [ordered]@{
        version = '9.1 (BtbN n9.1-7-gb19b76de55-20261130)'
        dependencies = @('vc-runtime')
        description = 'FFmpeg 9.1 LGPL shared decode/scale runtime'
        license = 'LGPL-3.0-or-later'
        sources = @(
            [ordered]@{ name = 'FFmpeg source'; version = '9.1'; url = 'https://ffmpeg.org/releases/ffmpeg-9.1.tar.xz' },
            [ordered]@{ name = 'BtbN FFmpeg-Builds'; version = 'n9.1-7-gb19b76de55-20261130'; url = 'https://github.com/BtbN/FFmpeg-Builds/releases' },
            [ordered]@{ name = 'Veyla corresponding source'; version = $Version; url = $sourceZipUrl }
        )
    }
    'graphics-runtime' = [ordered]@{
        version = 'DLSS 310.9.16.0 / FSR 4.1.2 / Agility 1.620.2'
        dependencies = @('vc-runtime')
        description = 'D3D12 Agility, NVIDIA DLSS SR and AMD FidelityFX runtimes plus notices'
        license = 'Mixed; see the bundled NVIDIA, AMD and Microsoft notices'
        sources = @(
            [ordered]@{ name = 'NVIDIA DLSS SDK'; version = '310.9.16.0'; url = 'https://github.com/NVIDIA/DLSS' },
            [ordered]@{ name = 'AMD FidelityFX SDK'; version = 'loader 2.3.0, upscaler 4.1.2, frame generation 4.0.2'; url = 'https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK' },
            [ordered]@{ name = 'Microsoft Direct3D 12 Agility SDK'; version = '1.620.2'; url = 'https://www.nuget.org/packages/Microsoft.Direct3D.D3D12' },
            [ordered]@{ name = 'Veyla corresponding source'; version = $Version; url = $sourceZipUrl }
        )
    }
    'vc-runtime' = [ordered]@{
        version = '14.51.36247.0'
        dependencies = @()
        description = 'Microsoft Visual C++ 14.x application-local runtime'
        license = 'Microsoft Visual C++ Redistributable license'
        sources = @(
            [ordered]@{ name = 'Microsoft Visual C++ Redistributable'; version = '14.51.36247.0'; url = 'https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist' }
        )
    }
    'fonts' = [ordered]@{
        version = 'Noto Sans 2.008 / Noto Sans Display 2.007'
        dependencies = @()
        description = 'Noto Sans UI fonts under the SIL Open Font License'
        license = 'OFL-1.1'
        sources = @(
            [ordered]@{ name = 'Noto fonts'; version = 'Noto Sans 2.008, Noto Sans Display 2.007'; url = 'https://github.com/notofonts/noto-fonts' },
            [ordered]@{ name = 'Google Noto Fonts'; version = 'Noto Sans / Noto Sans Display'; url = 'https://fonts.google.com/noto' }
        )
    }
    'documents' = [ordered]@{
        version = $Version
        dependencies = @()
        description = 'Licenses, source offer and third-party notices'
        license = 'Mixed; see the bundled notices'
        sources = @(
            [ordered]@{ name = 'Veyla corresponding source'; version = $Version; url = $sourceZipUrl },
            [ordered]@{ name = 'GNU AGPL-3.0'; version = '3.0'; url = 'https://www.gnu.org/licenses/agpl-3.0.html' },
            [ordered]@{ name = 'FFmpeg legal'; version = '9.1'; url = 'https://ffmpeg.org/legal.html' }
        )
    }
    'misc' = [ordered]@{
        version = $Version
        dependencies = @()
        description = 'Remaining packaged payload files'
        license = 'See the component files'
        sources = @(
            [ordered]@{ name = 'Veyla corresponding source'; version = $Version; url = $sourceZipUrl }
        )
    }
}

$componentFiles = @{}
foreach ($file in $files) {
    $id = ComponentFor $file.path
    if (-not $componentFiles.ContainsKey($id)) {
        $componentFiles[$id] = New-Object System.Collections.Generic.List[object]
    }
    $componentFiles[$id].Add($file)
}

Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
function Write-ComponentZip([string]$zipPath, $componentFiles) {
    if (Test-Path -LiteralPath $zipPath) { Remove-Item -LiteralPath $zipPath -Force }
    $stream = [System.IO.File]::Open($zipPath, [System.IO.FileMode]::CreateNew,
        [System.IO.FileAccess]::ReadWrite, [System.IO.FileShare]::None)
    try {
        $archive = New-Object System.IO.Compression.ZipArchive(
            $stream, [System.IO.Compression.ZipArchiveMode]::Create, $false)
        try {
            foreach ($file in ($componentFiles | Sort-Object path)) {
                $entry = $archive.CreateEntry($file.path, [System.IO.Compression.CompressionLevel]::Optimal)
                $entryStream = $entry.Open()
                try {
                    $source = [System.IO.File]::OpenRead($file.source)
                    try { $source.CopyTo($entryStream) } finally { $source.Dispose() }
                } finally { $entryStream.Dispose() }
            }
        } finally { $archive.Dispose() }
    } finally { $stream.Dispose() }
}
function Sha256([string]$path) {
    return (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
}

$components = New-Object System.Collections.Generic.List[object]
foreach ($id in $definitions.Keys) {
    if (-not $componentFiles.ContainsKey($id)) { continue }
    $componentPath = Join-Path $ComponentsFolder "Veyla-$Version-component-$id.zip"
    Write-ComponentZip $componentPath $componentFiles[$id]
    $componentHash = Sha256 $componentPath
    $componentSize = (Get-Item -LiteralPath $componentPath).Length
    $componentName = Split-Path -Leaf $componentPath
    $fileEntries = New-Object System.Collections.Generic.List[object]
    foreach ($file in ($componentFiles[$id] | Sort-Object path)) {
        $fileEntries.Add([ordered]@{
            path = $file.path
            size = $file.size
            sha256 = $file.sha256
        })
    }
    $components.Add([ordered]@{
        id = $id
        version = $definitions[$id].version
        required = $true
        arch = 'x64'
        compatibility = 'Windows 11 x64'
        description = $definitions[$id].description
        license = $definitions[$id].license
        dependencies = @($definitions[$id].dependencies)
        sources = @($definitions[$id].sources)
        archive = [ordered]@{
            file = $componentName
            url = "$BaseUrl/$componentName"
            size = $componentSize
            sha256 = $componentHash
        }
        files = $fileEntries
    })
}

$manifestHash = (Get-FileHash -LiteralPath $manifestPath -Algorithm SHA256).Hash.ToLowerInvariant()
$signaturePath = Join-Path $package "install-manifest.sig"
$manifest = [ordered]@{
    schema = 1
    product = 'Veyla'
    version = $Version
    channel = $Channel
    arch = 'x64'
    windows = 'Windows 11 x64'
    generated_utc = [DateTime]::UtcNow.ToString('o')
    install_manifest = [ordered]@{
        file = 'install-manifest.txt'
        size = (Get-Item -LiteralPath $manifestPath).Length
        sha256 = $manifestHash
        signature_file = 'install-manifest.sig'
        signature_sha256 = if (Test-Path -LiteralPath $signaturePath) { Sha256 $signaturePath } else { $null }
    }
    components = $components
    optional_user_components = @(
        [ordered]@{
            id = 'dlssg-proxy'
            required = $false
            reason = 'Downloaded from the official DLSSG-SM86 release at install time; not redistributed by Veyla.'
            source = 'https://github.com/sdli1995/dlssg_for_sm86'
        },
        [ordered]@{
            id = 'neuralscreen-nr'
            required = $false
            reason = 'Downloaded from the official NeuralScreen release at install time; not redistributed by Veyla.'
            source = 'https://github.com/perseval-BLR/NeuralScreen'
        }
    )
    runtime_packs = @(
        [ordered]@{
            id = 'neuralscreen'
            version = '2.7.0'
            kind = 'neuralscreen'
            description = 'NeuralScreen worker and NVIDIA DLSS Neural Rendering runtime (NR)'
            license = 'PolyForm Strict 1.0.0 (upstream); NVIDIA runtime remains NVIDIA property. Veyla does not redistribute these files.'
            source = 'https://github.com/perseval-BLR/NeuralScreen'
            notes = 'Official full archive; only native/nvngx*.dll, Spout and the runtime notice are extracted.'
            archive = [ordered]@{
                file = 'neuralscreen-v2.7.0-full.zip'
                url = 'https://github.com/perseval-BLR/NeuralScreen/releases/download/v2.7.0/neuralscreen-v2.7.0-full.zip'
                size = 229280083
                sha256 = '84b7adc1de71fc0f16ac8dd58be033bd7df91b81b752f066a1de7f63ac7d33c7'
            }
        },
        [ordered]@{
            id = 'dlssg-sm86'
            version = '0.4.2'
            kind = 'dlssg-sm86'
            description = 'DLSSG-SM86 frame-generation proxy, backend, kernels and NVIDIA 310.9.16 runtime for RTX 20/30/40 MFG above 2x'
            license = 'Project source MIT; binary kernel/runtime files are third-party and are not redistributed by Veyla.'
            source = 'https://github.com/sdli1995/dlssg_for_sm86'
            notes = 'Official release archive. Only version.dll, the INI, backend, kernels and runtime are extracted; XeSS/SR packs are omitted.'
            archive = [ordered]@{
                file = 'dlssg-release-0.4.2-x64.zip'
                url = 'https://github.com/sdli1995/dlssg_for_sm86/releases/download/0.4.2/dlssg-release-0.4.2-x64.zip'
                size = 89769758
                sha256 = '492bbd0c8429af27cf74dabcd51f733c56993d0e2ccf176c503c19ef090b2133'
            }
        }
    )
    notes = 'Signed component inventory for Beta23. Every required component archive and file is size and SHA-256 checked before use. Optional AI runtime packs are fetched from their official upstream releases and can be skipped offline.'
}
$json = ($manifest | ConvertTo-Json -Depth 12)
$bytes = [System.Text.UTF8Encoding]::new($false).GetBytes($json + "`n")
[System.IO.File]::WriteAllBytes($Out, $bytes)

$rsa = New-Object System.Security.Cryptography.RSACryptoServiceProvider
$rsa.ImportCspBlob([Convert]::FromBase64String((Get-Content -LiteralPath $keyPath -Raw).Trim()))
$sha = [System.Security.Cryptography.SHA256]::Create()
$signature = [Convert]::ToBase64String($rsa.SignData($bytes, $sha))
[System.IO.File]::WriteAllText("$Out.sig", $signature + "`n", [System.Text.UTF8Encoding]::new($false))
[System.IO.File]::WriteAllText("$Out.sha256", ($manifestHash = Sha256 $Out) + "`n", [System.Text.UTF8Encoding]::new($false))
$sha.Dispose()
$rsa.Dispose()

Write-Host "Components: $Out"
Write-Host "Signature:  $Out.sig"
Write-Host "Components: $($components.Count)"
Write-Host "Files:      $($files.Count)"
foreach ($component in $components) {
    Write-Host ("  {0,-18} {1,6} files {2,10} bytes {3}" -f $component.id,
        $component.files.Count, $component.archive.size, $component.archive.sha256)
}
