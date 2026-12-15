@echo off
setlocal
cd /d "%~dp0"

if not exist "%~dp0UniversalShapr3DPatcher_noadmin.exe" (
  echo [!] UniversalShapr3DPatcher_noadmin.exe not found.
  echo     Build it first: build_noadmin.bat
  pause
  exit /b 1
)

:menu
cls
echo ============================================
echo   Universal Shapr3D Patcher - plan selection
echo   (no-admin build - no UAC prompt)
echo ============================================
echo   0  Basic / Free
echo   1  Pro
echo   2  Edu
echo   3  Solo
echo   4  Studio
echo   5  Custom Plan
echo ============================================
set "PLAN="
set /p "PLAN=Select a plan [0-5] (Enter = cancel): "
if not defined PLAN goto cancel
if "%PLAN%"=="0" goto run
if "%PLAN%"=="1" goto run
if "%PLAN%"=="2" goto run
if "%PLAN%"=="3" goto run
if "%PLAN%"=="4" goto run
if "%PLAN%"=="5" goto run
echo.
echo [!] Invalid choice.
timeout /t 2 >nul
goto menu

:run
echo.
echo [*] Starting the patcher with plan %PLAN% ...
echo.
"%~dp0UniversalShapr3DPatcher_noadmin.exe" --plan %PLAN%
echo.
echo [*] The patcher has stopped.
pause
exit /b 0

:cancel
echo Cancelled.
timeout /t 1 >nul
exit /b 0
