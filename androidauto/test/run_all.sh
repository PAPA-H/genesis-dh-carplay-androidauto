#!/bin/bash
# Build, then loopback-test both audio modes on the host build and the i386 (guest libc) build.
HERE="$(cd "$(dirname "$0")" && pwd)"
bash "$HERE/../build.sh" 2>&1 | grep -E 'error|warning'
rc=0
for a in 0 1; do
  for g in 0 1; do
    r=$(AAHU_AUDIO=$a AAHU_GUEST=$g bash "$HERE/run_loopback.sh" 2>&1)
    if echo "$r" | grep -q 'LOOPBACK PASS'; then s=PASS; else s=FAIL; rc=1; fi
    echo "audio-over-AA=$a i386=$g: $s  ($(echo "$r" | grep -E '^audio' | head -1))"
    [ $s = FAIL ] && echo "$r" | tail -15
  done
done
exit $rc
