#!/bin/sh
# Wired Native CarPlay (dhwc) session runner invoked ONLY by dh-arbiter.py.
# Inherits unique DH_SESSION=<token> so arbiter STOPPING guarantees zero leftover processes.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
D=$(cd "$(dirname "$0")" && pwd)
LOG=$D/dhwc.log
export DHWC_LOG=$LOG

# Rotate dhwc.log at 512KB
if [ -f "$LOG" ] && [ "$(wc -c < "$LOG" 2>/dev/null)" -gt 524288 ]; then
  cp -f "$LOG" "$LOG.old" 2>/dev/null && : > "$LOG"
fi

# Ensure MFi and lockdown directories have strict 0700 permissions (never exported in logs!)
mkdir -p "$D/mfi" "$D/lockdown" 2>/dev/null || true
chmod 700 "$D/mfi" "$D/lockdown" 2>/dev/null || true

# Optional one-time import of user-provided MFi credentials from SD card (strict 0600, zero secrets in repo)
for f in accessory.p7b accessory.pk8; do
  if [ -f "/navi/WC_INSTALL/mfi/$f" ] && [ ! -f "$D/mfi/$f" ]; then
    cp "/navi/WC_INSTALL/mfi/$f" "$D/mfi/.$f.tmp" 2>/dev/null && chmod 600 "$D/mfi/.$f.tmp" 2>/dev/null && mv -f "$D/mfi/.$f.tmp" "$D/mfi/$f" 2>/dev/null || true
  fi
done

# Safe optional config loader (BOM-safe, syntax-checked via sh -n)
load_conf() {
  CF="$1"
  [ -r "$CF" ] || return 0
  TMP_CF="/tmp/.wc-conf.$$"
  sed '1s/^\xef\xbb\xbf//' "$CF" | tr -d '\r' > "$TMP_CF" 2>/dev/null || { rm -f "$TMP_CF"; return 0; }
  if /bin/sh -n "$TMP_CF" >/dev/null 2>&1; then
    . "$TMP_CF"
  else
    echo "$(date) run-dhwc: skipped invalid config $CF" >> "$LOG"
  fi
  rm -f "$TMP_CF"
}
load_conf "$D/wc.conf"
load_conf /navi/WC_INSTALL/wc.conf

# Temporarily suppress OEM AppMediaPlayer iPod popup while dhwc owns direct Apple USB
if [ -d /dev/.udev/rules.d ] || mkdir -p /dev/.udev/rules.d 2>/dev/null; then
  cat > /dev/.udev/rules.d/10-dh-wc-noipod.rules <<'EOF'
ACTION=="add", SUBSYSTEM=="usb", ATTR{idVendor}=="05ac", ENV{UDISKS_IGNORE}="1"
EOF
  command -v udevadm >/dev/null 2>&1 && udevadm control --reload-rules >/dev/null 2>&1 || true
fi

cleanup() {
  if [ -f /dev/.udev/rules.d/10-dh-wc-noipod.rules ]; then
    rm -f /dev/.udev/rules.d/10-dh-wc-noipod.rules 2>/dev/null
    command -v udevadm >/dev/null 2>&1 && udevadm control --reload-rules >/dev/null 2>&1 || true
  fi
  rm -f /tmp/dhwc-active 2>/dev/null
}
trap 'cleanup' EXIT INT TERM

echo $$ > /tmp/dhwc-active
I2C_ARG=""
[ "${WC_PROBE_I2C:-0}" = "1" ] && I2C_ARG="--probe-i2c"
exec "$D/dhwc" $I2C_ARG -s /tmp/dhwc-status.txt -m "$D/mfi" >> "$LOG" 2>&1
