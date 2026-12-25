#!/bin/sh
# Started in the background at every boot from /home/meego/myip.sh (run by the stock /etc/rc.d/rc.local).
# USB-gated CarPlay supervisor: runs dhcp ONLY while a CarLinkit dongle (VID 1314) is connected,
# so it never collides with wired Android Auto (aahu) on X11, touch, or audio.
# Off switches (any one): <this folder>/disable, or CP_INSTALL/disable on the navigation SD card.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
D=$(cd "$(dirname "$0")" && pwd)
off() { [ -e "$D/disable" ] || [ -e /navi/CP_INSTALL/disable ]; }
off && exit 0
LOG=$D/dhcp.log
export DHCP_LOG=$LOG
PIDF=/tmp/dhcp-start.pid
if [ -f "$PIDF" ]; then
  OLD=$(cat "$PIDF" 2>/dev/null)
  case "$OLD" in ''|*[!0-9]*) ;; *)
    if [ "$OLD" != "$$" ] && [ -r "/proc/$OLD/cmdline" ] && tr '\0' ' ' < "/proc/$OLD/cmdline" 2>/dev/null | grep -q 'start-cp\.sh'; then
      exit 0
    fi
  ;; esac
fi
rm -f "$PIDF"
echo $$ > "$PIDF"
CPID=""
mono_sec() { cut -d. -f1 /proc/uptime 2>/dev/null || date +%s; }
rotate_live() {
  if [ -f "$LOG" ] && [ "$(wc -c < "$LOG" 2>/dev/null)" -gt 1000000 ]; then
    cp -f "$LOG" "$LOG.old" 2>/dev/null
    : > "$LOG"
  fi
  for _rl in /rw_data/dhcp/video-mode.log /rw_data/dhcp/mic-diag.log; do
    if [ -f "$_rl" ] && [ "$(wc -c < "$_rl" 2>/dev/null)" -gt 65536 ]; then
      cp -f "$_rl" "$_rl.old" 2>/dev/null && cp /dev/null "$_rl" 2>/dev/null
    fi
  done
  if [ -f "$D/hud.log" ] && [ "$(wc -c < "$D/hud.log" 2>/dev/null)" -gt 262144 ]; then
    if cp -f "$D/hud.log" "$D/hud.log.old" 2>/dev/null; then
      cp /dev/null "$D/hud.log" 2>/dev/null
      chown 500:500 "$D/hud.log" "$D/hud.log.old" 2>/dev/null || true
      chmod 666 "$D/hud.log" "$D/hud.log.old" 2>/dev/null || true
    fi
  fi
}
restore_navi_nice() {
  for _np in $(echo "$1" | tr ',' ' '); do
    case "$_np" in ''|*[!0-9]*) continue ;; esac
    [ -d "/proc/$_np/task" ] || continue
    for _td in "/proc/$_np/task"/*; do
      _tid=${_td##*/}
      case "$_tid" in ''|*[!0-9]*) continue ;; esac
      renice 0 -p "$_tid" >/dev/null 2>&1 || true
      command -v taskset >/dev/null 2>&1 && taskset -pc 0-1 "$_tid" >/dev/null 2>&1 || true
    done
  done
  if ! command -v taskset >/dev/null 2>&1; then
    python -c "import ctypes,os,sys; lc=ctypes.CDLL('libc.so.6'); b=ctypes.create_string_buffer(128); ctypes.cast(b,ctypes.POINTER(ctypes.c_ulong))[0]=ctypes.c_ulong(3); [lc.sched_setaffinity(int(t),128,b) for p in sys.argv[1].split(',') if p.isdigit() and os.path.isdir('/proc/'+p+'/task') for t in os.listdir('/proc/'+p+'/task') if t.isdigit()]" "$1" >/dev/null 2>&1 || true
  fi
}
check_navi_paused() {
  if [ -s /tmp/dh-navi-paused ]; then
    read np up < /tmp/dh-navi-paused 2>/dev/null || true
    case "${np:-}" in ''|*[!0-9]*) ;; *)
      if [ -r "/proc/$np/status" ] && grep -q '^State:[[:space:]]*T' "/proc/$np/status" 2>/dev/null; then
        kill -CONT "$np" 2>/dev/null
      fi
    ;; esac
    rm -f /tmp/dh-navi-paused
  fi
  [ -s /tmp/dh-navi-throttled ] || return 0
  read nps up < /tmp/dh-navi-throttled 2>/dev/null || return 0
  case "${up:-}" in ''|*[!0-9]*) rm -f /tmp/dh-navi-throttled; return 0 ;; esac
  if ! kill -0 "$up" 2>/dev/null; then
    restore_navi_nice "$nps"
    rm -f /tmp/dh-navi-throttled
  fi
}
resume_recorded_navi() {
  if [ -s /tmp/dh-navi-paused ]; then
    read np up < /tmp/dh-navi-paused 2>/dev/null || true
    case "${np:-}" in ''|*[!0-9]*) ;; *)
      if [ -r "/proc/$np/status" ] && grep -q '^State:[[:space:]]*T' "/proc/$np/status" 2>/dev/null; then
        kill -CONT "$np" 2>/dev/null
      fi
    ;; esac
    rm -f /tmp/dh-navi-paused
  fi
  [ -s /tmp/dh-navi-throttled ] || return 0
  read nps up < /tmp/dh-navi-throttled 2>/dev/null || true
  restore_navi_nice "${nps:-}"
  rm -f /tmp/dh-navi-throttled
}
has_carlinkit() {
  for f in /sys/bus/usb/devices/*/idVendor; do
    [ -r "$f" ] || continue
    v=""
    read v < "$f" 2>/dev/null || continue
    [ "$v" = "1314" ] && return 0
  done
  return 1
}
same_alive() {
  _tok="$1"
  _p=${_tok%%:*}; _st=${_tok#*:}
  [ -n "$_p" ] && [ -r "/proc/$_p/stat" ] || return 1
  if [ -n "$_st" ] && [ "$_st" != "$_p" ]; then
    _cur=$(awk 'BEGIN{f=ARGV[1]; if((getline l < f)>0){i=0; pos=1; rem=l; while((k=index(rem,") "))>0){i=pos+k-1; pos=i+2; rem=substr(l,pos)} if(i>0){split(rem,a," "); print a[20]}} close(f); ARGC=1}' "/proc/$_p/stat" 2>/dev/null)
    [ "$_cur" = "$_st" ] || return 1
  fi
  kill -0 "$_p" 2>/dev/null
}
sig_if_same() {
  same_alive "$1" && kill -"$2" "${1%%:*}" 2>/dev/null
}
kill_tree() {
  ROOT_PID="$1"; [ -n "$ROOT_PID" ] || return 0
  kill -0 "$ROOT_PID" 2>/dev/null || return 0
  # BEGIN getline/close prevents Wheezy mawk abort on vanished /proc/<pid>/stat;
  # pid:starttime (field 22) prevents delayed SIGKILL from hitting a reused PID.
  ALL=$(awk -v root="$ROOT_PID" '
    BEGIN {
      for (idx = 1; idx < ARGC; idx++) {
        f = ARGV[idx]
        if ((getline line < f) > 0) {
          i = 0; pos = 1; rem = line
          while ((k = index(rem, ") ")) > 0) {
            i = pos + k - 1; pos = i + 2; rem = substr(line, pos)
          }
          if (i > 0) {
            sp = index(line, " ")
            if (sp > 1) {
              p = substr(line, 1, sp - 1) + 0
              split(rem, a, " ")
              pp[p] = a[2] + 0
              st[p] = a[20]
            }
          }
        }
        close(f)
      }
      ARGC = 1
      out = ""
      if (root in st) out = root ":" st[root]
      q[1] = root; qh = 1; qt = 1
      while (qh <= qt) {
        cur = q[qh++]
        for (p in pp) {
          if (pp[p] == cur && !(p in seen)) {
            seen[p] = 1
            q[++qt] = p
            tok = p ":" st[p]
            out = (out == "" ? tok : tok " " out)
          }
        }
      }
      print out
    }
  ' /proc/[0-9]*/stat 2>/dev/null)
  [ -n "$ALL" ] || ALL="$ROOT_PID:"
  for tok in $ALL; do sig_if_same "$tok" TERM; done
  w=0
  while [ $w -lt 6 ]; do
    alive=0
    for tok in $ALL; do same_alive "$tok" && alive=1; done
    [ "$alive" = 0 ] && break
    sleep 1; w=$((w + 1))
  done
  for tok in $ALL; do sig_if_same "$tok" KILL; done
  resume_recorded_navi
}
cleanup() {
  [ -n "$CPID" ] && kill_tree "$CPID"
  resume_recorded_navi
  rm -f "$PIDF"
}
trap 'exit 0' INT TERM
trap 'cleanup' EXIT

# Clear any leftover root-owned OEM upgrade_pass/upgrade_fail flags so stock UI never repeats "Update completed" on reboot
rm -f /rw_data/home/meego/upgrade_pass /rw_data/home/meego/upgrade_fail /home/meego/upgrade_pass /home/meego/upgrade_fail 2>/dev/null || true
rotate_live
echo "$(date) start-cp: waiting for the stock UI" >> "$LOG"
n=0
while [ $n -lt 120 ]; do                 # up to 10 minutes
  pidof AppHomeMenu >/dev/null 2>&1 && pidof UIStateManagerDaemon >/dev/null 2>&1 && break
  sleep 5; n=$((n + 1))
done
[ -z "${DHCP_SELF_UPDATED:-}" ] && sleep 20  # let the home screen settle
# Boot auto-sync: if SD /navi/CP_INSTALL has an equal-or-newer verified bundle, self-update once (never downgrade!)
ver_num() {
  awk '{ if (match($0, /R[0-9]+\.[0-9]+\.[0-9]+/)) { s=substr($0, RSTART+1, RLENGTH-1); split(s, a, "."); print 1000000 + a[1]*10000 + a[2]*100 + a[3]; exit } if (match($0, /v[0-9]+\.[0-9]+/)) { s=substr($0, RSTART+1, RLENGTH-1); split(s, a, "."); print a[1]*1000 + a[2]; exit } } END { }' "$1" 2>/dev/null
}
if [ -z "${DHCP_SELF_UPDATED:-}" ] && [ -f /navi/CP_INSTALL/MD5SUMS ] && [ -f /navi/CP_INSTALL/install.sh ] && ! cmp -s /navi/CP_INSTALL/MD5SUMS "$D/MD5SUMS" 2>/dev/null; then
  SD_VN=$(ver_num /navi/CP_INSTALL/VERSION)
  CUR_VN=$(ver_num "$D/VERSION")
  VER_OK=1
  case "$SD_VN" in
    ''|*[!0-9]*) VER_OK=0 ;;
    *)
      case "$CUR_VN" in
        ''|*[!0-9]*) ;;
        *) [ "$SD_VN" -lt "$CUR_VN" ] && VER_OK=0 ;;
      esac
      ;;
  esac
  if [ "$VER_OK" = 0 ]; then
    echo "$(date) start-cp: SD bundle (${SD_VN:-unknown}) older/invalid vs installed (${CUR_VN:-unknown}), skipping auto-sync" >> "$LOG"
  elif (cd /navi/CP_INSTALL && md5sum -c MD5SUMS >/dev/null 2>&1); then
    echo "$(date) start-cp: newer SD bundle detected, auto-updating" >> "$LOG"
    if sh /navi/CP_INSTALL/install.sh >> "$LOG" 2>&1; then
      [ -w /navi ] && echo "$(date) start-cp auto-sync CP_INSTALL OK" >> /navi/cp-appupgrade.log 2>/dev/null
      DHCP_SELF_UPDATED=1 exec "$D/start-cp.sh"
    fi
  fi
fi
echo "$(date) start-cp: ready (waiting for CarLinkit VID 1314)" >> "$LOG"
fails=0
while ! off; do
  if ! has_carlinkit; then
    sleep 2
    continue
  fi
  # Wait up to 20s for aahu/imirror (and their child trees) to yield cleanly, then confirm exit & dongle presence
  w=0
  while [ $w -lt 20 ] && { pidof aahu >/dev/null 2>&1 || pidof imirror >/dev/null 2>&1; }; do sleep 1; w=$((w + 1)); done
  if pidof aahu >/dev/null 2>&1 || pidof imirror >/dev/null 2>&1 || ! has_carlinkit; then
    sleep 2
    continue
  fi
  rotate_live
  echo "$(date) start-cp: CarLinkit detected, launching dhcp" >> "$LOG"
  t0=$(mono_sec)
  "$D/run-dhcp.sh" &
  CPID=$!
  stopped_by_us=0
  miss=0
  rtick=0
  while kill -0 "$CPID" 2>/dev/null; do
    check_navi_paused
    rtick=$((rtick + 1))
    if [ $rtick -ge 90 ]; then rtick=0; rotate_live; fi
    if off; then
      stopped_by_us=1
      kill_tree "$CPID"
      break
    fi
    if has_carlinkit; then
      miss=0
    else
      miss=$((miss + 1))
      # 12s grace covers CarLinkit idle-bus disconnect (~3s) while reacting quickly to unplug
      if [ $miss -ge 6 ]; then
        echo "$(date) start-cp: CarLinkit unplugged, stopping dhcp" >> "$LOG"
        stopped_by_us=1
        kill_tree "$CPID"
        break
      fi
    fi
    sleep 2
  done
  wait "$CPID" 2>/dev/null
  check_navi_paused
  CPID=""
  t1=$(mono_sec)
  if [ $stopped_by_us -eq 0 ] && [ $((t1 - t0)) -lt 30 ]; then
    fails=$((fails + 1))
  else
    fails=0
  fi
  if [ $fails -ge 10 ]; then echo "$(date) start-cp: dhcp keeps exiting, stopped" >> "$LOG"; exit 1; fi
  sleep 3
done
echo "$(date) start-cp: switched off" >> "$LOG"
