<#
.SYNOPSIS
    FFmpeg Windows one-click build script (PowerShell launcher)
    Launches the bash build script in MSYS2 MINGW64 environment
#>

param(
    [string]$Msys2Dir = "C:\msys64",
    [switch]$InstallMsys2,
    [int]$Jobs = 0
)

$ErrorActionPreference = "Continue"

$FFmpegSourceDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$bashExe = Join-Path $Msys2Dir "usr\bin\bash.exe"

# Step 1: Install MSYS2 if needed
if (-not (Test-Path $bashExe)) {
    if ($InstallMsys2) {
        Write-Host "[INFO] Downloading MSYS2..." -ForegroundColor Green
        $Msys2Url = "https://repo.msys2.org/distrib/x86_64/msys2-x86_64-20260611.exe"
        $installerPath = Join-Path $env:TEMP "msys2_installer.exe"
        Invoke-WebRequest -Uri $Msys2Url -OutFile $installerPath -UseBasicParsing
        Write-Host "[INFO] Installing MSYS2 to $Msys2Dir ..." -ForegroundColor Green
        Start-Process -FilePath $installerPath -ArgumentList "install", "--root", $Msys2Dir -NoNewWindow -Wait
        Write-Host "[INFO] MSYS2 installed." -ForegroundColor Green
    } else {
        Write-Host "[ERROR] MSYS2 not found at $Msys2Dir . Run with -InstallMsys2 or install MSYS2 manually." -ForegroundColor Red
        exit 1
    }
}

# Step 2: Run the bash build script in MINGW64 environment
$buildScript = Join-Path $FFmpegSourceDir "build_ffmpeg.sh"
$buildScriptMsys = $buildScript -replace '\\', '/'

Write-Host ""
Write-Host "[INFO] Launching build in MSYS2 MINGW64 environment..." -ForegroundColor Green
Write-Host "[INFO] Build script: $buildScript" -ForegroundColor Green
Write-Host ""

$env:MSYSTEM = "MINGW64"
& $bashExe --login -c "bash $buildScriptMsys"