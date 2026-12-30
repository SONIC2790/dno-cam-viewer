# DNO.CAM 1.7.14-2  для ROSA / МОС 12
Производственный релиз 1.7.14-2, обновляется поверх 1.7.13 с сохранением стандартных настроек.
## Установка и запуск
    sudo dnf install ./dnocam-viewer-1.7.14-2-rosa2021.1.x86_64.rpm ./dnocam-viewer-recorder-1.7.14-2-rosa2021.1.x86_64.rpm
    dnocam-viewer
    dnocam-viewer --codec-runtime
FFmpeg 6.1.2 ABI60 со встроенным патчем RTSP playback_clock, Go relay и Intel MediaSDK dispatcher уже внутри. Стандартные библиотеки ROSA (Qt, графика, TLS) устанавливает dnf. Без загрузок кодеков. Recorder по умолчанию отдельно не запускается.
Встроенное чтение/запись исходных H264/HEVC/AAC, G711/PCM, MJPEG; H264/HEVC аппаратные CUVID/QSV/V4L2 требуют подходящего GPU и системного драйвера. Native H264/HEVC/AAC encoder/decoder в распространяемом FFmpeg отключены. Нативное VAAPI декодирование зависит от native decoder и доступно только при поддержке выбранного внешнего runtime. Нельзя обещать отображение всех H264/H265 потоков на старом ПК без совместимого GPU. AAC-декодирование также требует подходящего отдельно полученного runtime.
## Необязательный внешний FFmpeg
    DNO_CAM_EXTERNAL_FFMPEG="$HOME/ffmpeg6/lib" dnocam-viewer
Требуются пять совместимых библиотек: libavcodec.so.60, libavformat.so.60, libavutil.so.58, libswscale.so.7, libswresample.so.4. Для TIANDY необходим playback_clock. ABI58 из FFmpeg 4.4.9 несовместим; смешивание библиотек запрещено. Приложение ничего не скачивает и не устанавливает автоматически. Лицензионные и патентные условия внешнего runtime пользователь проверяет отдельно.
## Recorder (необязательно)
    sudo systemctl enable --now dnocam-recorder.service
По умолчанию использует встроенный runtime. Внешний указывается через DNO_CAM_EXTERNAL_FFMPEG в /etc/sysconfig/dnocam-recorder при необходимости.
## Проверено
Официальная ROSA Fresh 12.5.1 rootfs, настоящее МОС Desktop 12; GUI без внешнего FFmpeg, 4 параллельных packet remux, запись двух синтетических H264/HEVC RTSP-потоков, G711, TIANDY transport 13/13, full external TIANDY 13/13, H264/HEVC/AAC decode. Не проверены реальные камеры/регистратор и аппаратные GPU. Установка тестировалась извлечением RPM, без изменения установленной системы. rpmlint 0 errors/8 warnings. Источники, конфигурация, патчи и notices: third-party-sources/DNO.CAM-1.7.14-ROSA-Third-Party-Source.zip. Не является юридическим заключением о патентах.
