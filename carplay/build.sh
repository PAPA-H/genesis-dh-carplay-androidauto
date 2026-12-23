#!/bin/bash
# Build dhcp (DH CarPlay client) for the head unit (i386, glibc 2.15) and the WSL host.
# No TLS/mbedtls: the CarLinkit dongle link is plain bulk USB, so this is much simpler
# than aahu's build. libusb is dlopen'd at run time; only -ldl -lpthread are linked.
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
ZIG=$HOME/.cache/dh-lab/zig
OUT=$HOME/.cache/dh-lab/cp/build
mkdir -p "$OUT"

CFLAGS="-O2 -Wall -Wextra -Wno-unused-parameter"

# Head unit (i386). Same approach as aahu: compile with zig, link with lld against the
# guest rootfs crt files + libc/libgcc, so __environ works on the guest glibc 2.15.
G=$HOME/.cache/dh-lab/os/tree
GCC=$G/usr/lib/gcc/i586-meego-linux/4.7.2
"$ZIG" cc -target x86-linux-gnu.2.15 $CFLAGS -fno-pie -march=atom -c "$HERE/src/dhcp.c" -o "$OUT/dhcp-i386.o"
link_i386() {  # out interp [extra ld args]
  local out=$1 interp=$2; shift 2
  "$ZIG" ld.lld -m elf_i386 --sysroot="$G" -dynamic-linker "$interp" --hash-style=both -o "$out" \
    "$G/usr/lib/crt1.o" "$G/usr/lib/crti.o" "$GCC/crtbegin.o" "$OUT/dhcp-i386.o" "$@" \
    -L"$G/lib" -L"$G/usr/lib" -L"$GCC" -lc -ldl -lpthread -lrt "$GCC/libgcc.a" "$GCC/crtend.o" "$G/usr/lib/crtn.o"
}
link_i386 "$OUT/dhcp-i386" /lib/ld-linux.so.2
echo "built $OUT/dhcp-i386 ($(stat -c %s "$OUT/dhcp-i386") bytes)"
link_i386 "$OUT/dhcp-i386-guesttest" "$G/lib/ld-linux.so.2" -rpath "$G/lib:$G/usr/lib"
echo "built $OUT/dhcp-i386-guesttest (guest libc test variant)"

# WSL host build for quick tests
"$ZIG" cc -target x86_64-linux-gnu $CFLAGS "$HERE/src/dhcp.c" -ldl -lpthread -lrt -o "$OUT/dhcp-host"
echo "built $OUT/dhcp-host"
