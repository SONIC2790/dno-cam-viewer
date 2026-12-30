#!/bin/bash
# ROSA 2021.1 x86_64 / FFmpeg 6.1.2 LGPL embedded restricted runtime.
# Usage from package source: FFMPEG_TARBALL=/path/ffmpeg-6.1.2.tar.xz PREFIX=/path/prefix WORK=/path/work ./packaging/build-rosa-embedded-ffmpeg6.sh
set -euo pipefail
patchfile="$(cd "$(dirname "$0")" && pwd)/ffmpeg-rtsp-clock.patch"
: "${FFMPEG_TARBALL:?Provide the exact FFmpeg 6.1.2 tarball}"
: "${PREFIX:?absolute destination}"
: "${WORK:?absolute build directory}"
printf '%s  %s\n' 3b624649725ecdc565c903ca6643d41f33bd49239922e45c9b1442c63dca4e38 "$FFMPEG_TARBALL" | sha256sum -c
pkg-config --exists 'libmfx >= 1.28' 'libmfx < 2.0' 'ffnvcodec >= 12.2.72.0' libva libdrm vdpau gnutls
mkdir -p "$WORK/src" "$WORK/build"
tar --no-same-owner -xf "$FFMPEG_TARBALL" -C "$WORK/src"
src="$WORK/src/ffmpeg-6.1.2"
cd "$src"
if ! grep -q playback_clock libavformat/rtsp.c; then patch -p1 --forward < "$patchfile"; fi
grep -q playback_clock libavformat/rtspdec.c
probe_patch="$(dirname "$patchfile")/ffmpeg-rosa-probe-no-hw.patch"
if ! grep -q "DNO.CAM restricted runtime: probing" libavformat/demux.c; then patch -p1 --forward < "$probe_patch"; fi
cd "$WORK/build"
"$src/configure" --prefix="$PREFIX" --enable-shared --disable-static --disable-autodetect --disable-programs --disable-doc --disable-avdevice --disable-avfilter --disable-postproc --enable-pic --enable-network --disable-debug --disable-x86asm --disable-gpl --disable-nonfree \
 --disable-decoders --disable-encoders \
 --enable-decoder='mjpeg,mjpegb,ljpeg,pcm_*,adpcm_*,flac,opus,vorbis,alac,rawvideo,bmp,png,gif,ffv1,h264_cuvid,hevc_cuvid,h264_qsv,hevc_qsv,h264_v4l2m2m,hevc_v4l2m2m,mpeg2_cuvid,mpeg4_cuvid,mjpeg_cuvid,mpeg2_qsv,mjpeg_qsv,mpeg4_v4l2m2m,mpeg2_v4l2m2m' \
 --enable-encoder='pcm_*,mjpeg,flac,ffv1,rawvideo' \
 --disable-decoder=h264,hevc,aac,aac_fixed,aac_latm --disable-encoder=aac \
 --enable-libmfx --enable-ffnvcodec --enable-cuvid --enable-nvdec --enable-v4l2-m2m --enable-vaapi --enable-vdpau --enable-libdrm --enable-gnutls \
 --extra-version=dno-cam-rosa-codec-preview
for x in H264 HEVC AAC AAC_FIXED AAC_LATM; do grep -q "^#define CONFIG_${x}_DECODER 0" config_components.h; done
grep -q '^#define CONFIG_AAC_ENCODER 0' config_components.h
for x in H264_CUVID HEVC_CUVID H264_QSV HEVC_QSV H264_V4L2M2M HEVC_V4L2M2M; do grep -q "^#define CONFIG_${x}_DECODER 1" config_components.h; done
make -j"${JOBS:-5}"
make install
cp config_components.h config.h ffbuild/config.mak "$PREFIX/"
