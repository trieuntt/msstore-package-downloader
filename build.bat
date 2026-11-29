@echo off
setlocal enabledelayedexpansion
title Build MS Store Downloader (Native C++ Win32)
cd /d "%~dp0"

echo ========================================================
echo   Building MS Store Downloader (Native C++17 / Win32)
echo   Zero external DLL dependencies - Ultra-lightweight EXE
echo ========================================================
echo.

set "VCVARS="
set "CMAKE_GEN="
if not defined VCVARS if exist "%ProgramFiles%\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat" (
    set "VCVARS=%ProgramFiles%\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat"
    set "CMAKE_GEN=Visual Studio 17 2022"
)
if not defined VCVARS if exist "%ProgramFiles%\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat" (
    set "VCVARS=%ProgramFiles%\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat"
    set "CMAKE_GEN=Visual Studio 17 2022"
)
if not defined VCVARS if exist "%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" (
    set "VCVARS=%ProgramFiles%\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
    set "CMAKE_GEN=Visual Studio 17 2022"
)
if not defined VCVARS if exist "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" (
    set "VCVARS=%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
    set "CMAKE_GEN=Visual Studio 17 2022"
)
if not defined VCVARS if exist "%ProgramFiles(x86)%\Microsoft Visual Studio\2019\BuildTools\VC\Auxiliary\Build\vcvars64.bat" (
    set "VCVARS=%ProgramFiles(x86)%\Microsoft Visual Studio\2019\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
    set "CMAKE_GEN=Visual Studio 16 2019"
)

if defined VCVARS (
    echo [*] Using MSVC Toolchain: !VCVARS!
    call "!VCVARS!" >nul 2>&1
    cmake -S . -B build -G "!CMAKE_GEN!" -A x64
    if errorlevel 1 goto :fail
    cmake --build build --config Release --parallel
    if errorlevel 1 goto :fail
    echo.
    echo [*] Running automated C++ test suite...
    build\Release\msstore_tests.exe
    if errorlevel 1 goto :fail
) else (
    where g++ >nul 2>&1
    if errorlevel 1 (
        echo [ERROR] No C++ compiler found. Install Visual Studio 2022 Build Tools or MinGW-w64.
        exit /b 1
    )
    echo [*] Using MinGW-w64 GCC Toolchain...
    cmake -S . -B build -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release
    if errorlevel 1 goto :fail
    cmake --build build --parallel
    if errorlevel 1 goto :fail
    echo.
    echo [*] Running automated C++ test suite...
    build\msstore_tests.exe
    if errorlevel 1 goto :fail
)

echo.
echo ========================================================
echo [OK] Build successful!
echo Output EXE: %~dp0dist\MSStoreDownloader.exe
echo ========================================================
exit /b 0

:fail
echo.
echo [ERROR] Build or tests failed!
exit /b 1
