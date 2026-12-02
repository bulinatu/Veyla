# Builds the artifacts for a Veyla GitHub release.
#
#   powershell -File tools\publish_release.ps1 -Version 3.0.0-beta21 `
#       -SigningKey C:\secure\veyla-release-key.b64 -Repo owner/name
#
# Produces:
#   dist\Veyla-<version>-setup.exe      (install + update + repair + uninstall)
#   dist\Veyla-<version>-setup.exe.sig  (signed setup hash metadata)
#   dist\Veyla-<version>-source.zip     (corresponding source, required)
#   dist\Veyla-<version>-source.zip.sha256
#   dist\release-<version>.md           (release notes template)
#
# The in-app updater reads https://api.github.com/repos/<repo>/releases, finds
# the signed setup pair, verifies its signature, then launches the setup in
# update mode. No separate patch engine exists. A release is refused unless
# the corresponding-source archive is present; build it first with
# tools\make_source_package.ps1.

param(
    [Parameter(Mandatory = $true)][string]$Version,
    [Parameter(Mandatory = $true)][string]$SigningKey,
    [string]$Repo = "",
    [string]$Title = "",
    [string]$Notes = "",
    [string]$SourceArchive = "",
    [switch]$SkipPackage,
    [switch]$DryRun
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$dist = Join-Path $root "dist"
$release = Join-Path $dist "Veyla"
$setupOut = Join-Path $dist "Veyla-$Version-setup.exe"
$signatureOut = "$setupOut.sig"
$notesPath = Join-Path $dist "release-$Version.md"

if (-not $SkipPackage) {
    Write-Host "Packaging dist\Veyla ..."
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot "package_release.ps1") -Version $Version -NoZip
    if ($LASTEXITCODE -ne 0) { throw "package_release.ps1 failed" }
    Write-Host "Building the unified setup executable ..."
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot "build_setup.ps1")
    if ($LASTEXITCODE -ne 0) { throw "build_setup.ps1 failed" }
    Write-Host "Building the signed unified installer ..."
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot "build_installer.ps1") `
        -Version $Version -SigningKey $SigningKey -Out $setupOut
    if ($LASTEXITCODE -ne 0) { throw "build_installer.ps1 failed" }
}

if (-not (Test-Path -LiteralPath $setupOut)) {
    throw "Setup executable not found: $setupOut"
}
if (-not (Test-Path -LiteralPath $signatureOut)) {
    throw "Setup signature not found: $signatureOut"
}
$sourceOut = if ([string]::IsNullOrWhiteSpace($SourceArchive)) {
    Join-Path $dist "Veyla-$Version-source.zip"
} elseif ([System.IO.Path]::IsPathRooted($SourceArchive)) {
    $SourceArchive
} else {
    Join-Path $root $SourceArchive
}
$sourceHashOut = "$sourceOut.sha256"
if (-not (Test-Path -LiteralPath $sourceOut -PathType Leaf)) {
    throw "Corresponding source archive not found: $sourceOut. Run tools\make_source_package.ps1 first."
}
if (-not (Test-Path -LiteralPath $sourceHashOut -PathType Leaf)) {
    throw "Corresponding source SHA-256 sidecar not found: $sourceHashOut"
}
$sourceHash = (Get-Content -LiteralPath $sourceHashOut -Raw).Trim()
if ($sourceHash -notmatch '^[0-9a-fA-F]{64}') {
    throw "Corresponding source SHA-256 sidecar is malformed: $sourceHashOut"
}

$notesText = if ($Notes.Trim().Length -gt 0) {
    $Notes
} elseif (Test-Path -LiteralPath $notesPath) {
    Get-Content -LiteralPath $notesPath -Raw
} else {
    "Veyla $Version`n`n- See the commit history for details.`n"
}
Set-Content -LiteralPath $notesPath -Value $notesText -Encoding UTF8

Write-Host ""
Write-Host "Artifacts:"
Get-Item -LiteralPath $setupOut, $signatureOut, $sourceOut, $sourceHashOut | ForEach-Object {
    Write-Host ("  {0}  ({1:N1} KB)" -f $_.Name, ($_.Length / 1KB))
}
Write-Host ("  {0}  (release notes)" -f (Split-Path -Leaf $notesPath))
Write-Host ("  source SHA-256: {0}" -f ($sourceHash -split '\s+')[0])

$tag = "v$Version"
if ([string]::IsNullOrWhiteSpace($Title)) { $Title = "Veyla $Version" }

$gh = Get-Command gh -ErrorAction SilentlyContinue
if ($gh -and $Repo -and $env:GH_TOKEN -and -not $DryRun) {
    Write-Host "Creating the GitHub release ..."
    $ghArgs = @("release", "create", $tag, $setupOut, $signatureOut,
                $sourceOut, $sourceHashOut,
                "--repo", $Repo, "--title", $Title, "--notes-file", $notesPath)
    if ($Version -match "-") { $ghArgs += "--prerelease" }
    & $gh.Source @ghArgs
    if ($LASTEXITCODE -ne 0) { throw "gh release create failed" }
    Write-Host "Published $tag on $Repo"
} else {
    Write-Host ""
    Write-Host "Publish manually (tag $tag):"
    if ($Repo) {
        $preArg = if ($Version -match "-") { " --prerelease" } else { "" }
        Write-Host "  gh release create $tag `"$setupOut`" `"$signatureOut`" `"$sourceOut`" `"$sourceHashOut`" --repo $Repo --title `"$Title`" --notes-file `"$notesPath`"$preArg"
    } else {
        Write-Host "  1. Create the repository release with tag $tag"
        Write-Host "  2. Upload $([System.IO.Path]::GetFileName($setupOut)) as the setup asset"
        Write-Host "  3. Upload $([System.IO.Path]::GetFileName($signatureOut)) as the signature asset"
        Write-Host "  4. Upload $([System.IO.Path]::GetFileName($sourceOut)) and its .sha256 sidecar as the corresponding source"
        Write-Host "  5. Set general.update_repo to owner/name in Settings > Advanced > Updates"
    }
    if ($Repo) {
        Write-Host ""
        Write-Host "Then set general.update_repo to '$Repo' (Settings > Advanced > Updates)."
    }
}
