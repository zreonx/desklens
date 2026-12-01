param(
    [ValidateSet("Release", "Debug")]
    [string]$Configuration = "Release",
    [string]$PackageOutDir = "",
    [string]$CertThumbprint = "",
    [switch]$CreateWhqlCab
)

$ErrorActionPreference = "Stop"

$Root = Split-Path -Parent $MyInvocation.MyCommand.Path
$RepoRoot = Resolve-Path (Join-Path $Root "..\..\..")
if (-not $PackageOutDir) {
    $PackageOutDir = Join-Path $RepoRoot "apps\desktop\src-tauri\resources\mic-driver"
}

function Find-MsBuild {
    $candidates = @(
        "C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\amd64\MSBuild.exe",
        "C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\amd64\MSBuild.exe",
        "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\amd64\MSBuild.exe"
    )
    foreach ($c in $candidates) {
        if (Test-Path $c) { return $c }
    }
    $cmd = Get-Command msbuild.exe -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    return $null
}

function Find-WdkKitRoot {
    $kitRoot = "C:\Program Files (x86)\Windows Kits\10\Include"
    if (-not (Test-Path $kitRoot)) { return $null }
    $dirs = Get-ChildItem $kitRoot -Directory | Sort-Object Name -Descending
    foreach ($d in $dirs) {
        if (Test-Path (Join-Path $d.FullName "km\portcls.h")) {
            return $d.Name
        }
    }
    return $null
}

$wdkVersion = Find-WdkKitRoot
if (-not $wdkVersion) {
    throw @"
Windows Driver Kit (WDK 10/11) kernel headers (km\portcls.h) were not found on this machine.
Install WDK 11 via:
  winget install --id Microsoft.WindowsWDK.10.0.26100.6584
and rerun build-driver.ps1.
See native\windows\virtual-mic\README.md for test-signing vs Microsoft WHQL attestation signing steps.
"@
}

$msbuild = Find-MsBuild
if (-not $msbuild) {
    throw "MSBuild.exe not found. Install Visual Studio Build Tools with C++ and WDK integration."
}

Write-Host "Building desklens_mic.sys ($Configuration|x64, WDK $wdkVersion)..."
& $msbuild (Join-Path $Root "desklens_mic.vcxproj") `
    /p:Configuration=$Configuration `
    /p:Platform=x64 `
    /m

if ($LASTEXITCODE -ne 0) {
    throw "MSBuild failed with exit code $LASTEXITCODE"
}

$buildOut = Join-Path $Root "build\$Configuration\x64"
$sysFile = Join-Path $buildOut "desklens_mic.sys"
$infFile = Join-Path $Root "inf\desklens_mic.inf"
$catFile = Join-Path $buildOut "desklens_mic.cat"

if (-not (Test-Path $sysFile)) {
    throw "Expected driver binary not found at $sysFile"
}

New-Item -ItemType Directory -Force -Path $PackageOutDir | Out-Null
Copy-Item $sysFile (Join-Path $PackageOutDir "desklens_mic.sys") -Force
Copy-Item $infFile (Join-Path $PackageOutDir "desklens_mic.inf") -Force
if (Test-Path $catFile) {
    Copy-Item $catFile (Join-Path $PackageOutDir "desklens_mic.cat") -Force
}

$installerExe = Join-Path $Root "installer\build\desklens_mic_install.exe"
if (Test-Path $installerExe) {
    $resourcesDir = Join-Path $RepoRoot "apps\desktop\src-tauri\resources"
    New-Item -ItemType Directory -Force -Path $resourcesDir | Out-Null
    Copy-Item $installerExe (Join-Path $resourcesDir "desklens_mic_install.exe") -Force
}

if ($CertThumbprint) {
    $signtool = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\bin" -Recurse -Filter "signtool.exe" -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match "\\x64\\" } |
        Select-Object -First 1 -ExpandProperty FullName
    if (-not $signtool) {
        throw "signtool.exe not found for signing."
    }
    & $signtool sign /fd SHA256 /sha1 $CertThumbprint /tr http://timestamp.digicert.com /td SHA256 (Join-Path $PackageOutDir "desklens_mic.sys")
    if (Test-Path (Join-Path $PackageOutDir "desklens_mic.cat")) {
        & $signtool sign /fd SHA256 /sha1 $CertThumbprint /tr http://timestamp.digicert.com /td SHA256 (Join-Path $PackageOutDir "desklens_mic.cat")
    }
}

if ($CreateWhqlCab) {
    $ddfPath = Join-Path $Root "build\desklens_mic_whql.ddf"
    $cabOutDir = Join-Path $Root "build"
    New-Item -ItemType Directory -Force -Path $cabOutDir | Out-Null
    $ddf = @"
.OPTION EXPLICIT
.Set CabinetNameTemplate=desklens_mic_whql.cab
.Set DiskDirectoryTemplate=$cabOutDir
.Set CompressionType=MSZIP
.Set Cabinet=ON
.Set Compress=ON
"$(Join-Path $PackageOutDir 'desklens_mic.sys')"
"$(Join-Path $PackageOutDir 'desklens_mic.inf')"
"@
    Set-Content -Path $ddfPath -Value $ddf -Encoding ASCII
    Push-Location $cabOutDir
    try {
        & makecab.exe /F $ddfPath
        if ($LASTEXITCODE -ne 0) {
            throw "makecab.exe failed with exit code $LASTEXITCODE"
        }
    } finally {
        Pop-Location
    }
    Write-Host "Created WHQL attestation submission cabinet: $(Join-Path $cabOutDir 'desklens_mic_whql.cab')"
}

Write-Host "Packaged virtual mic driver files to $PackageOutDir"
