#!/bin/sh
# Install Wired Native CarPlay (dhwc) on the DH head unit. Run as root from WC_INSTALL.
# Preserves /rw_data/dhwc/mfi/ and /rw_data/dhwc/lockdown/ across updates!
# WC_ROOT=<dir> runs against a test tree instead of /.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
R=${WC_ROOT:-}
SRC=$(cd "$(dirname "$0")" && pwd)
DST=$R/rw_data/dhwc
M=$R/home/meego/myip.sh
say() { echo "[Wired CarPlay 설치] $*"; }
fail() { echo "[Wired CarPlay 설치] 실패: $*"; exit 1; }
[ -n "$R" ] || [ "$(id -u)" = 0 ] || fail "root 로 실행해야 합니다"
[ -d "$R/rw_data" ] || fail "/rw_data 가 없습니다"
[ -d "$R/home/meego" ] || fail "/home/meego 가 없습니다"
cd "$SRC" || fail "묶음 폴더를 열 수 없습니다"
if [ "${WC_SKIP_MD5:-0}" != "1" ] && command -v md5sum >/dev/null 2>&1; then
  md5sum -c MD5SUMS >/dev/null 2>&1 || { md5sum -c MD5SUMS; fail "묶음 파일이 손상됐습니다"; }
  say "파일 검사 통과"
fi
FILES="dhwc dh-arbiter.py run-dhwc.sh start-wc.sh aa-hud.py dh-ui.py uninstall.sh wc.conf.example VERSION"
need=$(( ( $(cat $FILES | wc -c) + 1023 ) / 1024 + 2048 ))
free=$(df -Pk "$R/rw_data" 2>/dev/null | awk 'NR==2 && $4 ~ /^[0-9]+$/ {print $4}')
[ -z "$free" ] || [ "$free" -ge "$need" ] || fail "/rw_data 공간이 부족합니다"
mkdir -p "$DST" "$DST/mfi" "$DST/lockdown" || fail "$DST 를 만들 수 없습니다"
chmod 700 "$DST/mfi" "$DST/lockdown" 2>/dev/null || true

# Atomic per-file replacement (never truncates running binaries/scripts; preserves mfi/ and lockdown/)
for f in $FILES; do
  cp "$SRC/$f" "$DST/.$f.tmp" && mv -f "$DST/.$f.tmp" "$DST/$f" || fail "$f 복사 실패"
done
cp "$SRC/dh-arbiter.py" "$R/rw_data/.dh-arbiter.py.tmp" && mv -f "$R/rw_data/.dh-arbiter.py.tmp" "$R/rw_data/dh-arbiter.py" || fail "dh-arbiter.py 복사 실패"
chmod 755 "$DST/dhwc" "$DST/dh-arbiter.py" "$DST/run-dhwc.sh" "$DST/start-wc.sh" "$DST/aa-hud.py" "$DST/dh-ui.py" "$DST/uninstall.sh" "$R/rw_data/dh-arbiter.py" || fail "권한 설정 실패"

# Import optional user-provided MFi credentials (strict 0600, preserved across upgrades)
for mf in accessory.p7b accessory.pk8; do
  if [ -f "$SRC/mfi/$mf" ]; then
    cp "$SRC/mfi/$mf" "$DST/mfi/.$mf.tmp" && chmod 600 "$DST/mfi/.$mf.tmp" && mv -f "$DST/mfi/.$mf.tmp" "$DST/mfi/$mf"
  fi
done

if [ "${DH_PRESERVE_DISABLE:-0}" != "1" ]; then
  rm -f "$DST/disable" 2>/dev/null || true
fi

# Retire legacy imirror (IM_INSTALL) cleanly if present
if [ -d "$R/rw_data/imirror" ]; then
  : > "$R/rw_data/imirror/disable" 2>/dev/null || true
fi

if [ ! -f "$M" ]; then
  printf '#!/bin/sh\n' > "$M" || fail "$M 를 만들 수 없습니다"
  : > "$DST/created-myip"
fi
[ -f "$DST/myip.sh.before-wc" ] || cp -p "$M" "$DST/myip.sh.before-wc"

# Remove legacy imirror block from myip.sh
if grep -q '>>> imirror' "$M" 2>/dev/null; then
  awk '/# >>> imirror/{skip=1;next} /# <<< imirror/{skip=0;next} !skip{print}' "$M" > "$DST/.myip.clean" && mv -f "$DST/.myip.clean" "$M"
fi

if grep -q '>>> dhwc' "$M"; then
  say "시작 줄은 이미 있음"
else
  [ -s "$M" ] && [ -n "$(tail -c 1 "$M")" ] && printf '\n' >> "$M"
  TMPM="$DST/.myip.tmp"
  if grep -qE '^[[:space:]]*exit([[:space:]]|$)' "$M"; then
    awk '
      !done && /^[ \t]*exit([ \t]|$)/ {
        print "# >>> dhwc (Wired CarPlay): /rw_data/dhwc/uninstall.sh removes this block"
        print "[ -x /rw_data/dhwc/start-wc.sh ] && /rw_data/dhwc/start-wc.sh </dev/null >/dev/null 2>&1 &"
        print "# <<< dhwc"
        done=1
      }
      { print }
    ' "$M" > "$TMPM" && mv -f "$TMPM" "$M" || fail "$M 갱신 실패"
  else
    cat >> "$M" <<'EOF'
# >>> dhwc (Wired CarPlay): /rw_data/dhwc/uninstall.sh removes this block
[ -x /rw_data/dhwc/start-wc.sh ] && /rw_data/dhwc/start-wc.sh </dev/null >/dev/null 2>&1 &
# <<< dhwc
EOF
  fi
  say "시작 줄 추가: $M"
fi
chmod 755 "$M"
# Commit MD5SUMS LAST so interrupted installs are always detected and repaired by auto-sync
[ -f "$SRC/MD5SUMS" ] && { cp "$SRC/MD5SUMS" "$DST/.MD5SUMS.tmp" && mv -f "$DST/.MD5SUMS.tmp" "$DST/MD5SUMS" || fail "MD5SUMS 기록 실패"; }
sync
say "완료: $DST ($(cat "$DST/VERSION"))"
