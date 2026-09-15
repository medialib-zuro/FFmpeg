@echo off
chcp 65001 >nul 2>&1
echo.
echo ================================================
echo   FFmpeg Windows Build Script
echo   Target: ffmpeg.exe + ffplay.exe + ffprobe.exe
echo ================================================
echo.

set "SCRIPT_DIR=%~dp0"
set "PS_SCRIPT=%SCRIPT_DIR%build_ffmpeg.ps1"

if not exist "%PS_SCRIPT%" (
    echo [ERROR] build_ffmpeg.ps1 not found
    pause
    exit /b 1
)

powershell -ExecutionPolicy Bypass -File "%PS_SCRIPT%" %*

if %ERRORLEVEL% NEQ 0 (
    echo.
    echo [ERROR] Build failed, exit code: %ERRORLEVEL%
    pause
    exit /b %ERRORLEVEL%
)

echo.
echo Build completed!
pause