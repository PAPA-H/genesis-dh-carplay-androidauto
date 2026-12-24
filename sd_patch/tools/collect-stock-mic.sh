#!/bin/sh
# One-time helper for the owner's own SD card: AppUpgrade runs it (root) after the bundles are installed.
# Copies stock programs that open the microphone / Micom audio router to DH_STOCK, for analysis on a PC.
# Read-only for the car. ELF binaries + ALSA/module inventory only: no settings, phone book or call data.
SD="$1"; R="${2:-}"; LIMIT_S="${3:-60}"; LIMIT_KB=307200
[ -d "$SD" ] && [ -w "$SD" ] || exit 1
OUT="$SD/DH_STOCK"
[ -f "$OUT/done_uism" ] && exit 0
mkdir -p "$OUT/files" || exit 1
L="$OUT/list.txt"
up() { read a b < /proc/uptime; echo "${a%%.*}"; }
T0=$(up)
KB=$(du -sk "$OUT/files" 2>/dev/null | awk '{print $1+0}')
[ -n "$KB" ] || KB=0
N=0
late() { [ $(( $(up) - T0 )) -ge "$LIMIT_S" ]; }
has_space() {
  _avail=$(df -Pk "$SD" 2>/dev/null | awk 'NR==2{print $4+0}')
  [ -z "$_avail" ] || [ "$_avail" -ge 102400 ]
}
{
  date; echo "== ps"; ps -ef 2>/dev/null
  echo "== modules"; cat /proc/modules
  echo "== usb microphone support"; find "$R/lib/modules" -name 'snd-usb*' 2>/dev/null; grep -h 'snd-usb' "$R"/lib/modules/*/modules.builtin 2>/dev/null
  zcat /proc/config.gz 2>/dev/null | grep -E 'SND_USB|ML7213|ML26124'
  echo "== pcm"; for f in /proc/asound/card*/pcm*/sub*/status /proc/asound/card*/pcm*/sub*/hw_params; do echo "-- $f"; cat "$f"; done
  echo "== sound users"; ls -l /proc/[0-9]*/fd 2>/dev/null | grep -E '^/proc|/dev/snd|/dev/tty|rfcomm' | grep -B1 -E '/dev/' | grep -v '^--'
  echo "== files"; ls -l "$R/app" "$R/app/bin" "$R/app/lib"
} > "$L" 2>&1
is_elf() { [ "$(dd if="$1" bs=1 skip=1 count=3 2>/dev/null)" = ELF ]; }
take() {
  [ -f "$1" ] && [ ! -h "$1" ] && is_elf "$1" || return 0
  d="$OUT/files${1#$R}"; [ -f "$d" ] && return 0
  has_space || { echo "SKIP low-space $1" >> "$L"; return 0; }
  s=$(wc -c < "$1"); s=$((s / 1024 + 1))
  [ $((KB + s)) -le $LIMIT_KB ] || { echo "SKIP size $1" >> "$L"; return 0; }
  mkdir -p "${d%/*}" && cp "$1" "$d" 2>/dev/null || { echo "FAIL $1" >> "$L"; rm -f "$d"; return 0; }
  KB=$((KB + s)); N=$((N + 1)); echo "COPY $1" >> "$L"
}
# 1. Priority targets: UIStateManagerDaemon (micom/VR router), libDHAVN_gpioCtl, sound drivers, then AppVR/BT/micom
for f in "$R/app/bin/UIStateManagerDaemon" "$R"/app/lib/libDHAVN_gpioCtl.so* \
         $(find "$R/lib/modules" -name '*.ko' 2>/dev/null | grep -iE 'ml7213|ml26124|snd-soc|i2s|micom|gpio') \
         "$R"/app/bin/AppVR "$R"/app/bin/*[Bb][Tt]* "$R"/app/bin/*[Bb]lue* "$R"/app/bin/*[Pp]hone* "$R"/app/bin/*[Cc]all* \
         "$R"/app/bin/*[Mm]icom* "$R"/app/bin/*[Aa]udio* "$R"/app/bin/*[Ss]ound* "$R"/app/bin/DHAVN_UcsDaemon; do
  late && break; take "$f"
done
# Capture built-in kernel module list + /etc/asound* for offline codec analysis
{
  echo "== snd/gpio modules =="; find "$R/lib/modules" -maxdepth 5 2>/dev/null | grep -iE 'snd|ml7213|ml26124|i2s|gpio|micom'
  echo "== /etc/asound* =="; head -n 120 "$R"/etc/asound* "$R"/usr/share/alsa/alsa.conf 2>/dev/null
} >> "$L" 2>&1
FULL=1
for f in "$R"/app/bin/* "$R"/app/lib/* "$R"/app/lib/*/*; do
  late && { FULL=0; break; }
  [ -f "$f" ] && [ ! -h "$f" ] || continue
  [ -f "$OUT/files${f#$R}" ] && continue
  grep -qE 'snd_pcm_open|ml7213|ml26124|micom\.audioif|LgeDBus_Audio|[Hh]ands[Ff]ree|/dev/snd' "$f" 2>/dev/null && take "$f"
done
echo "files=$N kb=$KB complete=$FULL seconds=$(( $(up) - T0 ))" >> "$L"
HAS_GPIO=0
for g in "$OUT"/files/app/lib/libDHAVN_gpioCtl.so*; do [ -f "$g" ] && HAS_GPIO=1; done
if [ $FULL = 1 ] || { [ -f "$OUT/files/app/bin/UIStateManagerDaemon" ] && [ $HAS_GPIO = 1 ]; }; then
  : > "$OUT/done_uism"
fi
exit 0
