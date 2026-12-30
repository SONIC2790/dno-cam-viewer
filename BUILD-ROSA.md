# Сборка DNO.CAM Viewer 1.7.14 для ROSA / МОС 12

Выпускаются два RPM: dnocam-viewer и dnocam-viewer-recorder 1.7.14-2. Первый включает ограниченный FFmpeg 6.1.2 ABI60 с патчами RTSP playback_clock и hardware probe, второй зависит от него. При обновлении те же имена, настройки /var/lib/dnocam-recorder, служба dnocam-recorder.service.

Установите пакеты разработки Qt5, cmake, gcc-c++, make, rpm-build, tar, xz, patch, pkgconfig и SDK MediaSDK/MFX, ffnvcodec, libva, libdrm, vdpau, gnutls из проверенных репозиториев ROSA 2021.1. Точные исходники FFmpeg и зависимости/лицензии в DNO.CAM-1.7.14-ROSA-Third-Party-Source.zip. Не используйте полный системный FFmpeg для распространяемой сборки.

    FFMPEG_TARBALL=/path/ffmpeg-6.1.2.tar.xz PREFIX="$HOME/dnocam-ffmpeg6-restricted" WORK="$HOME/dnocam-ffmpeg6-build" bash packaging/build-rosa-embedded-ffmpeg6.sh
    EMBEDDED_FFMPEG_PREFIX="$HOME/dnocam-ffmpeg6-restricted" GO2RTC_BINARY=/path/go2rtc_linux_amd64 bash packaging/build-rpm-production.sh

Проверка после установки:

    dnocam-viewer --codec-runtime

Внешний ABI60 runtime только для независимого пользовательского запуска через DNO_CAM_EXTERNAL_FFMPEG. Сборка не скачивает codec DLL или проприетарный драйвер. [Установка и ограничения](releases/1.7.14/ROSA-INSTALL-RU.md).
