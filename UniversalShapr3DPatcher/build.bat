@echo off
setlocal

set "VCVARS=C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" (
  echo [!] Nie znaleziono vcvars64.bat: "%VCVARS%"
  echo     Ustaw sciezke do Visual Studio 2022.
  exit /b 1
)

call "%VCVARS%" >nul
if errorlevel 1 exit /b 1

cd /d "%~dp0"
echo [*] Budowanie UniversalShapr3DPatcher.exe ...
cl /nologo /EHsc /std:c++17 /O2 /MT /DNDEBUG /W3 ^
   UniversalShapr3DPatcher.cpp ^
   /Fe:UniversalShapr3DPatcher.exe ^
   /link /SUBSYSTEM:CONSOLE /MANIFESTUAC:"level='requireAdministrator' uiAccess='false'"
if errorlevel 1 (
  echo [-] Build failed.
  exit /b 1
)

echo [+] Gotowe: %~dp0UniversalShapr3DPatcher.exe
