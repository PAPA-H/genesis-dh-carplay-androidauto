#!/bin/sh
# Started in the background at every boot from /home/meego/myip.sh (run by the stock /etc/rc.d/rc.local).
# Coexists with CarPlay (dhcp): yields whenever CarPlay supervisor is active and a CarLinkit dongle
# (VID 1314) is plugged in, or whenever dhcp is running, so CarLinkit handles CarPlay exclusively
# and wired Android phones use aahu.
# Off switches (any one): <this folder>/disable, or AA_INSTALL/disable on the navigation SD card.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
D=$(cd "$(dirname "$0")" && pwd)
off() { [ -e "$D/disable" ] || [ -e /navi/AA_INSTALL/disable ]; }
off && exit 0
LOG=$D/aahu.log
export AAHU_LOG=$LOG
PIDF=/tmp/aahu-start.pid
if [ -f "$PIDF" ]; then
  OLD=$(cat "$PIDF" 2>/dev/null)
  case "$OLD" in ''|*[!0-9]*) ;; *)
    if [ "$OLD" != "$$" ] && [ -r "/proc/$OLD/cmdline" ] && tr '\0' ' ' < "/proc/$OLD/cmdline" 2>/dev/null | grep -q 'start-aa\.sh'; then
      exit 0
    fi
  ;; esac
fi
rm -f "$PIDF"
echo $$ > "$PIDF"
APID=""
mono_sec() { cut -d. -f1 /proc/uptime 2>/dev/null || date +%s; }
cap_voice_err() {
  if [ -f /tmp/aa-voice-err.log ] && [ "$(wc -c < /tmp/aa-voice-err.log 2>/dev/null)" -gt 32768 ]; then
    tail -n 40 /tmp/aa-voice-err.log > /tmp/aa-voice-err.tail 2>/dev/null || true
    cp /dev/null /tmp/aa-voice-err.log 2>/dev/null || true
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
  # Legacy cleanup: NEVER send SIGCONT to a running AppNavi (sig 18 triggers crash handler 0xc99!)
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
rotate_live() {
  if [ -f "$LOG" ] && [ "$(wc -c < "$LOG" 2>/dev/null)" -gt 1000000 ]; then
    cp -f "$LOG" "$LOG.old" 2>/dev/null && cp /dev/null "$LOG" 2>/dev/null
  fi
  if [ -f "$D/hud.log" ] && [ "$(wc -c < "$D/hud.log" 2>/dev/null)" -gt 262144 ]; then
    if cp -f "$D/hud.log" "$D/hud.log.old" 2>/dev/null; then
      cp /dev/null "$D/hud.log" 2>/dev/null
      chown 500:500 "$D/hud.log" "$D/hud.log.old" 2>/dev/null || true
      chmod 666 "$D/hud.log" "$D/hud.log.old" 2>/dev/null || true
    fi
  fi
  if [ -f "$D/video-mode.log" ] && [ "$(wc -c < "$D/video-mode.log" 2>/dev/null)" -gt 65536 ]; then
    cp -f "$D/video-mode.log" "$D/video-mode.log.old" 2>/dev/null && cp /dev/null "$D/video-mode.log" 2>/dev/null
  fi
  cap_voice_err
}
cp_alive() {
  [ -x /rw_data/dhcp/dhcp ] || return 1
  [ ! -e /rw_data/dhcp/disable ] && [ ! -e /navi/CP_INSTALL/disable ] || return 1
  [ -f /tmp/dhcp-start.pid ] || return 1
  CP=$(cat /tmp/dhcp-start.pid 2>/dev/null)
  case "$CP" in ''|*[!0-9]*) return 1 ;; esac
  [ -r "/proc/$CP/cmdline" ] && tr '\0' ' ' < "/proc/$CP/cmdline" 2>/dev/null | grep -q 'start-cp\.sh'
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
im_active() {
  [ -f /tmp/im-active ] || return 1
  IP=$(cat /tmp/im-active 2>/dev/null)
  case "$IP" in ''|*[!0-9]*) return 1 ;; esac
  [ -r "/proc/$IP/cmdline" ] && tr '\0' ' ' < "/proc/$IP/cmdline" 2>/dev/null | grep -qE 'im-ui\.py|imirror'
}
should_yield() {
  has_carlinkit && cp_alive && return 0
  pidof dhcp >/dev/null 2>&1 && return 0
  im_active && return 0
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
  resume_recorded_navi
  rm -rf /tmp/aa-voice.lock 2>/dev/null
}
cleanup() {
  [ -n "$APID" ] && kill_tree "$APID"
  [ -n "${OPLOG_PID:-}" ] && kill "$OPLOG_PID" 2>/dev/null
  resume_recorded_navi
  rm -f "$PIDF"
}
trap 'exit 0' INT TERM
trap 'cleanup' EXIT

# Clear any leftover root-owned OEM upgrade_pass/upgrade_fail flags so stock UI never repeats "Update completed" on reboot
rm -f /rw_data/home/meego/upgrade_pass /rw_data/home/meego/upgrade_fail /home/meego/upgrade_pass /home/meego/upgrade_fail 2>/dev/null || true
rotate_live
echo "$(date) start-aa: waiting for the stock UI" >> "$LOG"
n=0
while [ $n -lt 120 ]; do                 # up to 10 minutes
  pidof AppHomeMenu >/dev/null 2>&1 && pidof UIStateManagerDaemon >/dev/null 2>&1 && break
  sleep 5; n=$((n + 1))
done
[ -z "${AAHU_SELF_UPDATED:-}" ] && sleep 20  # let the home screen settle
# Boot auto-sync: if SD /navi/AA_INSTALL has an equal-or-newer verified bundle, self-update once (never downgrade!)
ver_num() {
  awk '{ if (match($0, /R[0-9]+\.[0-9]+\.[0-9]+/)) { s=substr($0, RSTART+1, RLENGTH-1); split(s, a, "."); print 1000000 + a[1]*10000 + a[2]*100 + a[3]; exit } if (match($0, /v[0-9]+\.[0-9]+/)) { s=substr($0, RSTART+1, RLENGTH-1); split(s, a, "."); print a[1]*1000 + a[2]; exit } } END { }' "$1" 2>/dev/null
}
if [ -z "${AAHU_SELF_UPDATED:-}" ] && [ -f /navi/AA_INSTALL/MD5SUMS ] && [ -f /navi/AA_INSTALL/install.sh ] && ! cmp -s /navi/AA_INSTALL/MD5SUMS "$D/MD5SUMS" 2>/dev/null; then
  SD_VN=$(ver_num /navi/AA_INSTALL/VERSION)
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
    echo "$(date) start-aa: SD bundle (${SD_VN:-unknown}) older/invalid vs installed (${CUR_VN:-unknown}), skipping auto-sync" >> "$LOG"
  elif (cd /navi/AA_INSTALL && md5sum -c MD5SUMS >/dev/null 2>&1); then
    echo "$(date) start-aa: newer SD bundle detected, auto-updating" >> "$LOG"
    if sh /navi/AA_INSTALL/install.sh >> "$LOG" 2>&1; then
      [ -w /navi ] && echo "$(date) start-aa auto-sync AA_INSTALL OK" >> /navi/cp-appupgrade.log 2>/dev/null
      AAHU_SELF_UPDATED=1 exec "$D/start-aa.sh"
    fi
  fi
fi
echo "$(date) start-aa: ready (yields to CarLinkit VID 1314 when start-cp alive)" >> "$LOG"
# One-shot parked boot log export to /navi/DH_LOGS (runs ONCE per boot right after UI settles,
# BEFORE dump_oplog rotates op-latest.log -> op-prev.log, so previous drive logs are saved even
# without pressing Update; immediately restores original RO mount via subshell trap).
export_boot_logs_once() {
  [ -f /tmp/aa-boot-log-exported ] && return 0
  [ -e "$D/disable-boot-log" ] || [ -e /navi/AA_INSTALL/disable-boot-log ] && return 0
  grep -q ' /navi ' /proc/mounts 2>/dev/null || return 0
  : > /tmp/aa-boot-log-exported 2>/dev/null || true
  (
    WAS_RO=$(awk '$2=="/navi" && $4 ~ /^ro(,|$)/{print 1; exit}' /proc/mounts 2>/dev/null)
    restore_ro() {
      sync 2>/dev/null || true
      [ "$WAS_RO" = 1 ] && mount -o remount,ro /navi 2>/dev/null || true
    }
    trap 'restore_ro' EXIT INT TERM
    if [ ! -w /navi ]; then
      mount -o remount,rw /navi 2>/dev/null || exit 0
    fi
    [ -w /navi ] && mkdir -p /navi/DH_LOGS 2>/dev/null || exit 0
    for f in /rw_data/aahu/op-latest.log /rw_data/aahu/op-prev.log; do
      if [ -f "$f" ]; then
        bn=$(basename "$f")
        cp -f "$f" "/navi/DH_LOGS/$bn.tmp" 2>/dev/null && mv -f "/navi/DH_LOGS/$bn.tmp" "/navi/DH_LOGS/$bn" 2>/dev/null || true
      fi
    done
    [ -f /rw_data/aahu/bus-diag.log ] && cp -f /rw_data/aahu/bus-diag.log /navi/DH_LOGS/bus-diag-aahu.log 2>/dev/null || true
    [ -f /rw_data/dhcp/bus-diag.log ] && cp -f /rw_data/dhcp/bus-diag.log /navi/DH_LOGS/bus-diag-dhcp.log 2>/dev/null || true
    {
      echo "=== BOOT LOG SNAPSHOT $(date 2>/dev/null) up=$(cut -d' ' -f1 /proc/uptime 2>/dev/null) ==="
      echo "--- version ---"; cat /rw_data/aahu/VERSION /rw_data/dhcp/VERSION /rw_data/imirror/VERSION 2>/dev/null
      echo "--- /proc/mounts ---"; grep -E 'navi|rw_data|media|sd[a-z]|mmc' /proc/mounts 2>/dev/null
      echo "--- /etc/mtab ---"; grep -E 'navi|rw_data|media|sd[a-z]|mmc' /etc/mtab 2>/dev/null
      echo "--- ps ---"; (ps -ef 2>/dev/null || ps 2>/dev/null) | grep -E 'aahu|dh-h264dec|dhcp|dh-ui|aa-hud|aa-mix|gst-launch|AppNavi|AppHome|AppSettings|UIStateManager' | grep -v grep
      echo "--- dmesg (mmc/fat/navi/usb tail 50) ---"; dmesg 2>/dev/null | grep -v 'Overlay2 Check failed' | grep -iE 'mmc|fat|vfat|navi|io error|readonly|remount|usb|emgd|vaapi|mixvideo|segfault|oom' | tail -n 50
      for tf in /rw_data/aahu/video-mode.log /rw_data/dhcp/video-mode.log /rw_data/cp-appupgrade.log /rw_data/aahu/aahu.log /rw_data/aahu/dh-ui.log /rw_data/dhcp/dhcp.log /rw_data/dhcp/dh-ui.log /rw_data/aahu/hud.log /rw_data/dhcp/hud.log; do
        [ -f "$tf" ] || continue
        echo "--- $tf (tail 100) ---"
        tail -n 100 "$tf" 2>/dev/null
      done
    } > /navi/DH_LOGS/boot-snapshot.tmp 2>/dev/null && mv -f /navi/DH_LOGS/boot-snapshot.tmp /navi/DH_LOGS/boot-snapshot.log 2>/dev/null || true
  ) </dev/null >/dev/null 2>&1
}
export_boot_logs_once
# Optional one-shot Phase-1 READ-ONLY HUD diagnostic capture (only runs if /navi/HUD_CAPTURE/ARMED exists)
if [ -f /navi/HUD_CAPTURE/ARMED ] && [ -f /navi/HUD_CAPTURE/run.sh ]; then
  sh /navi/HUD_CAPTURE/run.sh </dev/null >/dev/null 2>&1 &
fi

# Periodic lightweight operational telemetry mirror to SD (/navi/DH_LOGS/op-latest.log)
# Runs in a guarded nice -n 19 background subshell every 180s (first snapshot ~20s after boot),
# building in RAM /tmp first so active video/touch and the 2s supervisor loop never stall.
OPLOG_TICK=80
OPLOG_PID=""
dump_oplog() {
  [ -e "$D/disable-oplog" ] || [ -e /navi/AA_INSTALL/disable-oplog ] && return 0
  if [ -n "${OPLOG_PID:-}" ] && kill -0 "$OPLOG_PID" 2>/dev/null; then
    return 0
  fi
  (
    nice -n 19 sh -c '
      SIG=$(wc -c /rw_data/aahu/bus-diag.log /rw_data/dhcp/bus-diag.log /rw_data/aahu/aahu.log /rw_data/aahu/dh-ui.log /rw_data/aahu/hud.log /rw_data/aahu/video-mode.log /rw_data/aahu/mic-diag.log /rw_data/dhcp/dhcp.log /rw_data/dhcp/hud.log /rw_data/dhcp/dh-ui.log /rw_data/dhcp/video-mode.log /rw_data/dhcp/mic-diag.log /rw_data/imirror/imirror.log /rw_data/imirror/im-ui.log /rw_data/imirror/video-mode.log /tmp/im-status.txt 2>/dev/null | tr "\n" " ")
      LAST=$(cat /tmp/aa-oplog.sig 2>/dev/null || true)
      LAST_SD=$(cat /tmp/aa-oplog-sd.sig 2>/dev/null || true)
      # SAFETY: NEVER force-remount /navi RW while driving (protects OEM map SD from ignition-off FAT corruption!).
      # Always save safely to internal journaled ext4 (/rw_data/aahu/op-latest.log); mirror to /navi/DH_LOGS ONLY
      # if /navi is ALREADY mounted RW. AppUpgrade exports /rw_data/aahu/op-latest.log to SD when parked!
      SD_WRITABLE=0
      if grep -q " /navi " /proc/mounts 2>/dev/null && [ -w /navi ] && mkdir -p /navi/DH_LOGS 2>/dev/null; then
        SD_WRITABLE=1
      fi
      if [ "$SIG" = "$LAST" ]; then
        if [ "$SD_WRITABLE" = 1 ] && [ "$SIG" != "$LAST_SD" ] && [ -f /rw_data/aahu/op-latest.log ]; then
          cp -f /rw_data/aahu/op-latest.log /navi/DH_LOGS/op-latest.tmp 2>/dev/null && mv -f /navi/DH_LOGS/op-latest.tmp /navi/DH_LOGS/op-latest.log 2>/dev/null && printf "%s" "$SIG" > /tmp/aa-oplog-sd.sig 2>/dev/null && sync 2>/dev/null
        fi
        exit 0
      fi
      if [ ! -f /tmp/aa-oplog-rotated ]; then
        if [ -f /rw_data/aahu/op-latest.log ]; then
          mv -f /rw_data/aahu/op-latest.log /rw_data/aahu/op-prev.log 2>/dev/null || true
        fi
        : > /tmp/aa-oplog-rotated 2>/dev/null || true
      fi
      RTMP=/tmp/op-latest.tmp
      DMESG_ALL=/tmp/aa-dmesg.tmp
      DMESG_CLEAN=/tmp/aa-dmesg-clean.tmp
      rm -f "$RTMP" "$DMESG_ALL" "$DMESG_CLEAN" /tmp/aa-audio-hw-op.tmp /tmp/aa-oplog.sig.tmp
      dmesg 2>/dev/null > "$DMESG_ALL"
      grep -v "Overlay2 Check failed" "$DMESG_ALL" > "$DMESG_CLEAN" 2>/dev/null || cp -f "$DMESG_ALL" "$DMESG_CLEAN" 2>/dev/null || true
      {
        echo "=== DH OP-LOG SNAPSHOT $(date 2>/dev/null) up=$(cut -d" " -f1 /proc/uptime 2>/dev/null) ==="
        echo "--- version ---"; cat /rw_data/aahu/VERSION /rw_data/dhcp/VERSION /rw_data/imirror/VERSION 2>/dev/null
        echo "--- res/im status ---"; printf "active-res=%s active-dec=%s has-mixvideo=%s mixvideo-fail=%s nativedec-fail=%s im-nativedec-fail=%s im-status=%s cp-active-dec=%s cp-mixvideo-fail=%s cp-nativedec-fail=%s\n" "$(cat /tmp/aa-active-res 2>/dev/null || echo unknown)" "$(cat /tmp/aa-active-dec 2>/dev/null || echo none)" "$([ -f /tmp/aa-has-mixvideo ] && echo 1 || echo 0)" "$(cat /tmp/aa-mixvideo-failed 2>/dev/null || echo none)" "$(cat /tmp/aa-nativedec-failed 2>/dev/null || echo none)" "$(cat /tmp/im-nativedec-failed 2>/dev/null || echo none)" "$(cat /tmp/im-status.txt 2>/dev/null || echo none)" "$(cat /tmp/cp-active-dec 2>/dev/null || echo none)" "$(cat /tmp/cp-mixvideo-failed 2>/dev/null || echo none)" "$(cat /tmp/cp-nativedec-failed 2>/dev/null || echo none)"
        echo "--- uptime / load / mem ---"
        cat /proc/uptime /proc/loadavg 2>/dev/null
        free 2>/dev/null || head -n 5 /proc/meminfo 2>/dev/null
        df -h /rw_data /navi /tmp 2>/dev/null
        echo "--- ps (top 15 unfiltered CPU) ---"
        (ps -eo pid,pcpu,pmem,rss,comm --sort=-pcpu 2>/dev/null || ps -eo pid,pcpu,pmem,rss,comm 2>/dev/null) | head -n 16
        echo "--- ps (AA/CP/OEM) ---"
        (ps -eo pid,ppid,pcpu,pmem,rss,args 2>/dev/null || ps -ef 2>/dev/null || ps 2>/dev/null) | grep -E "PID|aahu|dh-h264dec|dhcp|imirror|im-ui|dh-ui|aa-hud|aa-mix|aa-mic|arecord|aplay|gst-launch|start-aa|start-cp|start-im|AppNavi|AppMedia|AppVR|Overlay2|Xorg" | grep -v grep
        echo "--- usb ---"
        for vf in /sys/bus/usb/devices/*/idVendor; do [ -r "$vf" ] && echo "$(dirname "$vf"): $(cat "$vf"):$(cat "$(dirname "$vf")/idProduct" 2>/dev/null)"; done
        echo "--- video mode log (Xv candidates + tail 40) ---"
        grep -hE "Xv adaptor|Xv candidate|Xv grabbed|preferred Xv" /rw_data/aahu/video-mode.log /rw_data/dhcp/video-mode.log /rw_data/imirror/video-mode.log 2>/dev/null | tail -n 24 || true
        tail -n 40 /rw_data/aahu/video-mode.log /tmp/aa-video-mode.log /rw_data/dhcp/video-mode.log /rw_data/imirror/video-mode.log 2>/dev/null || true
        echo "--- audio now (live) ---"
        echo "pcm0p: $(head -n 2 /proc/asound/card0/pcm0p/sub0/status 2>/dev/null | tr "\n" " ")"
        amixer -c 0 cget numid=3 2>/dev/null | tr "\n" " "; echo
        echo "--- audio / mic controls (cached dump, switches may differ now) ---"
        if [ ! -f /tmp/aa-audio-hw.txt ] || { [ -f /tmp/aa-mic-err.log ] && [ /tmp/aa-mic-err.log -nt /tmp/aa-audio-hw.txt ]; }; then
          {
            cat /etc/asound.conf 2>/dev/null || true
            grep -rn "vr_chan" /etc/asound* /usr/share/alsa/ /home/meego/.asoundrc 2>/dev/null | head -n 30 || true
            arecord -L 2>/dev/null | head -n 40 || true
            arecord -l 2>/dev/null || true
            aplay -l 2>/dev/null || true
            amixer -c 0 scontrols 2>/dev/null || true
            amixer -c 0 contents 2>/dev/null | head -n 120 || true
            amixer -c 1 scontrols 2>/dev/null || true
            amixer -c 1 contents 2>/dev/null | head -n 80 || true
          } > /tmp/aa-audio-hw-op.tmp 2>/dev/null && mv -f /tmp/aa-audio-hw-op.tmp /tmp/aa-audio-hw.txt 2>/dev/null
        fi
        cat /tmp/aa-audio-hw.txt 2>/dev/null || true
        if [ -f /rw_data/aahu/mic-diag.log ]; then
          echo "--- mic-diag.log (tail 80) ---"
          tail -n 80 /rw_data/aahu/mic-diag.log 2>/dev/null
        fi
        if [ -f /rw_data/dhcp/mic-diag.log ]; then
          echo "--- dhcp mic-diag.log (tail 80) ---"
          tail -n 80 /rw_data/dhcp/mic-diag.log 2>/dev/null
        fi
        if [ -f /tmp/aa-mic-err.log ]; then
          echo "--- aa-mic-err (filtered) ---"
          tail -n 40 /tmp/aa-mic-err.log 2>/dev/null
        fi
        if [ -f /tmp/cp-mic-err.log ]; then
          echo "--- cp-mic-err (filtered) ---"
          tail -n 40 /tmp/cp-mic-err.log 2>/dev/null
        fi
        if [ -f /tmp/aa-voice-err.log ]; then
          echo "--- aa-voice-err (filtered) ---"
          tail -n 40 /tmp/aa-voice-err.log 2>/dev/null
        fi
        echo "--- dmesg (Overlay2 summary + storage/mmc/FAT/IO tail 30) ---"
        awk "/Overlay2 Check failed/{n++; if(n==1) f=\$0; l=\$0} END{if(n>0) printf \"Overlay2 Check failed suppressed: count=%d first=%s last=%s\n\", n, f, l; else print \"Overlay2 Check failed suppressed: count=0\"}" "$DMESG_ALL" 2>/dev/null
        grep -iE "mmc|fat|io error|crc|blk_update|remount-ro|ext4|jbd2|readonly" "$DMESG_CLEAN" 2>/dev/null | tail -n 30
        echo "--- dmesg (usb/audio/gfx/err tail 40, Overlay2 spam filtered) ---"
        grep -iE "usb|ehci|ohci|uhci|usbfs|reset|disconnect|over-current|alsa|hda|cirrus|emgd|vaapi|overlay|oom|killed|segfault|05ac|18d1|04e8|idVendor=1314|1314:" "$DMESG_CLEAN" 2>/dev/null | tail -n 40
        echo "--- dmesg (raw tail 25, Overlay2 spam filtered) ---"
        tail -n 25 "$DMESG_CLEAN" 2>/dev/null
        echo "--- key findings (pcm owner / dropped prompts / CP route data) ---"
        grep -hE "pcm owner|prompt dropped|navi.200.|HUD: req|hud: |stock navi voice|audio device|mic source|mic owner" /rw_data/aahu/aahu.log /rw_data/dhcp/dhcp.log 2>/dev/null | tail -n 80
        for lf in /rw_data/aahu/bus-diag.log /rw_data/dhcp/bus-diag.log; do
          [ -f "$lf" ] || continue
          echo "--- $lf (tail 400) ---"
          tail -n 400 "$lf" 2>/dev/null
        done
        for lf in /rw_data/aahu/aahu.log /rw_data/aahu/dh-ui.log /rw_data/aahu/hud.log /rw_data/dhcp/dhcp.log /rw_data/dhcp/hud.log /rw_data/dhcp/dh-ui.log /rw_data/imirror/imirror.log /rw_data/imirror/im-ui.log; do
          [ -f "$lf" ] || continue
          echo "--- $lf (tail 150) ---"
          tail -n 150 "$lf" 2>/dev/null
        done
      } > "$RTMP" 2>/dev/null && cp -f "$RTMP" /rw_data/aahu/op-latest.tmp 2>/dev/null && mv -f /rw_data/aahu/op-latest.tmp /rw_data/aahu/op-latest.log 2>/dev/null && printf "%s" "$SIG" > /tmp/aa-oplog.sig.tmp 2>/dev/null && mv -f /tmp/aa-oplog.sig.tmp /tmp/aa-oplog.sig 2>/dev/null
      if [ "$SD_WRITABLE" = 1 ] && [ -f /rw_data/aahu/op-latest.log ]; then
        cp -f /rw_data/aahu/op-latest.log /navi/DH_LOGS/op-latest.tmp 2>/dev/null && mv -f /navi/DH_LOGS/op-latest.tmp /navi/DH_LOGS/op-latest.log 2>/dev/null && printf "%s" "$SIG" > /tmp/aa-oplog-sd.sig 2>/dev/null && sync 2>/dev/null
      fi
      rm -f "$RTMP" "$DMESG_ALL" "$DMESG_CLEAN" 2>/dev/null
    ' </dev/null >/dev/null 2>&1
  ) &
  OPLOG_PID=$!
}

fails=0
VERR_TICK=0
while ! off; do
  check_navi_paused
  if should_yield; then
    OPLOG_TICK=$((OPLOG_TICK + 1))
    if [ $OPLOG_TICK -ge 90 ]; then OPLOG_TICK=0; rotate_live; dump_oplog; fi
    sleep 2
    continue
  fi
  rotate_live
  t0=$(mono_sec)
  "$D/run-aahu.sh" &
  APID=$!
  stopped_by_us=0
  while kill -0 "$APID" 2>/dev/null; do
    check_navi_paused
    VERR_TICK=$((VERR_TICK + 1))
    if [ $VERR_TICK -ge 5 ]; then VERR_TICK=0; cap_voice_err; fi
    OPLOG_TICK=$((OPLOG_TICK + 1))
    if [ $OPLOG_TICK -ge 90 ]; then OPLOG_TICK=0; rotate_live; dump_oplog; fi
    if off; then
      stopped_by_us=1
      kill_tree "$APID"
      break
    fi
    if should_yield; then
      if im_active; then
        echo "$(date) start-aa: iPhone Mirror active, yielding" >> "$LOG"
      else
        echo "$(date) start-aa: CarLinkit/dhcp detected, yielding to CarPlay" >> "$LOG"
      fi
      stopped_by_us=1
      kill_tree "$APID"
      break
    fi
    sleep 2
  done
  wait "$APID" 2>/dev/null
  APID=""
  check_navi_paused
  dump_oplog
  t1=$(mono_sec)
  if [ $stopped_by_us -eq 0 ] && [ $((t1 - t0)) -lt 30 ]; then
    fails=$((fails + 1))
  else
    fails=0
  fi
  if [ $fails -ge 10 ]; then echo "$(date) start-aa: aahu keeps exiting, stopped" >> "$LOG"; exit 1; fi
  sleep 3
done
echo "$(date) start-aa: switched off" >> "$LOG"
