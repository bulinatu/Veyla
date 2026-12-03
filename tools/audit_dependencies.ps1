# Audits the direct PE import table of every application executable and DLL.
# Reports dependencies that are neither app-local nor present in the Windows
# system directories. API-set contracts are treated as OS components.

param(
    [string]$Package = "dist\Veyla",
    [string]$Dumpbin = ""
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
if (-not [System.IO.Path]::IsPathRooted($Package)) { $Package = Join-Path $root $Package }
if (-not (Test-Path -LiteralPath $Package -PathType Container)) { throw "Package not found: $Package" }
if ([string]::IsNullOrWhiteSpace($Dumpbin)) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = if (Test-Path $vswhere) { (& $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath).Trim() } else { "" }
    if ($vs) {
        $Dumpbin = Get-ChildItem (Join-Path $vs "VC\Tools\MSVC") -Recurse -Filter dumpbin.exe -ErrorAction SilentlyContinue |
            Where-Object { $_.FullName -match 'Hostx64\\x64' } | Select-Object -First 1 -ExpandProperty FullName
    }
    if (-not $Dumpbin) { $Dumpbin = "dumpbin.exe" }
}

$local = @{}
Get-ChildItem -LiteralPath $Package -Recurse -File -Include *.dll,*.exe | ForEach-Object { $local[$_.Name.ToLowerInvariant()] = $true }
$systemDirs = @("$env:WINDIR\System32", "$env:WINDIR\SysWOW64")
$missing = New-Object System.Collections.Generic.List[string]
$files = Get-ChildItem -LiteralPath $Package -Recurse -File -Include *.exe,*.dll | Sort-Object FullName
foreach ($file in $files) {
    $output = & $Dumpbin /nologo /dependents $file.FullName 2>$null
    $deps = $output | Where-Object { $_ -match '^\s+([A-Za-z0-9_.-]+\.dll)\s*$' } | ForEach-Object { $Matches[1] }
    foreach ($dep in $deps) {
        $lower = $dep.ToLowerInvariant()
        if ($lower -like 'api-ms-win-*' -or $lower -like 'ext-ms-*') { continue }
        if ($local.ContainsKey($lower)) { continue }
        $found = $false
        foreach ($dir in $systemDirs) {
            if (Test-Path -LiteralPath (Join-Path $dir $dep) -PathType Leaf) { $found = $true; break }
        }
        if (-not $found) {
            $missing.Add(("{0} -> {1}" -f $file.FullName.Substring($Package.Length).TrimStart('\'), $dep))
        }
    }
}

if ($missing.Count -eq 0) {
    Write-Host "Dependency audit: all direct imports are app-local or Windows system DLLs."
} else {
    Write-Host "Dependency audit found unresolved imports:"
    $missing | Sort-Object -Unique | ForEach-Object { Write-Host "  $_" }
    exit 1
}
Write-Host ("Audited {0} PE files; {1} app-local DLLs." -f $files.Count, $local.Count)
