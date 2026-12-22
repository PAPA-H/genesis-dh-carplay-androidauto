#!/bin/sh
# Android Auto vehicle microphone capture wrapper (Gemini / Google Assistant voice input):
# 1. aahu.c already closes inherited FDs 3..63 before execl; never close shell-owned FDs >= 10!
# 2. Unmutes Cirrus Analog capture ONCE per boot (cached in /tmp/aa-mic-inited) without overwriting
#    factory BT AEC gain so Gemini capture starts in <10ms without clipping the first syllable.
# 3. Captures 16 kHz mono S16LE raw PCM from DH mic (default plughw:0,0; override AAHU_MIC_DEV).
# 4. Sends stderr to RAM tmpfs (/tmp/aa-mic-err.log) capped at 80 lines for zero disk I/O + diagnosis.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
DEV=${AAHU_MIC_DEV:-plughw:0,0}
if [ ! -f /tmp/aa-mic-inited ] || [ -n "${AAHU_MIC_VOL:-}" ]; then
  if command -v amixer >/dev/null 2>&1; then
    for c in 'Capture' 'Mic' 'Internal Mic' 'Front Mic' 'ADC'; do
      SGET=$(amixer -c 0 sget "$c" 2>/dev/null) || continue
      printf '%s\n' "$SGET" | grep -q 'Capture' || continue
      if [ -n "${AAHU_MIC_VOL:-}" ]; then
        amixer -c 0 -q sset "$c" capture cap "$AAHU_MIC_VOL" 2>/dev/null || true
      elif ! printf '%s\n' "$SGET" | grep 'Capture' | grep -q '\[[1-9][0-9]*%\]'; then
        amixer -c 0 -q sset "$c" capture cap 80% 2>/dev/null || true
      else
        amixer -c 0 -q sset "$c" cap 2>/dev/null || true
      fi
    done
    if [ -n "${AAHU_MIC_VOL:-}" ]; then
      amixer -c 0 -q sset 'Digital' capture cap "$AAHU_MIC_VOL" 2>/dev/null || true
    fi
  fi
  rm -f /tmp/aa-mic-inited
  : > /tmp/aa-mic-inited 2>/dev/null || true
fi
# Keep PCM stdout (fd 1) zero-copy direct to aahu while filtering libasound pcm.c:24 spam
# and hard-capping /tmp/aa-mic-err.log at <=80 lines x 200 chars (~16KB max ever in RAM tmpfs).
rm -f /tmp/aa-mic-err.log
{ arecord -q -D "$DEV" -t raw -f S16_LE -r 16000 -c 1 - 2>&1 1>&3 3>&- \
  | awk '!/pcm\.c:24/ && ++n <= 80 { print substr($0, 1, 200) >> "/tmp/aa-mic-err.log"; close("/tmp/aa-mic-err.log") }' 3>&- >/dev/null 2>&1; } 3>&1
