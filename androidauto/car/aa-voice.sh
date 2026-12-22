#!/bin/sh
# Android Auto voice/system audio sink wrapper:
# 1. Closes all inherited FDs >= 3 (< 10 for dash safety).
# 2. Serializes CH_SPEECH (-S) and CH_SYSTEM (-Y) via atomic mkdir lock so overlapping chimes and
#    navigation voice NEVER collide with -EBUSY on plughw:0,0 or trigger a 50Hz fork storm.
#    Navigation speech preempts an active system chime so turn guidance is never discarded!
# 3. Silences LGE libasound "Calling My Poll" stderr spam that caused ext4 journal I/O stalls.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
for fd in /proc/$$/fd/*; do
  f=${fd##*/}
  case "$f" in ''|*[!0-9]*) continue ;; esac
  [ "$f" -gt 2 ] && [ "$f" -lt 10 ] && eval "exec $f>&-" 2>/dev/null
done
ROLE=${1:-speech}
LOCK=/tmp/aa-voice.lock
DEV=${AAHU_VOICE_DEV:-plughw:0,0}

acquire() {
  if mkdir "$LOCK" 2>/dev/null; then
    echo $$ > "$LOCK/pid" 2>/dev/null
    echo "$ROLE" > "$LOCK/role" 2>/dev/null
    return 0
  fi
  # Recover stale lock if owner PID is gone or pid file never written
  if [ -f "$LOCK/pid" ]; then
    OP=$(cat "$LOCK/pid" 2>/dev/null)
    OR=$(cat "$LOCK/role" 2>/dev/null)
    case "$OP" in ''|*[!0-9]*) rm -rf "$LOCK" ;; *)
      if ! kill -0 "$OP" 2>/dev/null; then
        rm -rf "$LOCK"
      elif [ "$ROLE" = "speech" ] && [ "$OR" = "system" ]; then
        # Navigation guidance preempts short system chimes so TTS prompts are never dropped
        kill -TERM "$OP" 2>/dev/null || true
      fi
    ;; esac
  else
    sleep 0.05 2>/dev/null || true
    [ -f "$LOCK/pid" ] || rm -rf "$LOCK"
  fi
  if mkdir "$LOCK" 2>/dev/null; then
    echo $$ > "$LOCK/pid" 2>/dev/null
    echo "$ROLE" > "$LOCK/role" 2>/dev/null
    return 0
  fi
  return 1
}

GOT=0
if [ "$ROLE" = "speech" ]; then
  i=0
  while [ $i -lt 10 ]; do
    if acquire; then GOT=1; break; fi
    sleep 0.08 2>/dev/null || usleep 80000 2>/dev/null || break
    i=$((i + 1))
  done
else
  acquire && GOT=1
fi

if [ "$GOT" = 0 ]; then
  # Another speech stream holds plughw:0,0: drain cleanly so aahu's write never hits EPIPE
  exec cat >/dev/null
fi

unlock() { [ "$(cat "$LOCK/pid" 2>/dev/null)" = "$$" ] && rm -rf "$LOCK"; }
trap 'unlock' EXIT
trap 'unlock; exit 0' INT TERM
# Silence LGE libasound pcm.c:24 debug spam while preserving real ALSA errors (capped 40 lines in RAM tmpfs)
rm -f /tmp/aa-voice-err.log
aplay -q -D "$DEV" -t raw -f S16_LE -r 16000 -c 1 - 2>&1 \
  | awk '!/pcm\.c:24/ && ++n <= 40 { print substr($0, 1, 200) >> "/tmp/aa-voice-err.log"; close("/tmp/aa-voice-err.log") }' >/dev/null 2>&1
