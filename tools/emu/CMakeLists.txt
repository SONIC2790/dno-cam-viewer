cmake_minimum_required(VERSION 3.18)
project(devtest LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_AUTOMOC ON)
find_package(Qt5 5.15 REQUIRED COMPONENTS Widgets Network Multimedia)
set(SRC ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
find_path(FFI libavcodec/avcodec.h HINTS D:/DEV/ffmpeg/include)
set(LIBS)
foreach(l avformat avcodec avutil swscale swresample)
  find_library(L_${l} NAMES ${l} HINTS D:/DEV/ffmpeg/lib)
  list(APPEND LIBS ${L_${l}})
endforeach()
add_executable(devtest devtest.cpp ${SRC}/DeviceProbe.cpp ${SRC}/DeviceStore.cpp ${SRC}/Crypto.cpp ${SRC}/Model.cpp
  ${SRC}/Onvif.cpp ${SRC}/Trassir.cpp ${SRC}/Echd.cpp ${SRC}/Xmeye.cpp ${SRC}/FrameSource.cpp ${SRC}/HiChip.cpp ${SRC}/Everfocus.cpp ${SRC}/DeviceDetails.cpp ${SRC}/EchdImport.cpp ${SRC}/DeviceDetails.h ${SRC}/StreamDecoder.cpp ${SRC}/D3DInterop.cpp ${SRC}/RecServer.cpp ${SRC}/AudioOutput.cpp
  ${SRC}/StreamLog.cpp ${SRC}/Archive.cpp ${SRC}/Export.cpp ${SRC}/DnoArchiveSdk.cpp ${SRC}/HttpAudio.cpp ${SRC}/LanDiscovery.cpp ${SRC}/Ptz.cpp ${SRC}/server/EventListener.cpp ${SRC}/server/ServerConfig.cpp
  ${SRC}/Ptz.h ${SRC}/server/EventListener.h ${SRC}/Archive.h ${SRC}/DeviceProbe.h ${SRC}/RecServer.h ${SRC}/DeviceStore.h ${SRC}/Onvif.h ${SRC}/AudioOutput.h ${SRC}/Export.h ${SRC}/LanDiscovery.h)
target_include_directories(devtest PRIVATE ${SRC} ${FFI})
target_link_libraries(devtest PRIVATE Qt5::Widgets Qt5::Network Qt5::Multimedia ${LIBS} crypt32 ws2_32 advapi32)
target_compile_definitions(devtest PRIVATE APP_VERSION="test" _WIN32_WINNT=0x0601)
