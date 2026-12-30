# Имитаторы устройств и прогон программы по ним

`emu.py` (только стандартная библиотека Python) поднимает виртуальные камеры и регистраторы на адресах 127.0.0.x
со стандартными портами: Hikvision (ISAPI, поиск архива, alertStream, PTZ, InputProxy), XMeye (DVRIP 34567: вход,
SystemInfo, OPFileQuery, воспроизведение), ONVIF (Device/Media/Search Profile G/Events PullPoint/PTZ, WS-Security)
в вариантах Uniview, TP-Link VIGI NVR, TVT, Milesight, Hanwha, камера с ONVIF на 8899, Raysharp без API,
и RTSP-серверы с адресами всех профилей программы (Digest, TCP и UDP, H.264). Логин admin / Test12345.

1. Тестовое видео:
   `ffmpeg -f lavfi -i testsrc2=size=640x360:rate=25 -t 8 -c:v libx264 -profile:v main -bf 0 -g 25 -x264-params aud=1 -bsf:v h264_mp4toannexb -f h264 test.h264`
2. `python emu.py` — журнал запросов в emu.log.
3. `devtest` (CMake, Qt 5.15 + FFmpeg из D:\DEV): автоопределение, видео TCP/UDP, архив (поиск и воспроизведение),
   PTZ, события по всем устройствам. Аргументы: последняя часть адреса (`11`), `nokey` (сторож первого кадра),
   `11names` (имена каналов NVR). `DEVTEST_PASS=wrong` — проверка неверного пароля.
   Запускать с `CAMVIEWER_CONFIG_DIR=<пустая папка>` и `QT_QPA_PLATFORM=offscreen`.
   `url <адрес> [файл]` — проверка, замер и 10 с декодирования одного адреса со звуком (с файлом — ещё и ручная запись).
   `fp <адрес>` — определение производителя по HTTP, как в «Поиске камер»; `aud <адрес видео>` — поиск звука HTTP
   у MJPEG-камеры и время поиска; `info <файл>` — дорожки файла записи и их длительность.
- `mjpeg_emu.py` — старая HTTP-камера с MJPEG без RTSP/ONVIF (TRENDnet TV-IP121W и подобные), 127.0.0.21:80,
  admin / Test12345 (Basic). `?b=dash`, `?b=nocrlf` — варианты границы кадров у разных прошивок.
  Звук — `/cgi/audio/audio.cgi` (WAV PCM 8 кГц, тон 440 Гц); третий аргумент (через запятую): `wav0` — размер данных 0 в заголовке, `page` — звук по `/cgi/sound/live.cgi?ch=1`, адрес только на странице просмотра; `mp` / `mpnolen` / `mpwav` — звук кусками multipart (μ-law с длиной части, без длины, WAV в каждой части) (`devtest aud <адрес>` показывает, что ответил каждый адрес).

Имитаторы написаны по документации и открытым описаниям протоколов — живые устройства они не заменяют.
