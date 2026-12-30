#!/bin/sh
# Своя сборка FFmpeg 6.1 (shared) для DNO.CAM Viewer — когда в системе FFmpeg старее 6.
# Только то, что нужно программе: декодирование, RTSP/HTTP, аппаратное декодирование VAAPI/VDPAU (+CUDA, если есть заголовки).
#
#   sh packaging/build-ffmpeg6.sh                 # установка в $HOME/ffmpeg6
#   PREFIX=/opt/ffmpeg6 sh packaging/build-ffmpeg6.sh
#
# Затем:  FFMPEG_PREFIX=$HOME/ffmpeg6 sh packaging/build-rpm.sh
set -e
PATCH=$(cd "$(dirname "$0")" && pwd)/ffmpeg-rtsp-clock.patch
VER=${VER:-6.1.2}
PREFIX=${PREFIX:-$HOME/ffmpeg6}
WORK=${WORK:-$HOME/ffmpeg6-src}

mkdir -p "$WORK"
cd "$WORK"
if [ ! -d "ffmpeg-$VER" ]; then
    curl -fL -o "ffmpeg-$VER.tar.xz" "https://ffmpeg.org/releases/ffmpeg-$VER.tar.xz"
    tar xf "ffmpeg-$VER.tar.xz"
fi
cd "ffmpeg-$VER"

# Своя правка (та же, что в сборке для Windows): RTSP-опция playback_clock — PLAY с «Range: clock=…-».
# Камеры Hikvision с картой памяти перематывают архив только так; без правки «Архив» играет файл записи с начала.
if ! grep -q playback_clock libavformat/rtsp.c; then
    patch -p1 --forward < "$PATCH"
fi
grep -q playback_clock libavformat/rtspdec.c || { echo "ОШИБКА: правка $PATCH не наложилась"; exit 1; }

# Аппаратное декодирование: включаем то, для чего есть заголовки
HW=""
pkg-config --exists libva && HW="$HW --enable-vaapi"
pkg-config --exists vdpau && HW="$HW --enable-vdpau"
pkg-config --exists ffnvcodec && HW="$HW --enable-cuvid --enable-nvdec --enable-ffnvcodec"
# HTTPS (SDK видеосервера TRASSIR): GnuTLS или OpenSSL
if pkg-config --exists gnutls; then HW="$HW --enable-gnutls"
elif pkg-config --exists openssl; then HW="$HW --enable-openssl"
else echo "ВНИМАНИЕ: нет gnutls/openssl — HTTPS (TRASSIR Server) работать не будет: sudo dnf install 'pkgconfig(gnutls)'"
fi

./configure --prefix="$PREFIX" \
    --enable-shared --disable-static \
    --disable-programs --disable-doc \
    --disable-avdevice --disable-avfilter --disable-postproc \
    --enable-network --enable-pic \
    $HW

make -j"$(nproc)"
make install

echo
echo "FFmpeg $VER установлен в $PREFIX"
PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig" pkg-config --modversion libavcodec libavformat libavutil
echo "Аппаратное декодирование:$HW"
