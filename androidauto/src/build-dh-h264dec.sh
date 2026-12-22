#!/bin/sh
# Reproducible build recipe for dh-h264dec (Debian Wheezy i386, Atom SSSE3 max, GLIBC <= 2.13).
# Requires static FFmpeg 4.4.9 installed under /work/ff_install (see FFMPEG-LGPL-NOTICE.txt for
# exact configure flags) and libx11-dev, libxext-dev, libxv-dev headers for exact i386 ABI.
set -eu
SRC=${1:-/work/dh-h264dec.c}
FF=${2:-/work/ff_install}
OUT=${3:-/work/dh-h264dec}

gcc -std=gnu99 -O2 -march=atom -fno-pic -fno-pie -Wall -Wextra -Wno-unused-parameter \
  -I"$FF/include" \
  "$SRC" \
  "$FF/lib/libavcodec.a" \
  "$FF/lib/libavutil.a" \
  -ldl -lpthread -lm -lrt -o "$OUT.unstripped"
cp -f "$OUT.unstripped" "$OUT"
strip "$OUT"

if readelf -d "$OUT" | grep -qE 'libX11|libXext|libXv'; then
  echo "FAIL: direct X11/Xv library dependency detected" >&2
  exit 1
fi
BAD_GLIBC=$(readelf -V "$OUT" | grep -oE 'GLIBC_[0-9]+\.[0-9]+(\.[0-9]+)?' | sort -u | awk -F'[_.]' '{
  if (($2+0) > 2 || (($2+0) == 2 && ($3+0) > 13)) print $0
}')
if [ -n "$BAD_GLIBC" ]; then
  echo "FAIL: GLIBC > 2.13 symbols: $BAD_GLIBC" >&2
  exit 1
fi
echo "OK: built $OUT (i386, zero direct X11/Xv NEEDED, GLIBC <= 2.13)"
