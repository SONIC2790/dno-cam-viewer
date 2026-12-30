#!/bin/sh
# Сборка FFmpeg для DNO.CAM Viewer под Windows: LGPL, без внешних библиотек и Rust — работает с Windows 7 SP1.
# (Готовые сборки BtbN 8.x требуют Windows 10 1607+: SetThreadDescription, WaitOnAddress из Rust-кодера rav1e.)
#
# Нужно (в D:\DEV): Git Bash (оболочка MSYS), MinGW 8.1 из Qt (Qt\Tools\mingw810_64), make из MSYS2
# (tools\msysbin\make.exe), nasm (tools\nasm\nasm.exe), исходники ffmpeg-7.1.x, заголовки nv-codec-headers
# (ffbuild\include\ffnvcodec). Результат — D:\DEV\ffmpeg71 (bin\*.dll, include, lib); build-win.bat берёт его.
#
# Запуск из Git Bash:  sh packaging/windows/build-ffmpeg.sh
set -e
DEV=${DEV:-/d/DEV}
SRC=$DEV/ffbuild/ffmpeg-7.1.2
mkdir -p "$DEV/ffbuild/tmp"
export TMPDIR=$DEV/ffbuild/tmp TEMP=$DEV/ffbuild/tmp TMP=$DEV/ffbuild/tmp
export PATH=$DEV/Qt/Tools/mingw810_64/bin:$DEV/tools/nasm:$DEV/tools/msysbin:$PATH

# pkg-config нужен configure только для ffnvcodec (заголовки NVIDIA, без библиотек)
cat > "$DEV/ffbuild/pkg-config.sh" <<'EOF'
#!/bin/sh
for a in "$@"; do [ "$a" = "--version" ] && { echo 0.29.2; exit 0; }; done
case "$*" in
  *ffnvcodec*)
    case "$*" in
      *--cflags*) echo "-ID:/DEV/ffbuild/include";;
      *--modversion*) echo "12.2.72.0";;
    esac
    exit 0;;
esac
exit 1
EOF
chmod +x "$DEV/ffbuild/pkg-config.sh"

cd "$SRC"
# Своя правка (LGPL: исходник правки — в установщике не нужен, но хранится здесь): RTSP-опция playback_clock —
# PLAY с «Range: clock=…-». Камеры Hikvision с картой памяти перематывают архив только так (npt не понимают).
PATCH=$(cd "$(dirname "$0")/.." && pwd)/ffmpeg-rtsp-clock.patch
grep -q playback_clock libavformat/rtsp.c || patch -p1 < "$PATCH"
./configure --prefix=$DEV/ffmpeg71 --target-os=mingw32 --arch=x86_64 --cc=gcc --cxx=g++ --ar=ar --nm=nm --ranlib=ranlib --strip=strip \
  --enable-shared --disable-static --disable-programs --disable-doc --disable-avdevice --disable-avfilter --disable-postproc --disable-debug \
  --enable-d3d11va --enable-dxva2 --enable-mediafoundation --enable-schannel --enable-ffnvcodec --enable-nvenc --enable-nvdec --enable-cuvid \
  --enable-w32threads --disable-sdl2 --disable-iconv \
  --extra-cflags="-D_WIN32_WINNT=0x0601 -O2" --pkg-config=$DEV/ffbuild/pkg-config.sh
make -j8
make install
echo "Готово: $DEV/ffmpeg71"
