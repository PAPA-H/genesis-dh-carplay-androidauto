#!/bin/sh
# USB-gated Dongle-Free iPhone Mirror supervisor (beta-v1.0).
# 0% CPU while idle: launches imirror+im-ui ONLY when a direct Apple iPhone (05ac:1290..12af) is
# connected AND NO CarLinkit (1314) / Android Auto (18d1) is present.
# Even when launched, imirror remains PASSIVE until user taps [ iPhone Mirror ] button!
# Off switches: /rw_data/imirror/disable OR /navi/IM_INSTALL/disable
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
D=$(cd "$(dirname "$0")" && pwd)
off() { [ -e "$D/disable" ] || [ -e /navi/IM_INSTALL/disable ]; }
off && exit 0
LOG=$D/imirror.log
export IMIRROR_LOG=$LOG
PIDF=/tmp/imirror-start.pid
if [ -f "$PIDF" ]; then
  OLD=$(cat "$PIDF" 2>/dev/null)
  case "$OLD" in ''|*[!0-9]*) ;; *)
    if [ "$OLD" != "$$" ] && [ -r "/proc/$OLD/cmdline" ] && tr '\0' ' ' < "/proc/$OLD/cmdline" 2>/dev/null | grep -q 'start-im\.sh'; then
      exit 0
    fi
  ;; esac
fi
rm -f "$PIDF"
echo $$ > "$PIDF"
IPID=""
mono_sec() { cut -d. -f1 /proc/uptime 2>/dev/null || date +%s; }
rotate_live() {
  if [ -f "$LOG" ] && [ "$(wc -c < "$LOG" 2>/dev/null)" -gt 524288 ]; then
    cp -f "$LOG" "$LOG.old" 2>/dev/null && : > "$LOG"
  fi
}
has_carlinkit_or_aa() {
  for f in /sys/bus/usb/devices/*/idVendor; do
    [ -r "$f" ] || continue
    v=""
    read v < "$f" 2>/dev/null || continue
    [ "$v" = "1314" ] && return 0
    [ "$v" = "18d1" ] && return 0
  done
  pidof dhcp >/dev/null 2>&1 && return 0
  return 1
}
has_iphone() {
  for f in /sys/bus/usb/devices/*/idVendor; do
    [ -r "$f" ] || continue
    v=""
    read v < "$f" 2>/dev/null || continue
    [ "$v" = "05ac" ] || continue
    pf="$(dirname "$f")/idProduct"
    p=""
    read p < "$pf" 2>/dev/null || continue
    case "$p" in
      129[0-9a-fA-F]|12a[0-9a-fA-F]) return 0 ;;
    esac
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
  while [ $w -lt 4 ]; do
    alive=0
    for tok in $ALL; do same_alive "$tok" && alive=1; done
    [ "$alive" = 0 ] && break
    sleep 1; w=$((w + 1))
  done
  for tok in $ALL; do sig_if_same "$tok" KILL; done
  rm -f /tmp/im-active /tmp/im-status.txt /tmp/im.fifo 2>/dev/null
}
UDEV_RULE=/dev/.udev/rules.d/10-dh-imirror-noipod.rules
cleanup_stale_noipod_rule() {
  if [ -f "$UDEV_RULE" ]; then
    rm -f "$UDEV_RULE" 2>/dev/null
    command -v udevadm >/dev/null 2>&1 && udevadm control --reload-rules 2>/dev/null || true
  fi
}
cleanup() {
  [ -n "$IPID" ] && kill_tree "$IPID"
  cleanup_stale_noipod_rule
  rm -f "$PIDF" /tmp/im-active 2>/dev/null
}
trap 'exit 0' INT TERM
trap 'cleanup' EXIT

rotate_live
echo "$(date) start-im: waiting for stock UI" >> "$LOG"
n=0
while [ $n -lt 120 ]; do
  pidof AppHomeMenu >/dev/null 2>&1 && pidof UIStateManagerDaemon >/dev/null 2>&1 && break
  sleep 5; n=$((n + 1))
done
[ -z "${IMIRROR_SELF_UPDATED:-}" ] && sleep 22
# Boot auto-sync if equal-or-newer verified IM_INSTALL exists on SD (never downgrade!)
ver_num() {
  awk '{ if (match($0, /v[0-9]+\.[0-9]+/)) { s=substr($0, RSTART+1, RLENGTH-1); split(s, a, "."); print a[1]*1000 + a[2]; exit } } END { }' "$1" 2>/dev/null
}
if [ -z "${IMIRROR_SELF_UPDATED:-}" ] && [ -f /navi/IM_INSTALL/MD5SUMS ] && [ -f /navi/IM_INSTALL/install.sh ] && ! cmp -s /navi/IM_INSTALL/MD5SUMS "$D/MD5SUMS" 2>/dev/null; then
  SD_VN=$(ver_num /navi/IM_INSTALL/VERSION)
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
    echo "$(date) start-im: SD bundle (${SD_VN:-unknown}) older/invalid vs installed (${CUR_VN:-unknown}), skipping auto-sync" >> "$LOG"
  elif (cd /navi/IM_INSTALL && md5sum -c MD5SUMS >/dev/null 2>&1); then
    echo "$(date) start-im: newer SD bundle detected, auto-updating" >> "$LOG"
    if sh /navi/IM_INSTALL/install.sh >> "$LOG" 2>&1; then
      IMIRROR_SELF_UPDATED=1 exec "$D/start-im.sh"
    fi
  fi
fi
echo "$(date) start-im: ready (passive until direct iPhone 05ac + user tap; yields to CarLinkit/AA)" >> "$LOG"
cleanup_stale_noipod_rule

fails=0
while ! off; do
  if has_carlinkit_or_aa || ! has_iphone; then
    sleep 2
    continue
  fi
  rotate_live
  echo "$(date) start-im: iPhone detected (05ac), launching standby mirror UI" >> "$LOG"
  t0=$(mono_sec)
  "$D/run-imirror.sh" &
  IPID=$!
  stopped_by_us=0
  miss=0
  while kill -0 "$IPID" 2>/dev/null; do
    if off || has_carlinkit_or_aa; then
      echo "$(date) start-im: yielding to CarLinkit/AA or disabled" >> "$LOG"
      stopped_by_us=1
      kill_tree "$IPID"
      break
    fi
    if has_iphone; then
      miss=0
    else
      miss=$((miss + 1))
      # 16s grace covers 0x52 USB re-enumeration cleanly
      if [ $miss -ge 8 ]; then
        echo "$(date) start-im: iPhone unplugged, stopping imirror" >> "$LOG"
        stopped_by_us=1
        kill_tree "$IPID"
        break
      fi
    fi
    sleep 2
  done
  wait "$IPID" 2>/dev/null
  IPID=""
  rm -f /tmp/im-active 2>/dev/null
  t1=$(mono_sec)
  if [ $stopped_by_us -eq 0 ] && [ $((t1 - t0)) -lt 30 ]; then
    fails=$((fails + 1))
  else
    fails=0
  fi
  if [ $fails -ge 10 ]; then echo "$(date) start-im: imirror keeps exiting, stopped" >> "$LOG"; exit 1; fi
  sleep 3
done
cleanup_stale_noipod_rule
echo "$(date) start-im: switched off" >> "$LOG"
