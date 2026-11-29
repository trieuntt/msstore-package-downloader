@echo off
setlocal
cd /d "%~dp0"

if not exist "dist\MSStoreDownloader.exe" (
    echo [*] Executable not found. Building Release binary first...
    call build.bat
    if errorlevel 1 (
        pause
        exit /b 1
    )
)

start "" "%~dp0dist\MSStoreDownloader.exe"
