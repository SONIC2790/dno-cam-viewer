@echo off
rem Build DNO.CAM Viewer for Windows (Qt 5.15.2 MinGW 8.1 + FFmpeg). Result: dist\DNO.CAM Viewer.exe with all DLLs.
setlocal
if "%DEV%"=="" set DEV=D:\DEV
set QTDIR=%DEV%\Qt\5.15.2\mingw81_64
set MINGW=%DEV%\Qt\Tools\mingw810_64
rem FFmpeg 7.1 LGPL, own build for Windows 7+ (packaging/windows/build-ffmpeg.sh). BtbN builds need Windows 10 1607+.
if "%FFMPEG%"=="" (
  echo Set FFMPEG to the verified restricted LGPL FFmpeg 7.1.2 SDK.
  exit /b 1
)
if not exist "%FFMPEG%\config_components.h" exit /b 1
for %%C in (H264 HEVC AAC AAC_FIXED AAC_LATM) do (
  findstr /C:"#define CONFIG_%%C_DECODER 0" "%FFMPEG%\config_components.h" >nul || exit /b 1
)
findstr /C:"#define CONFIG_AAC_ENCODER 0" "%FFMPEG%\config_components.h" >nul || exit /b 1
if "%GO2RTC_BINARY%"=="" exit /b 1
set PATH=%MINGW%\bin;%QTDIR%\bin;%DEV%\tools\Scripts;%PATH%
set BUILD=%DEV%\build\camviewer

rem MinGW 8.1 cannot open files in non-ASCII paths: build through an ASCII junction to this folder
set SRC=%DEV%\src\camviewer
if not exist "%DEV%\src" mkdir "%DEV%\src"
if not exist "%SRC%" mklink /J "%SRC%" "%~dp0." >nul

cmake -S "%SRC%" -B "%BUILD%" -G Ninja -DCMAKE_BUILD_TYPE=Release ^
  -DCMAKE_PREFIX_PATH="%QTDIR%" -DFFMPEG_ROOT="%FFMPEG%" || exit /b 1
cmake --build "%BUILD%" || exit /b 1

set DIST=%SRC%\dist
if not exist "%DIST%" mkdir "%DIST%"
del /q "%DIST%\camviewer.exe" 2>nul
copy /y "%BUILD%\DNO.CAM Viewer.exe" "%DIST%\" >nul
for %%B in (32 64) do copy /y "%BUILD%\dnocam-hik%%B.exe" "%DIST%\" >nul || exit /b 1
copy /y "%BUILD%\dnocam-dahua32.exe" "%DIST%\" >nul || exit /b 1
copy /y "%BUILD%\dnocam-recorder.exe" "%DIST%\" >nul
rem Only the FFmpeg libraries the app uses (no avfilter/avdevice); other FFmpeg versions are removed first
for %%L in (avcodec avformat avutil swscale swresample) do del /q "%DIST%\%%L-*.dll" 2>nul
for %%L in (avcodec avformat avutil swscale swresample) do copy /y "%FFMPEG%\bin\%%L-*.dll" "%DIST%\" >nul
del /q "%DIST%\avfilter-*.dll" "%DIST%\avdevice-*.dll" 2>nul
windeployqt --no-translations --no-system-d3d-compiler --no-quick-import "%DIST%\DNO.CAM Viewer.exe" >nul || exit /b 1
rem Russian translation of standard Qt dialogs and buttons (Yes/No/Cancel etc.)
if not exist "%DIST%\translations" mkdir "%DIST%\translations"
for %%T in (qtbase_ru qtmultimedia_ru) do copy /y "%QTDIR%\translations\%%T.qm" "%DIST%\translations\" >nul
rem Third-party licenses (FFmpeg LGPL 2.1, Qt LGPL 3, runtime)
if not exist "%DIST%\licenses" mkdir "%DIST%\licenses"
copy /y "%SRC%\packaging\licenses\*.txt" "%DIST%\licenses\" >nul
copy /y "%FFMPEG%\bin\libvpl.dll" "%DIST%\" >nul || exit /b 1
if not exist "%DIST%\go2rtc" mkdir "%DIST%\go2rtc"
copy /y "%GO2RTC_BINARY%" "%DIST%\go2rtc\go2rtc_windows_amd64.exe" >nul || exit /b 1
copy /y "%SRC%\packaging\windows\Enable-CiscoCodec.ps1" "%DIST%\" >nul
copy /y "%SRC%\packaging\windows\Run-ExternalRuntime.ps1" "%DIST%\" >nul
copy /y "%SRC%\packaging\windows\README-CODECS.txt" "%DIST%\" >nul
gcc -I"%FFMPEG%\include" "%SRC%\packaging\windows\codec-test.c" -L"%FFMPEG%\lib" -lavformat -lavcodec -lavutil -lswscale -lswresample -o "%DIST%\codec-test.exe" || exit /b 1
echo.
echo Done: %DIST%\DNO.CAM Viewer.exe
