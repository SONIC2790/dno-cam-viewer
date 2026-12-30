@echo off
rem Build the Windows installer (Inno Setup 6). Run build-win.bat first: the installer packs the dist\ folder.
rem Result: dist-installer\DNO.CAM-Viewer-Setup-<version>.exe
setlocal
if "%DEV%"=="" set DEV=D:\DEV
set ISCC=%DEV%\InnoSetup\ISCC.exe
if not exist "%ISCC%" set ISCC=%ProgramFiles(x86)%\Inno Setup 6\ISCC.exe
if not exist "%ISCC%" (
  echo Inno Setup 6 not found: install it to %DEV%\InnoSetup
  exit /b 1
)
if not exist "%~dp0..\..\dist\DNO.CAM Viewer.exe" (
  echo dist\DNO.CAM Viewer.exe not found: run build-win.bat first
  exit /b 1
)
if /I "%~1"=="bundled" (
 echo Vendor SDK binaries are not included in the distributable package.
 exit /b 1
)
"%ISCC%" /Q "%~dp0dnocam-viewer.iss" || exit /b 1
echo.
echo Done:
dir /b "%~dp0..\..\dist-installer\*.exe"
