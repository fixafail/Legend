@echo off
setlocal
if exist "C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe" (
    set "PATH=C:\Program Files (x86)\Microsoft Visual Studio\Installer;%PATH%"
)
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
if errorlevel 1 (
    echo [FEHLER] vcvars64.bat konnte nicht geladen werden.
    if /i not "%~1"=="--no-pause" pause
    exit /b 1
)

set "PATH=C:\Program Files\CMake\bin;%PATH%"
cd /d "%~dp0"

if not exist "build\build.ninja" (
    echo [INFO] Konfiguriere CMake Ninja Build in "%cd%\build"...
    rem Release with debug information: CMakeLists.txt adds /Z7 and /DEBUG:FULL (the existing build tree is Release too).
    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
    if errorlevel 1 (
        echo [FEHLER] CMake-Konfiguration fehlgeschlagen.
        if /i not "%~1"=="--no-pause" pause
        exit /b 1
    )
)

echo [INFO] Kompiliere aktuellsten Stand von xsx_emulator...
cmake --build build
if errorlevel 1 (
    echo [FEHLER] Build fehlgeschlagen.
    if /i not "%~1"=="--no-pause" pause
    exit /b 1
)

echo [OK] Build erfolgreich: i:\1-gta6xbox\emulator\build\bin\
if /i not "%~1"=="--no-pause" pause
exit /b 0
