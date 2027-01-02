@echo off
setlocal
cd /d "%~dp0"

set "GXX=g++"
set "WINDRES=windres"
where g++ >nul 2>nul
if not errorlevel 1 goto :run
set "GCCDIR="
for /f "delims=" %%i in ('scoop prefix gcc 2^>nul') do set "GCCDIR=%%i"
if defined GCCDIR if exist "%GCCDIR%\bin\g++.exe" set "GXX=%GCCDIR%\bin\g++.exe"
if defined GCCDIR if exist "%GCCDIR%\bin\windres.exe" set "WINDRES=%GCCDIR%\bin\windres.exe"

:run
if not exist bin mkdir bin
if not exist src\app.ico (
  echo Missing src\app.ico - run: node tools\make-icon.js
  exit /b 1
)
"%WINDRES%" --include-dir src -i src\app.rc -O coff -o src\app.res
if errorlevel 1 (
  echo RESOURCE BUILD FAILED
  exit /b 1
)
"%GXX%" -std=c++17 -O2 -Wall -Wextra -DUNICODE -D_UNICODE -DWIN32_LEAN_AND_MEAN -DNOMINMAX ^
  -finput-charset=UTF-8 -fexec-charset=UTF-8 ^
  -municode -mwindows -static -static-libgcc -static-libstdc++ ^
  src\main.cpp src\orca.cpp src\appearance.cpp src\app.res -o bin\OrcaFocusPanel.exe ^
  -lshell32 -luser32 -lgdi32 -ladvapi32 -lgdiplus -lole32 -luuid -lwinhttp -lbcrypt
if errorlevel 1 (
  echo BUILD FAILED
  exit /b 1
)
echo BUILD OK: %~dp0bin\OrcaFocusPanel.exe
