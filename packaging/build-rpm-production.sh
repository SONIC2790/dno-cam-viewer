#!/bin/bash
# Private source build kit for release 1.7.14-2. Requires the restricted
# FFmpeg SDK produced by build-rosa-embedded-ffmpeg6.sh, plus the official
# ROSA lib64mfx1 dispatcher package (MIT), no driver codec binaries.
set -euo pipefail
root=$(pwd)
version=1.7.14
: "${EMBEDDED_FFMPEG_PREFIX:?Path to restricted FFmpeg6 SDK}"
: "${GO2RTC_BINARY:=runtime/go2rtc/go2rtc_linux_amd64}"
: "${MFX_DIR:=/usr/lib64}"
export PKG_CONFIG_PATH="$EMBEDDED_FFMPEG_PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
for x in H264 HEVC AAC AAC_FIXED AAC_LATM; do grep -q "^#define CONFIG_${x}_DECODER 0" "$EMBEDDED_FFMPEG_PREFIX/config_components.h"; done
grep -q '^#define CONFIG_AAC_ENCODER 0' "$EMBEDDED_FFMPEG_PREFIX/config_components.h"
work=$(mktemp -d)
mkdir -p "$work"/rpmbuild/{BUILD,BUILDROOT,RPMS,SOURCES,SPECS,SRPMS} "$work/runtime" "$work/dnocam-viewer-$version"
cp -r CMakeLists.txt src packaging resources "$work/dnocam-viewer-$version/"
tar -C "$work" -czf "$work/rpmbuild/SOURCES/dnocam-viewer-$version.tar.gz" "dnocam-viewer-$version"
cp "$GO2RTC_BINARY" "$work/rpmbuild/SOURCES/dnocam-go2rtc-linux-amd64"
for base in avcodec avformat avutil swscale swresample; do cp -a "$EMBEDDED_FFMPEG_PREFIX/lib/lib$base.so."* "$work/runtime/"; done
cp -a "$MFX_DIR/libmfx.so.1" "$MFX_DIR/libmfx.so.1.35" "$work/runtime/"
tar -C "$work/runtime" -czf "$work/rpmbuild/SOURCES/dnocam-embedded-ffmpeg6-rosa2021.1.tar.gz" .
cp packaging/dnocam-viewer.spec "$work/rpmbuild/SPECS/"
rpmbuild -bb --define "_topdir $work/rpmbuild" "$work/rpmbuild/SPECS/dnocam-viewer.spec"
find "$work/rpmbuild/RPMS" -name '*.rpm' -exec cp '{}' "$root" ';'
