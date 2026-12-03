# Builds the two official Veyla distributions from dist\Veyla and the signed
# setup:
#   * Veyla-<version>-Online-Installer.zip  (small bootstrap + release pointer)
#   * Veyla-<version>-Offline-Full.zip      (extract-and-use payload)
#
# Both contain the same application files. The online package downloads the
# signed setup from GitHub; the offline package is self-contained.
#
#   powershell -File tools\make_distribution_packages.ps1 `
#       -Version 3.0.0-beta22 `
#       -SigningKey C:\secure\veyla-release-key.b64 `
#       -BaseUrl https://github.com/bulinatu/Veyla/releases/download/v3.0.0-beta22

param(
    [string]$Version = "",
    [string]$Channel = "beta",
    [string]$BaseUrl = "",
    [string]$SigningKey = "C:\secure\veyla-release-key.b64",
    [string]$Bootstrap = "installer\target\release\veyla-bootstrap.exe",
    [switch]$SkipBootstrapBuild,
    [switch]$SkipComponentManifest,
    [switch]$SkipReleaseManifest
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
if ([string]::IsNullOrWhiteSpace($BaseUrl)) {
    $BaseUrl = "https://github.com/bulinatu/Veyla/releases/download/v$Version"
}
$BaseUrl = $BaseUrl.TrimEnd('/')
$dist = Join-Path $root "dist"
$payload = Join-Path $dist "Veyla"
$setup = Join-Path $dist "Veyla-$Version-setup.exe"
$bootstrapPath = if ([System.IO.Path]::IsPathRooted($Bootstrap)) { $Bootstrap } else { Join-Path $root $Bootstrap }
$keyPath = if ([System.IO.Path]::IsPathRooted($SigningKey)) { $SigningKey } else { Join-Path $root $SigningKey }
if (-not (Test-Path -LiteralPath $payload -PathType Container)) { throw "Payload folder not found: $payload" }
if (-not (Test-Path -LiteralPath $setup -PathType Leaf)) { throw "Signed setup not found: $setup" }
if (-not (Test-Path -LiteralPath $keyPath -PathType Leaf)) { throw "Release signing key not found: $keyPath" }

# The bootstrap is a GUI-subsystem executable with its own Common Controls v6
# manifest. Rebuild it from the shared crate so a stale console build can never
# be packaged.
if (-not $SkipBootstrapBuild) {
    $cargo = Get-Command cargo.exe -ErrorAction SilentlyContinue |
        Select-Object -ExpandProperty Source -First 1
    if (-not $cargo) {
        $cargo = Join-Path $env:USERPROFILE ".cargo\bin\cargo.exe"
    }
    if (-not (Test-Path -LiteralPath $cargo -PathType Leaf)) {
        throw "cargo.exe not found; build the bootstrap manually or pass -SkipBootstrapBuild."
    }
    & $cargo build --release --manifest-path (Join-Path $root "installer\Cargo.toml") `
        --features bootstrap-manifest --bin veyla-bootstrap
    if ($LASTEXITCODE -ne 0) { throw "Bootstrap build failed." }
}
if (-not (Test-Path -LiteralPath $bootstrapPath -PathType Leaf)) {
    throw "Bootstrap not found: $bootstrapPath"
}
$bootstrapBytes = [System.IO.File]::ReadAllBytes($bootstrapPath)
$peOffset = [BitConverter]::ToInt32($bootstrapBytes, 0x3C)
$subsystem = [BitConverter]::ToUInt16($bootstrapBytes, $peOffset + 24 + 0x44)
if ($subsystem -ne 2) {
    throw "Bootstrap is not a GUI-subsystem executable (subsystem=$subsystem)."
}
$bootstrapText = [System.Text.Encoding]::ASCII.GetString($bootstrapBytes)
if (-not $bootstrapText.Contains("Microsoft.Windows.Common-Controls")) {
    throw "Bootstrap has no Common Controls v6 manifest; the progress dialog would fail."
}

$rsa = New-Object System.Security.Cryptography.RSACryptoServiceProvider
$rsa.ImportCspBlob([Convert]::FromBase64String((Get-Content -LiteralPath $keyPath -Raw).Trim()))
$sha = [System.Security.Cryptography.SHA256]::Create()
function Sign-Bytes([byte[]]$bytes) {
    return [Convert]::ToBase64String($rsa.SignData($bytes, $sha))
}
function Get-Hash([string]$path) { (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant() }

$offlineStage = Join-Path $dist "offline-stage"
$onlineStage = Join-Path $dist "online-stage"
foreach ($stage in @($offlineStage, $onlineStage)) {
    Remove-Item -LiteralPath $stage -Recurse -Force -ErrorAction SilentlyContinue
    New-Item -ItemType Directory -Path $stage -Force | Out-Null
}
$offlineApp = Join-Path $offlineStage "Veyla"
Copy-Item -LiteralPath $payload -Destination $offlineApp -Recurse -Force
Copy-Item -LiteralPath $bootstrapPath -Destination (Join-Path $offlineStage "Veyla-Launcher.exe") -Force
Copy-Item -LiteralPath $bootstrapPath -Destination (Join-Path $onlineStage "Veyla-Online-Setup.exe") -Force

# Portable payload manifest: the same signed format the installer uses.
$manifestPath = Join-Path $offlineApp "install-manifest.txt"
$signaturePath = Join-Path $offlineApp "install-manifest.sig"
$statePath = Join-Path $offlineApp "install-state.txt"
Remove-Item -LiteralPath $manifestPath, $signaturePath, $statePath -Force -ErrorAction SilentlyContinue
Remove-Item -LiteralPath (Join-Path $offlineApp "veyla-setup.exe") -Force -ErrorAction SilentlyContinue
$files = Get-ChildItem -LiteralPath $offlineApp -Recurse -File |
    Where-Object { $_.Name -notin @("install-manifest.txt", "install-manifest.sig", "install-state.txt") } |
    Sort-Object FullName
$lines = New-Object System.Collections.Generic.List[string]
$lines.Add("VEYLA-MANIFEST 1")
$lines.Add("product=Veyla")
$lines.Add("version=$Version")
$lines.Add("arch=x64")
$lines.Add("installer=1")
$lines.Add("created=$([DateTime]::UtcNow.ToString('o'))")
foreach ($file in $files) {
    $relative = $file.FullName.Substring($offlineApp.Length).TrimStart('\', '/').Replace('\', '/')
    $lines.Add("file $(Get-Hash $file.FullName) $($file.Length) $relative")
}
$manifestText = ($lines -join "`n") + "`n"
$manifestBytes = [System.Text.UTF8Encoding]::new($false).GetBytes($manifestText)
[System.IO.File]::WriteAllBytes($manifestPath, $manifestBytes)
[System.IO.File]::WriteAllText($signaturePath, (Sign-Bytes $manifestBytes), [System.Text.UTF8Encoding]::new($false))
$installedAt = [DateTimeOffset]::UtcNow.ToUnixTimeSeconds()
$stateText = "version=$Version`ninstall_dir=`nsetup_sha256=`nstart_menu=0`ndesktop=0`ninstalled_at=$installedAt`n"
[System.IO.File]::WriteAllText($statePath, $stateText, [System.Text.UTF8Encoding]::new($false))

$offlineReadme = @"
Veyla $Version - Offline Full

DOWNLOAD -> EXTRACT -> RUN.

1. Extract this ZIP into a writable folder. Keep the Veyla folder and
   Veyla-Launcher.exe together.
2. Run Veyla-Launcher.exe. It verifies the signed payload, then starts Veyla.
3. No internet connection is required after extraction.

The payload is complete and self-contained. User settings are stored in
%APPDATA%\BetterRemotePlayNext and are preserved across upgrades.
"@
[System.IO.File]::WriteAllText((Join-Path $offlineStage "README.txt"), $offlineReadme, [System.Text.UTF8Encoding]::new($false))

$onlineReadme = @"
Veyla $Version - Online Installer

1. Extract this ZIP into a writable folder.
2. Run Veyla-Online-Setup.exe.
3. The bootstrap downloads the signed release manifest and setup from the
   official GitHub release, verifies the RSA signature and SHA-256, then
   installs Veyla.

The bootstrapper is small because the application payload is downloaded from
the immutable release asset. No developer tools or separate installer are
required.
"@
[System.IO.File]::WriteAllText((Join-Path $onlineStage "README.txt"), $onlineReadme, [System.Text.UTF8Encoding]::new($false))
$bootstrapJson = [ordered]@{
    product = "Veyla"
    version = $Version
    channel = $Channel
    manifest_url = "$BaseUrl/Veyla-Release-Manifest.json"
    manifest_signature_url = "$BaseUrl/Veyla-Release-Manifest.json.sig"
    include_ai_runtime = $true
} | ConvertTo-Json -Depth 4
[System.IO.File]::WriteAllText((Join-Path $onlineStage "bootstrap.json"), $bootstrapJson + "`n", [System.Text.UTF8Encoding]::new($false))

if (-not $SkipComponentManifest) {
    & (Join-Path $PSScriptRoot "make_component_manifest.ps1") -Version $Version `
        -Channel $Channel -BaseUrl $BaseUrl -SigningKey $keyPath
    if ($LASTEXITCODE -ne 0) { throw "Component manifest generation failed." }
}

# Offline repair uses the same signed inventory and archives. The payload is
# still complete; these files let the launcher repair a damaged required file
# without internet. Optional proprietary AI runtime packs are not bundled.
$offlineComponents = Join-Path $offlineStage "components"
New-Item -ItemType Directory -Path $offlineComponents -Force | Out-Null
$componentManifest = Join-Path $dist "Veyla-Components-$Version.json"
$componentSignature = "$componentManifest.sig"
foreach ($required in @($componentManifest, $componentSignature)) {
    if (-not (Test-Path -LiteralPath $required -PathType Leaf)) {
        throw "Component inventory is missing: $required"
    }
    Copy-Item -LiteralPath $required -Destination $offlineComponents -Force
}
Get-ChildItem -LiteralPath (Join-Path $dist "components") -File `
    -Filter "Veyla-$Version-component-*.zip" |
    Copy-Item -Destination $offlineComponents -Force
$offlineComponentsReadme = @"
Veyla $Version - component repair cache

These archives are signed by the Veyla release key through
Veyla-Components-$Version.json and are used by Veyla-Launcher.exe to
repair missing or corrupted required files without internet.

Optional NeuralScreen / DLSSG-SM86 AI runtimes are downloaded from their
official upstream releases by the online installer; they are not bundled
here because their licenses do not permit Veyla redistribution.
"@
[System.IO.File]::WriteAllText((Join-Path $offlineComponents "README.txt"),
    $offlineComponentsReadme, [System.Text.UTF8Encoding]::new($false))

$offlineZip = Join-Path $dist "Veyla-$Version-Offline-Full.zip"
$onlineZip = Join-Path $dist "Veyla-$Version-Online-Installer.zip"
Remove-Item -LiteralPath $offlineZip, $onlineZip -Force -ErrorAction SilentlyContinue
Compress-Archive -Path (Join-Path $offlineStage "*") -DestinationPath $offlineZip -CompressionLevel Optimal
Compress-Archive -Path (Join-Path $onlineStage "*") -DestinationPath $onlineZip -CompressionLevel Optimal

if (-not $SkipReleaseManifest) {
    & (Join-Path $PSScriptRoot "make_release_manifest.ps1") -Version $Version -Channel $Channel `
        -BaseUrl $BaseUrl -SigningKey $keyPath
}

$sha.Dispose()
$rsa.Dispose()
Write-Host "Offline: $offlineZip ($([math]::Round((Get-Item $offlineZip).Length / 1MB, 2)) MB)"
Write-Host "Online:  $onlineZip ($([math]::Round((Get-Item $onlineZip).Length / 1MB, 2)) MB)"
Write-Host "Offline manifest files: $($files.Count)"
