#!/bin/sh
# Remove CarPlay (dhcp): stop it + child tree, take the start block out of /home/meego/myip.sh, delete /rw_data/dhcp.
# CP_ROOT=<dir> runs it against a test tree instead of /.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
R=${CP_ROOT:-}
DST=$R/rw_data/dhcp
M=$R/home/meego/myip.sh
say() { echo "[CarPlay 제거] $*"; }
[ -n "$R" ] || [ "$(id -u)" = 0 ] || { say "root 로 실행해야 합니다"; exit 1; }
kill_tree() {
  ROOT_PID="$1"; [ -n "$ROOT_PID" ] || return 0
  kill -0 "$ROOT_PID" 2>/dev/null || return 0
  ALL="$ROOT_PID"; QUEUE="$ROOT_PID"
  while [ -n "$QUEUE" ]; do
    NEXT=""
    for pp in $QUEUE; do
      for st in /proc/[0-9]*/stat; do
        [ -r "$st" ] || continue
        cpid=${st#/proc/}; cpid=${cpid%/stat}
        par=$(awk '{i=index($0,") "); if(i){s=substr($0,i+2); split(s,a," "); print a[2]}}' "$st" 2>/dev/null)
        if [ "$par" = "$pp" ]; then ALL="$cpid $ALL"; NEXT="$NEXT $cpid"; fi
      done
    done
    QUEUE="$NEXT"
  done
  for p in $ALL; do kill "$p" 2>/dev/null; done
  sleep 1
  for p in $ALL; do kill -9 "$p" 2>/dev/null; done
}
if [ -z "$R" ]; then
  if [ -f /tmp/dhcp-start.pid ]; then
    P=$(cat /tmp/dhcp-start.pid 2>/dev/null)
    case "$P" in ''|*[!0-9]*) ;; *)
      if [ -r "/proc/$P/cmdline" ] && tr '\0' ' ' < "/proc/$P/cmdline" 2>/dev/null | grep -q 'start-cp\.sh'; then
        kill_tree "$P"
      fi
    ;; esac
    rm -f /tmp/dhcp-start.pid
  fi
  for pid in $(pidof dhcp 2>/dev/null); do kill_tree "$pid"; done
fi
if [ -f "$M" ] && grep -q '>>> dhcp' "$M"; then
  sed -i '/^# >>> dhcp/,/^# <<< dhcp/d' "$M"
  say "시작 줄 제거: $M"
fi
if [ -f "$DST/created-myip" ] && [ "$(grep -cv '^#!/bin/sh$' "$M" 2>/dev/null)" = 0 ]; then
  rm -f "$M"; say "설치 때 만든 $M 삭제"
fi
case "$DST" in
  */rw_data/dhcp) rm -rf "$DST"; say "삭제: $DST" ;;
esac
sync
say "완료"
