#!/bin/sh
# Install Android Auto (aahu) on the DH head unit. Run as root from the bundle folder, e.g.
#   sh /navi/AA_INSTALL/install.sh
# Touches nothing signed: copies files to /rw_data/aahu (writable partition) and adds one start line
# to /home/meego/myip.sh, which the stock /etc/rc.d/rc.local runs at every boot. Undo: uninstall.sh.
# AA_ROOT=<dir> runs it against a test tree instead of /.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
R=${AA_ROOT:-}
SRC=$(cd "$(dirname "$0")" && pwd)
DST=$R/rw_data/aahu
M=$R/home/meego/myip.sh
say() { echo "[AA 설치] $*"; }
fail() { echo "[AA 설치] 실패: $*"; exit 1; }
[ -n "$R" ] || [ "$(id -u)" = 0 ] || fail "root 로 실행해야 합니다"
[ -d "$R/rw_data" ] || fail "/rw_data 가 없습니다"
[ -d "$R/home/meego" ] || fail "/home/meego 가 없습니다"
cd "$SRC" || fail "묶음 폴더를 열 수 없습니다"
if [ "${AA_SKIP_MD5:-0}" != "1" ] && command -v md5sum >/dev/null 2>&1; then
  md5sum -c MD5SUMS >/dev/null 2>&1 || { md5sum -c MD5SUMS; fail "묶음 파일이 손상됐습니다"; }
  say "파일 검사 통과"
fi
FILES="aahu dh-h264dec libdh-mixwin.so dh-arbiter.py run-aahu.sh start-aa.sh aa-video.sh aa-voice.sh aa-mic.sh aa-mix.py aa-hud.py dh-ui.py uninstall.sh use-usb aahu.conf.example VERSION"
# room for the files (rounded up KB) + 3 MB for the log (aahu.log + aahu.log.old)
need=$(( ( $(cat $FILES | wc -c) + 1023 ) / 1024 + 3072 ))
free=$(df -Pk "$R/rw_data" 2>/dev/null | awk 'NR==2 && $4 ~ /^[0-9]+$/ {print $4}')
say "/rw_data 남은 공간 ${free:-알 수 없음} KB, 필요 ${need} KB"
[ -z "$free" ] || [ "$free" -ge "$need" ] || fail "/rw_data 공간이 부족합니다 (남은 ${free} KB, 필요 ${need} KB)"
mkdir -p "$DST" || fail "$DST 를 만들 수 없습니다"
# Atomic per-file replacement (copy to .tmp then mv so running executables/scripts are never truncated!)
for f in $FILES; do
  cp "$SRC/$f" "$DST/.$f.tmp" && mv -f "$DST/.$f.tmp" "$DST/$f" || fail "$f 복사 실패"
done
cp "$SRC/dh-arbiter.py" "$R/rw_data/.dh-arbiter.py.tmp" && mv -f "$R/rw_data/.dh-arbiter.py.tmp" "$R/rw_data/dh-arbiter.py" || fail "dh-arbiter.py 복사 실패"
chmod 755 "$DST/aahu" "$DST/dh-h264dec" "$DST/libdh-mixwin.so" "$DST/dh-arbiter.py" "$DST/run-aahu.sh" "$DST/start-aa.sh" "$DST/aa-video.sh" "$DST/aa-voice.sh" "$DST/aa-mic.sh" "$DST/aa-mix.py" "$DST/aa-hud.py" "$DST/dh-ui.py" "$DST/uninstall.sh" "$R/rw_data/dh-arbiter.py" || fail "권한 설정 실패"
if [ "${DH_PRESERVE_DISABLE:-0}" != "1" ]; then
  rm -f "$DST/disable" "$DST/auto-480p" "$DST/res-mode" 2>/dev/null || true
else
  rm -f "$DST/auto-480p" "$DST/res-mode" 2>/dev/null || true
fi
if [ -z "$R" ]; then
  rm -f /tmp/aa-res-480p /tmp/aa-nativedec-failed /tmp/aa-nativedec-transient /tmp/aa-mixvideo-failed 2>/dev/null || true
  "$DST/dh-h264dec" -b /dev/null >/dev/null 2>&1
  DRC=$?
  case "$DRC" in
    0) say "dh-h264dec 실행 점검 통과" ;;
    126|127|132)
      say "경고: dh-h264dec 점검 rc=$DRC -> gst-launch 폴백으로 자동 전환"
      printf 'smoke_rc=%s\n' "$DRC" > /tmp/aa-nativedec-failed 2>/dev/null || true
      ;;
  esac
fi
say "파일 복사: $DST ($(cat "$DST/VERSION"))"
if [ ! -f "$M" ]; then
  printf '#!/bin/sh\n' > "$M" || fail "$M 를 만들 수 없습니다"
  : > "$DST/created-myip"
  say "$M 새로 만듦"
fi
[ -f "$DST/myip.sh.before-aa" ] || cp -p "$M" "$DST/myip.sh.before-aa"
if grep -q '>>> aahu' "$M"; then
  say "시작 줄은 이미 있음"
else
  # Ensure trailing newline and insert before any final "exit" line
  [ -s "$M" ] && [ -n "$(tail -c 1 "$M")" ] && printf '\n' >> "$M"
  TMPM="$DST/.myip.tmp"
  if grep -qE '^[[:space:]]*exit([[:space:]]|$)' "$M"; then
    awk '
      !done && /^[ \t]*exit([ \t]|$)/ {
        print "# >>> aahu (Android Auto): /rw_data/aahu/uninstall.sh removes this block"
        print "[ -x /rw_data/aahu/start-aa.sh ] && /rw_data/aahu/start-aa.sh </dev/null >/dev/null 2>&1 &"
        print "# <<< aahu"
        done=1
      }
      { print }
    ' "$M" > "$TMPM" && mv -f "$TMPM" "$M" || fail "$M 갱신 실패"
  else
    cat >> "$M" <<'EOF'
# >>> aahu (Android Auto): /rw_data/aahu/uninstall.sh removes this block
[ -x /rw_data/aahu/start-aa.sh ] && /rw_data/aahu/start-aa.sh </dev/null >/dev/null 2>&1 &
# <<< aahu
EOF
  fi
  say "시작 줄 추가: $M"
fi
chmod 755 "$M"
# Commit MD5SUMS LAST so interrupted installs are always detected and repaired by auto-sync
[ -f "$SRC/MD5SUMS" ] && { cp "$SRC/MD5SUMS" "$DST/.MD5SUMS.tmp" && mv -f "$DST/.MD5SUMS.tmp" "$DST/MD5SUMS" || fail "MD5SUMS 기록 실패"; }
sync
say "완료. 다음 부팅부터 자동 실행됩니다 (지금 시작: /rw_data/aahu/start-aa.sh &)"
say "끄기: touch /rw_data/aahu/disable  또는 SD카드 AA_INSTALL 폴더에 disable 파일"
