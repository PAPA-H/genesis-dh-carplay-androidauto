#!/bin/bash
# Build aahu for the head unit (i386, glibc 2.15) and for the WSL host (x86_64, tests).
# Needs: build_deps.sh run once (third_party sources in ~/.cache/dh-lab/aa/third_party).
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
ZIG=$HOME/.cache/dh-lab/zig
AA=$HOME/.cache/dh-lab/aa
TP=$AA/third_party
OUT=$AA/build
mkdir -p "$OUT"
# head-unit certificate from the public aasdk sources
sed -n '/^const std::string Cryptor::cCertificate/,/END RSA PRIVATE KEY/p' "$TP/aasdk/src/Messenger/Cryptor.cpp" |
  sed -e 's/^const std::string Cryptor::cCertificate = /static const char aa_cert[] = /' \
      -e 's/^const std::string Cryptor::cPrivateKey = /static const char aa_key[] = /' > "$OUT/aa_cert.h"

# The aasdk head-unit certificate uses UTCTime with a "-0700" offset, which mbedTLS rejects
# ("X509 - The date tag or value is invalid"). Accept and ignore a +/-hhmm offset.
X509=$TP/mbedtls/library/x509.c
if ! grep -q 'aahu: utc offset' "$X509"; then
  perl -0pi -e "s|(    /\*\n     \* We should have parsed all characters at this point)|    if (5 == len \&\& ('+' == **p \|\| '-' == **p)) { /* aahu: utc offset */\n        (*p) += 5;\n        len -= 5;\n    }\n\n\$1|" "$X509"
  grep -q 'aahu: utc offset' "$X509" || { echo "x509 patch failed"; exit 1; }
  rm -f "$OUT"/mbedtls-*/x509.o
fi

compile() {  # zig-target objdir extra-cflags...
  local t=$1 obj=$2; shift 2
  mkdir -p "$obj"
  for c in "$TP"/mbedtls/library/*.c; do
    o=$obj/$(basename "${c%.c}").o
    [ -f "$o" ] || "$ZIG" cc -target "$t" -O2 "$@" -I"$TP/mbedtls/include" -c "$c" -o "$o"
  done
  "$ZIG" cc -target "$t" -O2 "$@" -Wall -Wextra -Wno-unused-parameter -I"$OUT" -I"$TP/mbedtls/include" \
    -c "$HERE/src/aahu.c" -o "$obj/aahu.o"
}

# Head unit (i386). zig's own i386 start files (Scrt1 from glibc 2.33) leave __environ broken on
# the guest glibc 2.15 (getenv crashes), so compile with zig and link with lld against the guest
# rootfs crt files, libc and libgcc instead.
G=$HOME/.cache/dh-lab/os/tree
GCC=$G/usr/lib/gcc/i586-meego-linux/4.7.2
compile x86-linux-gnu.2.15 "$OUT/obj-i386" -fno-pie -march=atom
link_i386() {  # out interp [extra ld args]
  local out=$1 interp=$2; shift 2
  "$ZIG" ld.lld -m elf_i386 --sysroot="$G" -dynamic-linker "$interp" --hash-style=both -o "$out" \
    "$G/usr/lib/crt1.o" "$G/usr/lib/crti.o" "$GCC/crtbegin.o" "$OUT/obj-i386"/*.o "$@" \
    -L"$G/lib" -L"$G/usr/lib" -L"$GCC" -lc -ldl -lpthread "$GCC/libgcc.a" "$GCC/crtend.o" "$G/usr/lib/crtn.o"
}
link_i386 "$OUT/aahu-i386" /lib/ld-linux.so.2
echo "built $OUT/aahu-i386 ($(stat -c %s "$OUT/aahu-i386") bytes)"
# test-only variant: guest loader by absolute path + guest libs as rpath, runs on the WSL host
link_i386 "$OUT/aahu-i386-guesttest" "$G/lib/ld-linux.so.2" -rpath "$G/lib:$G/usr/lib"
echo "built $OUT/aahu-i386-guesttest (guest libc test variant)"

# WSL host build for quick tests
compile x86_64-linux-gnu "$OUT/obj-host"
"$ZIG" cc -target x86_64-linux-gnu "$OUT/obj-host"/*.o -ldl -o "$OUT/aahu-host"
echo "built $OUT/aahu-host"
