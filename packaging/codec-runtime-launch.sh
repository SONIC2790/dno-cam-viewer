#!/bin/sh
set -eu
launcher=$(readlink -f -- "$0")
root=$(CDPATH= cd -- "$(dirname -- "$launcher")/.." && pwd)
case "${0##*/}" in
  dnocam-recorder) exe="$root/libexec/dnocam-viewer/dnocam-recorder" ;;
  *) exe="$root/libexec/dnocam-viewer/dnocam-viewer" ;;
esac
kind=embedded
runtime="$root/lib64/dnocam-viewer/ffmpeg"
if [ -n "${DNO_CAM_EXTERNAL_FFMPEG:-}" ]; then
    kind=external
    runtime="$DNO_CAM_EXTERNAL_FFMPEG"
fi
fail() {
    message="DNO.CAM: $1. Для внешнего FFmpeg 6.x ABI60 укажите каталог всех 5 библиотек через DNO_CAM_EXTERNAL_FFMPEG. Смешивание встроенного и внешнего runtime запрещено."
    printf '%s\n' "$message" >&2
    if [ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ] && command -v kdialog >/dev/null; then kdialog --error "$message" || :; fi
    exit 78
}
[ -d "$runtime" ] || fail "Каталог FFmpeg не найден ($runtime)"
runtime=$(CDPATH= cd -- "$runtime" && pwd -P)
libs='libavcodec.so.60 libavformat.so.60 libavutil.so.58 libswscale.so.7 libswresample.so.4'
for lib in $libs; do [ -r "$runtime/$lib" ] || fail "Нет $lib в $runtime"; done
# Never append other user-provided library directories; all FFmpeg ABI libs
# must come from the one selected runtime directory.
export LD_LIBRARY_PATH="$runtime"
if ! loaded=$(/lib64/ld-linux-x86-64.so.2 --list "$exe" 2>&1); then fail "$loaded"; fi
for lib in $libs; do
    actual=$(printf '%s\n' "$loaded" | awk -v n="$lib" '$1==n && $2=="=>" {sub(/^[[:space:]]*[^[:space:]]+[[:space:]]+=>[[:space:]]+/,"");sub(/[[:space:]]+\(0x[0-9a-fA-F]+\)$/,"");print;exit}')
    [ -n "$actual" ] || fail "Не загружен $lib"
    [ "$(readlink -f -- "$actual")" = "$(readlink -f -- "$runtime/$lib")" ] || fail "Смешанная библиотека $lib"
done
if [ "${1:-}" = '--codec-runtime' ]; then printf 'DNO.CAM FFmpeg %s: %s\n%s\n' "$kind" "$runtime" "$loaded"; exit 0; fi
exec "$exe" "$@"
