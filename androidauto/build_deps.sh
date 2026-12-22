#!/bin/bash
# Build the static dependencies of the DH Android Auto receiver for the head unit
# (i386, glibc 2.15) with zig. Sources live in ~/.cache/dh-lab/aa/third_party (fetched by git).
set -eu
ZIG=$HOME/.cache/dh-lab/zig
TP=$HOME/.cache/dh-lab/aa/third_party
OUT=$HOME/.cache/dh-lab/aa/deps
TARGET=x86-linux-gnu.2.15
mkdir -p "$OUT/lib" "$OUT/obj/mbedtls"

# mbedTLS 2.28 (TLS 1.2 client, used inside the AA framing as the head unit side)
cd "$TP/mbedtls/library"
objs=()
for c in *.c; do
  o="$OUT/obj/mbedtls/${c%.c}.o"
  if [ ! -f "$o" ] || [ "$c" -nt "$o" ]; then
    "$ZIG" cc -target $TARGET -O2 -march=atom -fPIC -I../include -c "$c" -o "$o"
  fi
  objs+=("$o")
done
rm -f "$OUT/lib/libmbedtls_all.a"
"$ZIG" ar rcs "$OUT/lib/libmbedtls_all.a" "${objs[@]}"
cp -r "$TP/mbedtls/include" "$OUT/"
echo "mbedtls: $(ls -la "$OUT/lib/libmbedtls_all.a" | awk '{print $5}') bytes"
