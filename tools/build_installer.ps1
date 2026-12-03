# Builds the signed single-file Veyla installer from a packaged Veyla folder.
#
#   powershell -File tools\build_installer.ps1 `
#       -Version 3.0.0-beta21 `
#       -SigningKey C:\secure\veyla-release-key.b64
#
# The installer is the only install/update/repair/uninstall engine. The ZIP
# payload is embedded in the executable; the manifest and the setup hash are
# signed with the release RSA key. Keep the private key out of the repository.

param(
    [string]$Version = "",
    [string]$PackageFolder = "dist\Veyla",
    [string]$SetupExe = "installer\target\release\veyla-setup.exe",
    [string]$Out = "",
    [Parameter(Mandatory = $true)][string]$SigningKey,
    [string]$AuthenticodeThumbprint = "",
    [string]$AuthenticodePfx = "",
    [System.Security.SecureString]$AuthenticodePfxPassword = $null,
    [string]$TimestampUrl = "http://timestamp.digicert.com"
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
$installerToml = Get-Content -LiteralPath (Join-Path $root "installer\Cargo.toml") -Raw
if ($installerToml -match 'version\s*=\s*"([^"]+)"') {
    $installerVersion = $Matches[1]
    if ($installerVersion -ne $Version) {
        throw "Installer crate version $installerVersion does not match package version $Version. Bump installer/Cargo.toml."
    }
}
$package = Resolve-UnderRoot $PackageFolder
$setup = Resolve-UnderRoot $SetupExe
$keyPath = Resolve-UnderRoot $SigningKey
if (-not (Test-Path -LiteralPath $package -PathType Container)) {
    throw "Package folder not found: $package"
}
$versionFile = Join-Path $package "version.txt"
if (-not (Test-Path -LiteralPath $versionFile -PathType Leaf)) {
    throw "Package is missing version.txt: $package"
}
if ((Get-Content -LiteralPath $versionFile -Raw).Trim() -ne $Version) {
    throw "Package version.txt does not match requested version $Version."
}
$forbiddenPackage = @()
foreach ($name in @("nr", "nvidia-vfx")) {
    $path = Join-Path $package $name
    if (Test-Path -LiteralPath $path) { $forbiddenPackage += $path }
}
foreach ($name in @("install-state.txt", "update-failed.txt", "veyla-runtime.txt")) {
    $path = Join-Path $package $name
    if (Test-Path -LiteralPath $path) { $forbiddenPackage += $path }
}
foreach ($pattern in @("*.pdb", "*.lib", "*.exp", "veyla-classic.exe",
                       "veyla-legacy.exe", "brp.exe", "brpnext.exe")) {
    $forbiddenPackage += Get-ChildItem -LiteralPath $package -Recurse -File `
        -Filter $pattern -ErrorAction SilentlyContinue
}
if ($forbiddenPackage.Count -gt 0) {
    throw ("Package contains forbidden/transient entries: " +
           (($forbiddenPackage | ForEach-Object { $_.ToString() }) -join ", "))
}
if (-not (Test-Path -LiteralPath $setup -PathType Leaf)) {
    throw "Setup executable not found: $setup (build the installer crate first)."
}
if (-not (Test-Path -LiteralPath $keyPath -PathType Leaf)) {
    throw "Release signing key not found: $keyPath"
}
if ([string]::IsNullOrWhiteSpace($Out)) {
    $Out = Join-Path $root "dist\Veyla-$Version-setup.exe"
} else {
    $Out = Resolve-UnderRoot $Out
}

$rsa = New-Object System.Security.Cryptography.RSACryptoServiceProvider
$rsa.ImportCspBlob([Convert]::FromBase64String((Get-Content -LiteralPath $keyPath -Raw).Trim()))
$sha = [System.Security.Cryptography.SHA256]::Create()
function Sign-Bytes([byte[]]$bytes) {
    [Convert]::ToBase64String($rsa.SignData($bytes, $sha))
}

$authenticodeRequested =
    -not [string]::IsNullOrWhiteSpace($AuthenticodeThumbprint) -or
    -not [string]::IsNullOrWhiteSpace($AuthenticodePfx)
if ($authenticodeRequested -and
    -not [string]::IsNullOrWhiteSpace($AuthenticodeThumbprint) -and
    -not [string]::IsNullOrWhiteSpace($AuthenticodePfx)) {
    throw "Choose either -AuthenticodeThumbprint or -AuthenticodePfx, not both."
}
$signTool = $null
if ($authenticodeRequested) {
    $signTool = Get-Command signtool.exe -ErrorAction SilentlyContinue |
        Select-Object -ExpandProperty Source -First 1
    if (-not $signTool) {
        $kit = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\bin" -Directory -ErrorAction SilentlyContinue |
            Where-Object { Test-Path (Join-Path $_.FullName "x64\signtool.exe") } |
            Sort-Object Name -Descending |
            Select-Object -First 1
        if ($kit) {
            $signTool = Join-Path $kit.FullName "x64\signtool.exe"
        }
    }
    if (-not $signTool) {
        throw "signtool.exe not found. Install the Windows SDK signing tools."
    }
    if (-not [string]::IsNullOrWhiteSpace($AuthenticodePfx) -and
        -not (Test-Path -LiteralPath (Resolve-UnderRoot $AuthenticodePfx) -PathType Leaf)) {
        throw "Authenticode certificate file not found: $AuthenticodePfx"
    }
}

function Invoke-AuthenticodeSign([string]$path) {
    if (-not $authenticodeRequested) { return }
    $arguments = @("sign", "/fd", "SHA256", "/td", "SHA256", "/tr", $TimestampUrl)
    $passwordPointer = [IntPtr]::Zero
    try {
        if (-not [string]::IsNullOrWhiteSpace($AuthenticodeThumbprint)) {
            $arguments += @("/sha1", $AuthenticodeThumbprint)
        } else {
            $arguments += @("/f", (Resolve-UnderRoot $AuthenticodePfx))
            if ($null -ne $AuthenticodePfxPassword -and $AuthenticodePfxPassword.Length -gt 0) {
                $passwordPointer = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($AuthenticodePfxPassword)
                $arguments += @("/p", [Runtime.InteropServices.Marshal]::PtrToStringBSTR($passwordPointer))
            }
        }
        $arguments += $path
        & $signTool @arguments
        if ($LASTEXITCODE -ne 0) {
            throw "Authenticode signing failed for $path"
        }
        & $signTool verify /pa /all $path | Out-Null
        if ($LASTEXITCODE -ne 0) {
            throw "Authenticode verification failed for $path"
        }
    } finally {
        if ($passwordPointer -ne [IntPtr]::Zero) {
            [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($passwordPointer)
        }
    }
}

$manifestPath = Join-Path $package "install-manifest.txt"
$signaturePath = Join-Path $package "install-manifest.sig"
Remove-Item -LiteralPath $manifestPath, $signaturePath -Force -ErrorAction SilentlyContinue

# Authenticode must run before the manifest is hashed. If it ran after, the
# installer would reject its own payload. The setup itself is signed after the
# payload is appended, then the detached update signature is computed from the
# signed setup bytes.
if ($authenticodeRequested) {
    foreach ($name in @("veyla.exe", "veyla-engine.exe", "veyla-ai-worker.exe")) {
        $payloadExe = Join-Path $package $name
        if (Test-Path -LiteralPath $payloadExe -PathType Leaf) {
            Invoke-AuthenticodeSign $payloadExe
        }
    }
}

$files = Get-ChildItem -LiteralPath $package -Recurse -File |
    Where-Object {
        $_.Name -notin @("install-manifest.txt", "install-manifest.sig") -and
        $_.FullName -notmatch '\\veyla-setup\.exe$'
    } |
    Sort-Object FullName

$lines = New-Object System.Collections.Generic.List[string]
$lines.Add("VEYLA-MANIFEST 1")
$lines.Add("product=Veyla")
$lines.Add("version=$Version")
$lines.Add("arch=x64")
$lines.Add("installer=1")
$lines.Add("created=$([DateTime]::UtcNow.ToString('o'))")
$total = [uint64]0
foreach ($file in $files) {
    $relative = $file.FullName.Substring($package.Length).TrimStart('\', '/').Replace('\', '/')
    $hash = (Get-FileHash -LiteralPath $file.FullName -Algorithm SHA256).Hash.ToLowerInvariant()
    $lines.Add("file $hash $($file.Length) $relative")
    $total += [uint64]$file.Length
}
$manifestText = ($lines -join "`n") + "`n"
$manifestBytes = [System.Text.UTF8Encoding]::new($false).GetBytes($manifestText)
[System.IO.File]::WriteAllBytes($manifestPath, $manifestBytes)
[System.IO.File]::WriteAllText($signaturePath, (Sign-Bytes $manifestBytes), [System.Text.UTF8Encoding]::new($false))

$payload = Join-Path ([System.IO.Path]::GetTempPath()) ("veyla-payload-" + [guid]::NewGuid().ToString("N") + ".zip")
try {
    Compress-Archive -Path (Join-Path $package "*") -DestinationPath $payload -CompressionLevel Optimal
    $setupBytes = [System.IO.File]::ReadAllBytes($setup)
    $zipBytes = [System.IO.File]::ReadAllBytes($payload)
    if (Test-Path -LiteralPath $Out) { Remove-Item -LiteralPath $Out -Force }
    $stream = [System.IO.File]::Create($Out)
    try {
        $stream.Write($setupBytes, 0, $setupBytes.Length)
        $stream.Write($zipBytes, 0, $zipBytes.Length)
        $magic = [byte[]](0x56, 0x59, 0x4C, 0x53, 0x45, 0x54, 0x30, 0x31) # VYLSET01
        $stream.Write($magic, 0, 8)
        $stream.Write([BitConverter]::GetBytes([uint64]$setupBytes.Length), 0, 8)
        $stream.Write([BitConverter]::GetBytes([uint64]$zipBytes.Length), 0, 8)
    } finally {
        $stream.Close()
    }
    if ($authenticodeRequested) {
        Invoke-AuthenticodeSign $Out
    }
    $setupHash = (Get-FileHash -LiteralPath $Out -Algorithm SHA256).Hash.ToLowerInvariant()
    $signed = "$Version`n$setupHash"
    $signature = Sign-Bytes ([System.Text.UTF8Encoding]::new($false).GetBytes($signed))
    $sigText = "version=$Version`nsha256=$setupHash`nsignature=$signature`n"
    [System.IO.File]::WriteAllText("$Out.sig", $sigText, [System.Text.UTF8Encoding]::new($false))
    $size = [math]::Round((Get-Item -LiteralPath $Out).Length / 1MB, 2)
    Write-Host "Installer: $Out"
    Write-Host "Signature: $Out.sig"
    Write-Host "Version:   $Version"
    Write-Host "Payload:   $([math]::Round($zipBytes.Length / 1MB, 2)) MB"
    Write-Host "Size:       $size MB"
    Write-Host "Files:      $($files.Count) ($total bytes)"
    if ($authenticodeRequested) {
        Write-Host "Authenticode: signed and timestamped"
    } else {
        Write-Host "Authenticode: not signed (no certificate supplied)"
    }
} finally {
    Remove-Item -LiteralPath $payload -Force -ErrorAction SilentlyContinue
    $sha.Dispose()
    $rsa.Dispose()
}
