<#
.SYNOPSIS
    Build always-on for x64 and ARM64 — MSIX (Store) + Portable.
.DESCRIPTION
    1. Builds CMake release for each architecture
    2. Packages MSIX for each architecture
    3. Creates MSIX bundle (.msixbundle) combining both
    4. Creates portable ZIP for each architecture
.PARAMETER Arch
    Target architecture: x64, arm64, or all (default: all)
.PARAMETER SkipMsix
    Skip MSIX packaging (only build portable)
.PARAMETER StoreIdentity
    Store identity name from Partner Center (e.g. "12345CompanyName.always-on")
.PARAMETER StorePublisher
    Store publisher from Partner Center (e.g. "CN=XXXXXXXX-XXXX-XXXX-XXXX-XXXXXXXXXXXX")
.PARAMETER PublisherDisplayName
    Publisher display name (e.g. "Your Name")
#>
param(
    [ValidateSet("x64", "arm64", "all")]
    [string]$Arch = "all",
    [switch]$SkipMsix,
    [string]$StoreIdentity,
    [string]$StorePublisher,
    [string]$PublisherDisplayName
)

$ErrorActionPreference = "Stop"
$ProjectRoot = $PSScriptRoot

# Load build config (publisher identity etc.)
$configPath = Join-Path $ProjectRoot "build.config.ps1"
if (Test-Path $configPath) {
    . $configPath
}

# Validate required params for MSIX
if (-not $SkipMsix) {
    if ($PSBoundParameters.ContainsKey('StoreIdentity'))        { <# already set #> }
    elseif ($StoreIdentity)        { <# loaded from config #> }
    else { Write-Error "StoreIdentity not set. Create build.config.ps1 from build.config.example.ps1"; exit 1 }

    if ($PSBoundParameters.ContainsKey('StorePublisher'))       { <# already set #> }
    elseif ($StorePublisher)       { <# loaded from config #> }
    else { Write-Error "StorePublisher not set. Create build.config.ps1 from build.config.example.ps1"; exit 1 }

    if ($PSBoundParameters.ContainsKey('PublisherDisplayName')) { <# already set #> }
    elseif ($PublisherDisplayName) { <# loaded from config #> }
    else { Write-Error "PublisherDisplayName not set. Create build.config.ps1 from build.config.example.ps1"; exit 1 }
}

$OutDir  = Join-Path $ProjectRoot "release"
$MsixDir = Join-Path $ProjectRoot "msix"

# Read version from CMakeLists.txt
$cmakeContent = Get-Content (Join-Path $ProjectRoot "CMakeLists.txt") -Raw
if ($cmakeContent -match 'project\(always-on\s+VERSION\s+(\d+\.\d+\.\d+)') {
    $Version = $Matches[1]
} else {
    $Version = "0.1.0"
}
$MsixVersion = "$Version.0"  # MSIX requires 4-part version

# Find CMake
$cmakeExe = Get-Command cmake -ErrorAction SilentlyContinue
if (-not $cmakeExe) {
    $vsPath = Get-ChildItem "C:\Program Files\Microsoft Visual Studio\*\*\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" -ErrorAction SilentlyContinue | Select-Object -Last 1
    if ($vsPath) {
        $env:PATH += ";$($vsPath.DirectoryName)"
    } else {
        Write-Error "cmake.exe not found. Install CMake or Visual Studio with C++ workload."
        exit 1
    }
}

# Windows SDK tools
$SdkBin = Get-ChildItem "C:\Program Files (x86)\Windows Kits\10\bin\10.*" -Directory | Sort-Object Name | Select-Object -Last 1
if (-not $SkipMsix) {
    $MakeAppx = Join-Path $SdkBin.FullName "x64\makeappx.exe"
    $MakePri  = Join-Path $SdkBin.FullName "x64\makepri.exe"
    if (-not (Test-Path $MakeAppx)) {
        Write-Error "makeappx.exe not found. Install Windows SDK."
        exit 1
    }
}

$targets = @{
    "x64"   = @{ cmakeArch = "x64";   msixArch = "x64" }
    "arm64" = @{ cmakeArch = "ARM64"; msixArch = "arm64" }
}

$archList = if ($Arch -eq "all") { @("x64", "arm64") } else { @($Arch) }

# ============================================================
# Build via CMake
# ============================================================
function Build-CMake {
    param([string]$ArchName)
    $t = $targets[$ArchName]
    $buildDir = Join-Path $ProjectRoot "build-$ArchName"

    Write-Host "`n=== Building release for $ArchName ===" -ForegroundColor Cyan

    cmake -S $ProjectRoot -B $buildDir -A $t.cmakeArch 2>&1 | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "CMake configure failed for $ArchName" }

    cmake --build $buildDir --config Release 2>&1 | Out-Host
    if ($LASTEXITCODE -ne 0) { throw "CMake build failed for $ArchName" }

    $exe = Join-Path $buildDir "Release\always-on.exe"
    if (-not (Test-Path $exe)) { throw "Built executable not found at $exe" }
    return $exe
}

# ============================================================
# Portable ZIP
# ============================================================
function New-Portable {
    param([string]$ArchName, [string]$ExePath)
    Write-Host "`n=== Creating portable ZIP for $ArchName ===" -ForegroundColor Cyan

    $portableDir = Join-Path $OutDir "portable-$ArchName"
    if (Test-Path $portableDir) { Remove-Item $portableDir -Recurse -Force }
    New-Item -ItemType Directory -Path $portableDir -Force | Out-Null

    Copy-Item $ExePath $portableDir

    $zipPath = Join-Path $OutDir "always-on-$Version-$ArchName-portable.zip"
    if (Test-Path $zipPath) { Remove-Item $zipPath -Force }
    Compress-Archive -Path "$portableDir\*" -DestinationPath $zipPath -Force
    Remove-Item $portableDir -Recurse -Force

    Write-Host "  -> $zipPath" -ForegroundColor Green
    return $zipPath
}

# ============================================================
# MSIX
# ============================================================
function New-Msix {
    param([string]$ArchName, [string]$ExePath)
    Write-Host "`n=== Creating MSIX for $ArchName ===" -ForegroundColor Cyan

    $stageDir = Join-Path $OutDir "msix-stage-$ArchName"
    if (Test-Path $stageDir) { Remove-Item $stageDir -Recurse -Force }
    New-Item -ItemType Directory -Path $stageDir -Force | Out-Null
    New-Item -ItemType Directory -Path (Join-Path $stageDir "Assets") -Force | Out-Null

    # Copy exe
    Copy-Item $ExePath $stageDir

    # Copy MSIX assets
    Copy-Item (Join-Path $MsixDir "Assets\*") (Join-Path $stageDir "Assets") -Force

    # Generate AppxManifest from template
    $manifest = Get-Content (Join-Path $MsixDir "AppxManifest.xml") -Raw
    $manifest = $manifest -replace 'PLACEHOLDER_IDENTITY', $StoreIdentity
    $manifest = $manifest -replace 'PLACEHOLDER_PUBLISHER_DISPLAY_NAME', $PublisherDisplayName
    $manifest = $manifest -replace 'PLACEHOLDER_PUBLISHER', $StorePublisher
    $manifest = $manifest -replace 'PLACEHOLDER_VERSION', $MsixVersion
    $manifest = $manifest -replace 'PLACEHOLDER_ARCH', $targets[$ArchName].msixArch
    Set-Content (Join-Path $stageDir "AppxManifest.xml") $manifest -Encoding UTF8

    # Generate resources.pri
    Push-Location $stageDir
    try {
        & $MakePri createconfig /cf priconfig.xml /dq en-US /o 2>&1 | Out-Null
        & $MakePri new /pr . /cf priconfig.xml /of resources.pri /o 2>&1 | Out-Null
        Remove-Item priconfig.xml -ErrorAction SilentlyContinue
    }
    finally { Pop-Location }

    # Package MSIX
    $msixPath = Join-Path $OutDir "always-on-$Version-$ArchName.msix"
    if (Test-Path $msixPath) { Remove-Item $msixPath -Force }
    & $MakeAppx pack /d $stageDir /p $msixPath /o 2>&1 | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "makeappx pack failed for $ArchName" }

    Remove-Item $stageDir -Recurse -Force
    Write-Host "  -> $msixPath" -ForegroundColor Green
    return $msixPath
}

# ============================================================
# MSIX Bundle
# ============================================================
function New-MsixBundle {
    param([string[]]$MsixFiles)
    Write-Host "`n=== Creating MSIX Bundle ===" -ForegroundColor Cyan

    $bundlePath = Join-Path $OutDir "always-on-$Version.msixbundle"
    if (Test-Path $bundlePath) { Remove-Item $bundlePath -Force }

    $inputDir = Join-Path $OutDir "bundle-input"
    if (Test-Path $inputDir) { Remove-Item $inputDir -Recurse -Force }
    New-Item -ItemType Directory -Path $inputDir -Force | Out-Null

    foreach ($f in $MsixFiles) { Copy-Item $f $inputDir }

    & $MakeAppx bundle /d $inputDir /p $bundlePath /o 2>&1 | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "makeappx bundle failed" }

    Remove-Item $inputDir -Recurse -Force
    Write-Host "  -> $bundlePath" -ForegroundColor Green
    return $bundlePath
}

# ============================================================
# Main
# ============================================================
Write-Host "always-on Build Script" -ForegroundColor Yellow
Write-Host "Version: $Version | Architectures: $($archList -join ', ')" -ForegroundColor Yellow

if (-not (Test-Path $OutDir)) { New-Item -ItemType Directory -Path $OutDir -Force | Out-Null }

$msixFiles = @()

foreach ($arch in $archList) {
    $exe = Build-CMake -ArchName $arch
    New-Portable -ArchName $arch -ExePath $exe

    if (-not $SkipMsix) {
        $msix = New-Msix -ArchName $arch -ExePath $exe
        $msixFiles += $msix
    }
}

if (-not $SkipMsix -and $msixFiles.Count -gt 1) {
    New-MsixBundle -MsixFiles $msixFiles
}

Write-Host "`n=== Build Complete ===" -ForegroundColor Green
Write-Host "Output directory: $OutDir"
Get-ChildItem $OutDir -File | ForEach-Object {
    $sizeMB = [math]::Round($_.Length / 1MB, 2)
    Write-Host "  $($_.Name) ($sizeMB MB)"
}
