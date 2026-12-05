@echo off
rem ============================================================
rem  Risen Console Plus (RCP) -- build the plugin, and optionally the tests
rem
rem  Needs zig on PATH: https://ziglang.org/download/
rem    build.bat          -> build\RCP_RisenConsolePlus.asi
rem    build.bat tests    -> also six offline test exes in build\tests
rem ============================================================
setlocal
cd /d "%~dp0.."
if not exist build mkdir build

where zig >nul 2>nul
if errorlevel 1 (
  echo [ERROR] zig was not found on PATH.
  echo         Download it from https://ziglang.org/download/ , unzip it, add it to PATH.
  exit /b 1
)
if not exist src\RisenConsolePlus.c (
  echo [ERROR] src\RisenConsolePlus.c is missing.
  exit /b 1
)
if not exist src\rcp_bus_v2.h (
  echo [ERROR] src\rcp_bus_v2.h is missing.
  exit /b 1
)

echo [build] plugin
zig cc -target x86_64-windows-gnu -shared -Os -fms-extensions -s ^
    -o build\RCP_RisenConsolePlus.asi src\RisenConsolePlus.c ^
    -lkernel32 -luser32 -lwinmm -limm32
if errorlevel 1 exit /b 1

if /i "%~1"=="tests" (
  if not exist build\tests mkdir build\tests
  echo [build] tests
  zig cc -target x86_64-windows-gnu -O2 -fms-extensions -DCONSOLEQOL_TEST ^
      -o build\tests\test_keyparse_plus.exe src\RisenConsolePlus.c ^
      -lkernel32 -luser32 -lwinmm -limm32
  if errorlevel 1 exit /b 1
  zig cc -target x86_64-windows-gnu -O1 -fms-extensions -DCONSOLEQOL_TEST_CAP ^
      -o build\tests\test_cap.exe src\RisenConsolePlus.c ^
      -lkernel32 -luser32 -lwinmm -limm32
  if errorlevel 1 exit /b 1
  zig cc -target x86_64-windows-gnu -O1 -fms-extensions -DCONSOLEQOL_TEST_MAP ^
      -o build\tests\test_map.exe src\RisenConsolePlus.c ^
      -lkernel32 -luser32 -lwinmm -limm32
  if errorlevel 1 exit /b 1
  zig cc -target x86_64-windows-gnu -O1 -fms-extensions -DCONSOLEQOL_TEST_MAPFIX ^
      -o build\tests\test_mapfix.exe src\RisenConsolePlus.c ^
      -lkernel32 -luser32 -lwinmm -limm32
  if errorlevel 1 exit /b 1
  zig cc -target x86_64-windows-gnu -O1 -fms-extensions -DCONSOLEQOL_TEST_FIXMAP ^
      -o build\tests\test_fixmap.exe src\RisenConsolePlus.c ^
      -lkernel32 -luser32 -lwinmm -limm32
  if errorlevel 1 exit /b 1
  zig cc -target x86_64-windows-gnu -O1 -fms-extensions -DCONSOLEQOL_TEST_INI ^
      -o build\tests\test_ini.exe src\RisenConsolePlus.c ^
      -lkernel32 -luser32 -lwinmm -limm32
  if errorlevel 1 exit /b 1
)

echo [ok] build\RCP_RisenConsolePlus.asi
if /i "%~1"=="tests" echo [ok] build\tests\*.exe
endlocal
