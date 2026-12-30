cmake_minimum_required(VERSION 3.18)
project(DnoCamViewer VERSION 1.7.14 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

find_package(Qt5 5.15 REQUIRED COMPONENTS Widgets Network Multimedia)
find_package(Threads REQUIRED)

# ---------- FFmpeg ----------
if(WIN32)
    # Путь к FFmpeg (shared-сборка с include/ и lib/): -DFFMPEG_ROOT=D:/DEV/ffmpeg
    set(FFMPEG_ROOT "" CACHE PATH "FFmpeg root (include/, lib/, bin/)")
    find_path(FFMPEG_INCLUDE_DIR libavcodec/avcodec.h HINTS ${FFMPEG_ROOT}/include REQUIRED)
    set(FFMPEG_LIBS)
    foreach(lib avformat avcodec avutil swscale swresample)
        find_library(FFMPEG_${lib}_LIB NAMES ${lib} HINTS ${FFMPEG_ROOT}/lib REQUIRED)
        list(APPEND FFMPEG_LIBS ${FFMPEG_${lib}_LIB})
    endforeach()
    add_library(ffmpeg INTERFACE)
    target_include_directories(ffmpeg INTERFACE ${FFMPEG_INCLUDE_DIR})
    target_link_libraries(ffmpeg INTERFACE ${FFMPEG_LIBS})
else()
    include(GNUInstallDirs)
    # Своя сборка FFmpeg (packaging/build-ffmpeg6.sh), если системная старее 6:
    #   -DFFMPEG_BUNDLE_DIR=$HOME/ffmpeg6 — библиотеки кладутся в пакет (lib64/dnocam-viewer), RPATH на них
    set(FFMPEG_BUNDLE_DIR "" CACHE PATH "Prefix of a private FFmpeg build to link and bundle")
    if(FFMPEG_BUNDLE_DIR)
        set(ENV{PKG_CONFIG_PATH} "${FFMPEG_BUNDLE_DIR}/lib/pkgconfig:${FFMPEG_BUNDLE_DIR}/lib64/pkgconfig:$ENV{PKG_CONFIG_PATH}")
    endif()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswscale libswresample)
    add_library(ffmpeg INTERFACE)
    target_link_libraries(ffmpeg INTERFACE PkgConfig::FFMPEG)
endif()

add_library(dnocam-archive-sdk STATIC src/DnoArchiveSdk.h src/DnoArchiveSdk.cpp)
target_link_libraries(dnocam-archive-sdk PUBLIC Qt5::Core Qt5::Network)

add_executable(camviewer WIN32
    src/main.cpp
    src/Model.h src/Model.cpp
    src/DeviceStore.h src/DeviceStore.cpp
    src/IncidentLog.h src/IncidentLog.cpp
    src/DiskHealth.h src/DiskHealth.cpp
    src/EchdImport.h src/EchdImport.cpp
    src/FrameSource.h src/FrameSource.cpp
    src/HiChip.h src/HiChip.cpp
    src/StreamDecoder.h src/StreamDecoder.cpp
    src/FFCompat.h
    src/StreamManager.h src/StreamManager.cpp
    src/AudioOutput.h src/AudioOutput.cpp
    src/VideoGrid.h src/VideoGrid.cpp
    src/D3DInterop.h src/D3DInterop.cpp
    src/Onvif.h src/Onvif.cpp
    src/DeviceProbe.h src/DeviceProbe.cpp
    src/NetTools.h src/NetTools.cpp
    src/Theme.h src/Theme.cpp
    src/DeviceTree.h src/DeviceTree.cpp
    src/DeviceDialog.h src/DeviceDialog.cpp
    src/XiaomiDialog.h src/XiaomiDialog.cpp
    src/XiaomiBridge.h src/XiaomiBridge.cpp
    src/DevicesPage.h src/DevicesPage.cpp
    src/DiscoveryDialog.h src/DiscoveryDialog.cpp
    src/LanDiscovery.h src/LanDiscovery.cpp
    src/RemoteViewer.cpp src/RemoteViewer.h
    src/RemoteSession.cpp src/RemoteSession.h
    src/MainWindow.h src/MainWindow.cpp
    src/SystemLoad.h src/SystemLoad.cpp
    src/MonitorWindow.h src/MonitorWindow.cpp
    src/Auth.h src/Auth.cpp
    src/Crypto.h src/Crypto.cpp
    src/Trassir.h src/Trassir.cpp
    src/Echd.h src/Echd.cpp
    src/Everfocus.h src/Everfocus.cpp
    src/Xmeye.h src/Xmeye.cpp
    src/HttpAudio.h src/HttpAudio.cpp
    src/StreamLog.h src/StreamLog.cpp
    src/DeviceDetails.h src/DeviceDetails.cpp
    src/DevicePropertiesDialog.h src/DevicePropertiesDialog.cpp
    src/Archive.h src/Archive.cpp src/ArchiveInspect.cpp src/MotionMarks.cpp src/MotionMarks.h src/ZoneScan.cpp
    src/Timeline.h src/Timeline.cpp
    src/ArchivePage.h src/ArchivePage.cpp
    src/Export.h src/Export.cpp
    src/ExportDialog.h src/ExportDialog.cpp
    src/RecServer.h src/RecServer.cpp
    src/RecordTaskDialog.h src/RecordTaskDialog.cpp
    src/Autostart.h src/Autostart.cpp
    src/Ptz.h src/Ptz.cpp
    src/PtzPanel.h src/PtzPanel.cpp
    src/WebServer.h src/WebServer.cpp
    src/TlsServer.h src/TlsServer.cpp
    src/SettingsDialog.h src/SettingsDialog.cpp
    src/ConfigBackup.h src/ConfigBackup.cpp
    src/DocShots.h src/DocShots.cpp
    resources/resources.qrc
)
target_link_libraries(camviewer PRIVATE dnocam-archive-sdk Qt5::Widgets Qt5::Network Qt5::Multimedia ffmpeg Threads::Threads)
target_compile_definitions(camviewer PRIVATE QT_DEPRECATED_WARNINGS APP_VERSION="${PROJECT_VERSION}")
if(WIN32)
    # Значок exe и сведения о файле (Проводник, диспетчер задач)
    set(APP_ICO "${CMAKE_CURRENT_SOURCE_DIR}/resources/app.ico")
    configure_file(resources/app.rc.in ${CMAKE_CURRENT_BINARY_DIR}/app.rc @ONLY)
    target_sources(camviewer PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/app.rc)
    set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/app.rc PROPERTIES OBJECT_DEPENDS "${APP_ICO}")
endif()
# Имя исполняемого файла: Windows — «DNO.CAM Viewer.exe», Linux — dnocam-viewer
if(WIN32)
    set_target_properties(camviewer PROPERTIES OUTPUT_NAME "DNO.CAM Viewer")
else()
    set_target_properties(camviewer PROPERTIES OUTPUT_NAME "dnocam-viewer")
endif()
if(WIN32)
    # Отдельные процессы для 32- и 64-битного HCNetSDK, без привязки просмотрщика к DLL.
    get_filename_component(hik_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
    find_program(HIK_CC gcc.exe HINTS "${hik_bin}" REQUIRED)
    set(hik_src "${CMAKE_CURRENT_SOURCE_DIR}/packaging/windows")
    # Штатный MinGW x64 компилирует код x86, но не содержит импортных библиотек x86.
    foreach(lib kernel32 crypt32)
        add_custom_command(OUTPUT "hik-${lib}.a"
            COMMAND "${CMAKE_DLLTOOL}" -m i386 --as-flags=--32 -k -d "${hik_src}/hik-${lib}.def" -l "hik-${lib}.a"
            DEPENDS "${hik_src}/hik-${lib}.def" VERBATIM)
    endforeach()
    set(hik_flags -Os -ffreestanding -nostdlib -s -Wl,--dynamicbase,--nxcompat)
    add_custom_command(OUTPUT dnocam-hik32.exe
        COMMAND "${HIK_CC}" -m32 ${hik_flags} -Wl,-e,_start "${hik_src}/HikDownload.c" hik-kernel32.a hik-crypt32.a -o dnocam-hik32.exe
        DEPENDS "${hik_src}/HikDownload.c" "${hik_src}/DownloadWorker.h" hik-kernel32.a hik-crypt32.a VERBATIM)
    add_custom_command(OUTPUT dnocam-hik64.exe
        COMMAND "${HIK_CC}" -m64 ${hik_flags} -Wl,-e,start "${hik_src}/HikDownload.c" -lkernel32 -lcrypt32 -o dnocam-hik64.exe
        DEPENDS "${hik_src}/HikDownload.c" "${hik_src}/DownloadWorker.h" VERBATIM)
    add_custom_command(OUTPUT dnocam-dahua32.exe
        COMMAND "${HIK_CC}" -m32 ${hik_flags} -Wl,-e,_start "${hik_src}/DahuaDownload.c" hik-kernel32.a hik-crypt32.a -o dnocam-dahua32.exe
        DEPENDS "${hik_src}/DahuaDownload.c" "${hik_src}/DownloadWorker.h" hik-kernel32.a hik-crypt32.a VERBATIM)
    add_custom_target(hik_workers DEPENDS dnocam-hik32.exe dnocam-hik64.exe dnocam-dahua32.exe)
    add_dependencies(camviewer hik_workers)
    # Минимальная целевая версия — Windows 7
    target_compile_definitions(camviewer PRIVATE _WIN32_WINNT=0x0601 WINVER=0x0601)
    target_link_libraries(camviewer PRIVATE crypt32 ws2_32 secur32 ncrypt) # + Schannel и ключи CNG (HTTPS веб-интерфейса) # DPAPI — ключ шифрования паролей; сокеты (XMeye DVRIP)
endif()

# ---------- Служба записи (сервер видеозаписи): без интерфейса, Qt Core + Network ----------
add_executable(dnocam-recorder
    src/server/main.cpp
    src/server/ServerConfig.h src/server/ServerConfig.cpp
    src/server/Storage.h src/server/Storage.cpp
    src/server/CamRecorder.h src/server/CamRecorder.cpp
    src/server/EventListener.h src/server/EventListener.cpp
    src/server/ApiServer.h src/server/ApiServer.cpp
    src/server/ServerCore.h src/server/ServerCore.cpp
    src/Model.h src/Model.cpp
    src/Crypto.h src/Crypto.cpp
    src/Trassir.h src/Trassir.cpp
    src/Echd.h src/Echd.cpp
    src/Onvif.h src/Onvif.cpp
    src/Export.h src/Export.cpp
    src/Xmeye.h src/Xmeye.cpp
    src/FrameSource.h src/FrameSource.cpp
    src/HiChip.h src/HiChip.cpp
    src/Everfocus.h src/Everfocus.cpp
    src/HttpAudio.h src/HttpAudio.cpp
    src/FFCompat.h
)
target_link_libraries(dnocam-recorder PRIVATE dnocam-archive-sdk Qt5::Core Qt5::Network ffmpeg Threads::Threads)
target_compile_definitions(dnocam-recorder PRIVATE QT_DEPRECATED_WARNINGS APP_VERSION="${PROJECT_VERSION}")
if(WIN32)
    target_compile_definitions(dnocam-recorder PRIVATE _WIN32_WINNT=0x0601 WINVER=0x0601 UNICODE _UNICODE)
    target_link_libraries(dnocam-recorder PRIVATE crypt32 advapi32 ws2_32)
    target_sources(dnocam-recorder PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/app.rc)
endif()

if(UNIX AND NOT APPLE)
    if(FFMPEG_BUNDLE_DIR)
        message(STATUS "FFmpeg из ${FFMPEG_BUNDLE_DIR}: ${FFMPEG_libavcodec_VERSION}, кладётся в пакет")
        set_target_properties(camviewer dnocam-recorder PROPERTIES
            BUILD_RPATH "${FFMPEG_BUNDLE_DIR}/lib;${FFMPEG_BUNDLE_DIR}/lib64"
            INSTALL_RPATH "$ORIGIN/../${CMAKE_INSTALL_LIBDIR}/dnocam-viewer")
        foreach(libdir lib lib64)
            if(EXISTS "${FFMPEG_BUNDLE_DIR}/${libdir}")
                install(DIRECTORY "${FFMPEG_BUNDLE_DIR}/${libdir}/" DESTINATION ${CMAKE_INSTALL_LIBDIR}/dnocam-viewer
                        FILES_MATCHING PATTERN "lib*.so*" PATTERN "pkgconfig" EXCLUDE)
            endif()
        endforeach()
    endif()
    install(TARGETS camviewer dnocam-recorder RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(FILES packaging/dnocam-recorder.service DESTINATION lib/systemd/system)
    install(FILES packaging/dnocam-viewer.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
    install(FILES resources/app_icon.png DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/256x256/apps
            RENAME dnocam-viewer.png)
endif()
