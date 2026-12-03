# Builds the signed release manifest used by the Online Installer.
#
#   powershell -File tools\make_release_manifest.ps1 `
#       -Version 3.0.0-beta22 `
#       -BaseUrl https://github.com/bulinatu/Veyla/releases/download/v3.0.0-beta22 `
#       -SigningKey C:\secure\veyla-release-key.b64
#
# The JSON is signed with the same RSA release key as the installer manifest.
# The online bootstrap refuses to download a setup unless this signature and
# the setup SHA-256 both verify.

param(
    [string]$Version = "",
    [string]$Channel = "beta",
    [string]$BaseUrl = "",
    [string]$SetupExe = "",
    [string]$SourceZip = "",
    [string]$Components = "",
    [string]$Parity = "VEYRA-PARITY-MATRIX.md",
    [string]$Out = "",
    [Parameter(Mandatory = $true)][string]$SigningKey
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
if ([string]::IsNullOrWhiteSpace($SetupExe)) {
    $SetupExe = Join-Path $dist "Veyla-$Version-setup.exe"
}
if ([string]::IsNullOrWhiteSpace($SourceZip)) {
    $SourceZip = Join-Path $dist "Veyla-$Version-source.zip"
}
if ([string]::IsNullOrWhiteSpace($Components)) {
    $Components = Join-Path $dist "Veyla-Components-$Version.json"
}
if ([string]::IsNullOrWhiteSpace($Out)) {
    $Out = Join-Path $dist "Veyla-Release-Manifest.json"
}
if ([string]::IsNullOrWhiteSpace($BaseUrl)) {
    $BaseUrl = "https://github.com/bulinatu/Veyla/releases/download/v$Version"
}
$BaseUrl = $BaseUrl.TrimEnd('/')
$keyPath = $SigningKey
if (-not [System.IO.Path]::IsPathRooted($keyPath)) {
    $keyPath = Join-Path $root $keyPath
}
if (-not (Test-Path -LiteralPath $keyPath -PathType Leaf)) {
    throw "Release signing key not found: $keyPath"
}
foreach ($path in @($SetupExe, $SourceZip)) {
    if (-not (Test-Path -LiteralPath $path -PathType Leaf)) {
        throw "Release artifact is missing: $path"
    }
}

function Get-Hash([string]$path) {
    return (Get-FileHash -LiteralPath $path -Algorithm SHA256).Hash.ToLowerInvariant()
}
function Get-Size([string]$path) {
    return (Get-Item -LiteralPath $path).Length
}

$setupHash = Get-Hash $SetupExe
$setupSize = Get-Size $SetupExe
$sourceHash = Get-Hash $SourceZip
$sourceSize = Get-Size $SourceZip
$parityPath = Join-Path $dist $Parity
$parityHash = if (Test-Path -LiteralPath $parityPath) { Get-Hash $parityPath } else { $null }
$offlineZip = Join-Path $dist "Veyla-$Version-Offline-Full.zip"
$onlineZip = Join-Path $dist "Veyla-$Version-Online-Installer.zip"
$offline = if (Test-Path -LiteralPath $offlineZip) {
    [ordered]@{
        file = (Split-Path -Leaf $offlineZip)
        url = "$BaseUrl/$(Split-Path -Leaf $offlineZip)"
        size = Get-Size $offlineZip
        sha256 = Get-Hash $offlineZip
    }
} else { $null }
$online = if (Test-Path -LiteralPath $onlineZip) {
    [ordered]@{
        file = (Split-Path -Leaf $onlineZip)
        url = "$BaseUrl/$(Split-Path -Leaf $onlineZip)"
        size = Get-Size $onlineZip
        sha256 = Get-Hash $onlineZip
    }
} else { $null }
$setupName = Split-Path -Leaf $SetupExe
$sourceName = Split-Path -Leaf $SourceZip
$componentsEntry = if (Test-Path -LiteralPath $Components) {
    $componentsName = Split-Path -Leaf $Components
    [ordered]@{
        file = $componentsName
        url = "$BaseUrl/$componentsName"
        size = Get-Size $Components
        sha256 = Get-Hash $Components
        signature_url = "$BaseUrl/$componentsName.sig"
        signature_size = if (Test-Path -LiteralPath "$Components.sig") { Get-Size "$Components.sig" } else { $null }
        signature_sha256 = if (Test-Path -LiteralPath "$Components.sig") { Get-Hash "$Components.sig" } else { $null }
    }
} else { $null }

$manifest = [ordered]@{
    product = "Veyla"
    version = $Version
    channel = $Channel
    protocol = 1
    arch = "x64"
    windows = "Windows 11 x64"
    generated_utc = [DateTime]::UtcNow.ToString("o")
    setup = [ordered]@{
        file = $setupName
        url = "$BaseUrl/$setupName"
        size = $setupSize
        sha256 = $setupHash
        signature_url = "$BaseUrl/$setupName.sig"
    }
    components = $componentsEntry
    offline_full = $offline
    online_installer = $online
    source = [ordered]@{
        file = $sourceName
        url = "$BaseUrl/$sourceName"
        size = $sourceSize
        sha256 = $sourceHash
        sidecar_url = "$BaseUrl/$sourceName.sha256"
    }
    parity_matrix = if ($parityHash) { [ordered]@{ file = $Parity; sha256 = $parityHash } } else { $null }
    notes = "Signed online installer manifest. The setup is downloaded only after this manifest and its RSA signature verify. The components entry points at the signed per-component inventory used for repair."
}
$json = ($manifest | ConvertTo-Json -Depth 8)
$bytes = [System.Text.UTF8Encoding]::new($false).GetBytes($json + "`n")
[System.IO.File]::WriteAllBytes($Out, $bytes)

$rsa = New-Object System.Security.Cryptography.RSACryptoServiceProvider
$rsa.ImportCspBlob([Convert]::FromBase64String((Get-Content -LiteralPath $keyPath -Raw).Trim()))
$sha = [System.Security.Cryptography.SHA256]::Create()
$signature = [Convert]::ToBase64String($rsa.SignData($bytes, $sha))
[System.IO.File]::WriteAllText("$Out.sig", $signature + "`n", [System.Text.UTF8Encoding]::new($false))
$sha.Dispose()
$rsa.Dispose()

Write-Host "Manifest:  $Out"
Write-Host "Signature: $Out.sig"
Write-Host "Version:   $Version"
Write-Host "Setup:     $setupName ($setupSize bytes, $setupHash)"
Write-Host "Source:    $sourceName ($sourceSize bytes, $sourceHash)"
