# DNO.CAM Viewer / Recorder 1.7.14 — проверка релиза 2026-12-30

Проверенная codec-preview сборка переведена в production: восстановлены стандартные AppId, QSettings CamViewer, имена сервисов и каталоги Recorder/Records, стандартные порты 8095/8088, launcher и desktop icon. На ПК и VM приложение не устанавливалось, настройки и файлы пользователя не изменялись. Пользователь подтвердил работу предыдущей codec-preview версии на своём оборудовании.

## Windows
- Сборка Viewer и Recorder выполнена MinGW 8.1 / Qt 5.15.2; версия 1.7.14.
- Штатный Inno Setup с прежним AppId и Program Files; установка Recorder опциональна. Извлечённый Setup: бинарные файлы совпадают с ZIP; ZIP 7-Zip test OK.
- Production GUI запущен с отдельным профилем, API Recorder /api/ping version 1.7.14, setup:true. Установка службы не выполнялась.
- FFmpeg ABI 61/61/59: native H264, HEVC, AAC/AAC_FIXED/AAC_LATM и native AAC encoder отсутствуют; MF wrappers, CUVID, QSV, G711, MJPEG и RTSP playback_clock доступны.
- Предыдущая preview проверка: 7 decode tests, 8 simultaneous synthetic, TIANDY 13/13. Production использует те же verified third-party binaries.
- Cisco DLL не включена. Опциональный прямой download по явному согласию и проверке pinned SHA256; системный HEVC может требовать отдельную лицензию.

## ROSA / МОС Desktop 12
- Production два RPM built on actual MOS12 (rosa2021.1 x86_64, GCC 11.4, Qt 5.15.10). Использованы точные ранее проверенные FFmpeg 6.1.2 ABI60 restricted libs из -2 preview, отдельный SDK только для сборки. Пакеты digest OK, rpmlint 0 errors/8 warnings.
- Оба production launchers выбрали встроенный runtime; независимо выбранный ABI60 тоже работает. GUI smoke OK. Embedded probe: пять native decoders отсутствуют, native AAC encoder отсутствует, шесть H264/HEVC CUVID/QSV/V4L2 wrappers присутствуют; LGPL, playback_clock.
- TIANDY transport 13/13; H264/AAC remux 75+142 packets, HEVC/G711 75+24; G711 decoded 24 frames/24000 samples. Production Recorder: два синтетических RTSP H264/HEVC потока записаны одновременно в MKV, по 262144 bytes и 38 compressed packets проверено. External fallback TIANDY 13/13 с декодированием.
- Предыдущий preview проверен с 4 параллельными remux и external H264/HEVC/AAC decode. Пользователь отдельно подтвердил работу программы.
- Реальные GPU/камеры не тестировались в этом цикле, поддержка драйверов зависит от оборудования. Нативное VAAPI/CPU H264/H265/AAC требует подходящего отдельно полученного runtime, когда embedded hardware paths недоступны.

## Лицензии
Полные тексты лицензий включены, соответствующие исходники/сборочные конфигурации опубликованы в third-party-sources. Qt/Mesa exact build provenance remains caveat from 1.7.13 compliance review; runtime bytes unchanged. No vendor SDK DLLs or Cisco binary. No legal assurance of worldwide patent clearance; codec licensing is separate from LGPL. Действующие записи SHA256 приложены.
