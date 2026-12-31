#!/bin/sh
# Uninstall Wired Native CarPlay (dhwc) cleanly from /rw_data/dhwc and /home/meego/myip.sh.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
R=${WC_ROOT:-}
DST=$R/rw_data/dhwc
M=$R/home/meego/myip.sh
if [ -f "$M" ]; then
  awk '/# >>> dhwc/{skip=1;next} /# <<< dhwc/{skip=0;next} !skip{print}' "$M" > "$M.wc-rm" && mv -f "$M.wc-rm" "$M"
  chmod 755 "$M" 2>/dev/null || true
fi
rm -rf "$DST" 2>/dev/null || true
sync
echo "[Wired CarPlay 제거] 완료"
