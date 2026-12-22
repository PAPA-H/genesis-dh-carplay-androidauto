#!/bin/sh
# Safely remove Dongle-Free iPhone Mirror (/rw_data/imirror) and its myip.sh hook.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
R=${IM_ROOT:-}
DST=$R/rw_data/imirror
M=$R/home/meego/myip.sh
[ -n "$R" ] || [ "$(id -u)" = 0 ] || { echo "[iPhone미러 제거] root 필요"; exit 1; }
if [ -z "$R" ]; then
  if [ -f /tmp/imirror-start.pid ]; then
    P=$(cat /tmp/imirror-start.pid 2>/dev/null)
    case "$P" in ''|*[!0-9]*) ;; *)
      if [ -r "/proc/$P/cmdline" ] && tr '\0' ' ' < "/proc/$P/cmdline" 2>/dev/null | grep -q 'start-im\.sh'; then
        kill "$P" 2>/dev/null
      fi
    ;; esac
    rm -f /tmp/imirror-start.pid
  fi
  for p in $(pidof imirror 2>/dev/null); do kill "$p" 2>/dev/null; done
  rm -f /tmp/im-active /tmp/im-status.txt /tmp/im.fifo 2>/dev/null
fi
if [ -f "$M" ]; then
  if grep -q '^# >>> imirror' "$M" && grep -q '^# <<< imirror' "$M"; then
    awk '/^# >>> imirror/{skip=1;next} /^# <<< imirror/{skip=0;next} !skip{print}' "$M" > "$M.tmp" && mv -f "$M.tmp" "$M" || exit 1
    chmod 755 "$M"
  fi
fi
case "$DST" in
  */rw_data/imirror) rm -rf "$DST" ;;
esac
sync
echo "[iPhone미러 제거] 완료"
