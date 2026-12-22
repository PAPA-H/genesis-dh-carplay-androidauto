#!/bin/sh
# Install Dongle-Free iPhone Mirror (imirror) on the DH head unit (/rw_data/imirror).
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
R=${IM_ROOT:-}
SRC=$(cd "$(dirname "$0")" && pwd)
DST=$R/rw_data/imirror
M=$R/home/meego/myip.sh
say() { echo "[iPhone미러 설치] $*"; }
fail() { echo "[iPhone미러 설치] 실패: $*"; exit 1; }
[ -n "$R" ] || [ "$(id -u)" = 0 ] || fail "root 로 실행해야 합니다"
[ -d "$R/rw_data" ] || fail "/rw_data 가 없습니다"
[ -d "$R/home/meego" ] || fail "/home/meego 가 없습니다"
cd "$SRC" || fail "묶음 폴더를 열 수 없습니다"
if command -v md5sum >/dev/null 2>&1; then
  md5sum -c MD5SUMS >/dev/null 2>&1 || { md5sum -c MD5SUMS; fail "묶음 파일이 손상됐습니다"; }
  say "파일 검사 통과"
fi
FILES="imirror run-imirror.sh start-im.sh im-video.sh im-ui.py uninstall.sh imirror.conf.example VERSION"
need=$(( $(cat $FILES | wc -c) / 1024 + 2048 ))
free=$(df -Pk "$R/rw_data" 2>/dev/null | awk 'NR==2 && $4 ~ /^[0-9]+$/ {print $4}')
[ -z "$free" ] || [ "$free" -ge "$need" ] || fail "/rw_data 공간 부족"
mkdir -p "$DST" "$DST/lockdown" || fail "$DST 생성 실패"
chmod 700 "$DST/lockdown" 2>/dev/null || true
for f in $FILES; do
  cp "$SRC/$f" "$DST/.$f.tmp" && mv -f "$DST/.$f.tmp" "$DST/$f" || fail "$f 복사 실패"
done
[ -f "$SRC/MD5SUMS" ] && { cp "$SRC/MD5SUMS" "$DST/.MD5SUMS.tmp" && mv -f "$DST/.MD5SUMS.tmp" "$DST/MD5SUMS" 2>/dev/null; }
chmod 755 "$DST/imirror" "$DST/run-imirror.sh" "$DST/start-im.sh" "$DST/im-video.sh" "$DST/im-ui.py" "$DST/uninstall.sh" || fail "권한 설정 실패"
rm -f "$DST/disable"
if [ -z "$R" ]; then
  rm -f /tmp/im-nativedec-failed /tmp/im-nativedec-transient 2>/dev/null || true
fi
say "파일 복사: $DST ($(cat "$DST/VERSION"))"
if [ ! -f "$M" ]; then
  printf '#!/bin/sh\n' > "$M" || fail "$M 생성 실패"
fi
if grep -q '>>> imirror' "$M"; then
  say "시작 줄은 이미 있음"
else
  [ -s "$M" ] && [ -n "$(tail -c 1 "$M")" ] && printf '\n' >> "$M"
  TMPM="$DST/.myip.tmp"
  if grep -qE '^[[:space:]]*exit([[:space:]]|$)' "$M"; then
    awk '
      !done && /^[ \t]*exit([ \t]|$)/ {
        print "# >>> imirror (iPhone USB Mirror): /rw_data/imirror/uninstall.sh removes this block"
        print "[ -x /rw_data/imirror/start-im.sh ] && /rw_data/imirror/start-im.sh </dev/null >/dev/null 2>&1 &"
        print "# <<< imirror"
        done=1
      }
      { print }
    ' "$M" > "$TMPM" && mv -f "$TMPM" "$M" || fail "$M 갱신 실패"
  else
    cat >> "$M" <<'EOF'
# >>> imirror (iPhone USB Mirror): /rw_data/imirror/uninstall.sh removes this block
[ -x /rw_data/imirror/start-im.sh ] && /rw_data/imirror/start-im.sh </dev/null >/dev/null 2>&1 &
# <<< imirror
EOF
  fi
  say "시작 줄 추가: $M"
fi
chmod 755 "$M"
sync
say "완료. 아이폰 USB 직결 후 [ iPhone Mirror ] 버튼으로 시작 (끄기: /rw_data/imirror/disable)"
