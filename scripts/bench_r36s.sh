#!/bin/bash
# Scripted run on the handheld over SSH, for performance measurements without anyone at the pad.
#   R36S_HOST=ark@<address> scripts/bench_r36s.sh [binary, default work/r36s/ports/punisher/punisher] [seconds, default 420]
# Extra VAR=value arguments after those two go to the game's environment (e.g. PUNISHER_NOBATCH=1).
# The battery is checked before (no run below MIN_BATTERY percent, default 20, unless charging) and after.
# The device needs the port installed in /roms/ports/punisher (dvd_pc, pun.exe, libs) and key-based SSH.
# The run happens in ~/pbench on the device's root file system: symlinks to the port's files, a fresh profile each
# time (the menus then go as on the desktop runs), the binary under test copied there. EmulationStation is stopped
# for the run (KMSDRM needs the display) and started again after it. The log lands in work/r36s/bench/.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
HOST="${R36S_HOST:?set R36S_HOST=user@address}"
BIN="${1:-$ROOT/work/r36s/ports/punisher/punisher}"; shift || true
T="${1:-420}"; shift || true
# Movies skipped after 30 frames (HLE_BINK_SKIP) and the same menu path as the desktop runs (Return through the menus and the first hint), then a walk down the alley
IN="${PUNISHER_INPUT:-1600:Return,2000:Return,2600:Return,3200:Return,3800:Return,13000:Return,13300:Up+80,13420:Return,13500:Up+200}"
OUT="$ROOT/work/r36s/bench"; mkdir -p "$OUT"
STAMP="$(date +%Y%m%d-%H%M%S)"

# Battery: shown before and after; no run below MIN_BATTERY percent (default 20) unless the charger is connected
battery() { ssh -o BatchMode=yes "$HOST" 'echo "$(cat /sys/class/power_supply/battery/capacity) $(cat /sys/class/power_supply/battery/status)"'; }
read -r CAP STATUS <<< "$(battery)"
echo "[bench] battery $CAP% ($STATUS)"
if [ "$CAP" -lt "${MIN_BATTERY:-20}" ] && [ "$STATUS" = Discharging ]; then
  echo "[bench] battery below ${MIN_BATTERY:-20}% and not charging: connect the charger" >&2; exit 1
fi
ssh -o BatchMode=yes "$HOST" 'mkdir -p ~/pbench && cd ~/pbench && rm -rf profiles shots && mkdir -p shots &&
  for f in dvd_pc pun.exe libs; do ln -sfn /roms/ports/punisher/$f $f; done'
scp -q -o BatchMode=yes "$BIN" "$HOST:pbench/punisher"
ENVS="HLE_BINK_SKIP=30 PUNISHER_INPUT=$IN PUNISHER_PROF=600 PUNISHER_SHOT=${PUNISHER_SHOT:-13290,13700} $*"
ssh -o BatchMode=yes "$HOST" "ENVS='$ENVS' T=$T bash -s" <<'EOF' || true
cd ~/pbench
chmod +x punisher
sudo -n systemctl stop emulationstation
sleep 2
SAVED=""
for g in /sys/devices/system/cpu/cpufreq/policy*/scaling_governor /sys/class/devfreq/*/governor; do
  [ -f "$g" ] || continue
  SAVED="$SAVED $g=$(cat "$g")"; echo performance | sudo -n tee "$g" > /dev/null 2>&1
done
sync; echo 3 | sudo -n tee /proc/sys/vm/drop_caches > /dev/null
echo 0 | sudo -n tee /sys/class/vtconsole/vtcon0/bind /sys/class/vtconsole/vtcon1/bind > /dev/null 2>&1
env LD_LIBRARY_PATH="$PWD/libs" SDL_VIDEODRIVER=kmsdrm SDL_AUDIODRIVER=alsa SDL_VIDEO_GL_DRIVER=libGLESv2.so \
    SDL_VIDEO_EGL_DRIVER=libEGL.so $ENVS timeout -s TERM "$T" ./punisher pun.exe > run.log 2>&1
echo "[bench] exit code $?" >> run.log
echo 1 | sudo -n tee /sys/class/vtconsole/vtcon0/bind /sys/class/vtconsole/vtcon1/bind > /dev/null 2>&1
for e in $SAVED; do echo "${e#*=}" | sudo -n tee "${e%%=*}" > /dev/null 2>&1; done
sudo -n systemctl start emulationstation
EOF
scp -q -o BatchMode=yes "$HOST:pbench/run.log" "$OUT/run-$STAMP.log"
mkdir -p "$OUT/shots-$STAMP"; scp -q -o BatchMode=yes "$HOST:pbench/shots/*" "$OUT/shots-$STAMP/" 2>/dev/null || true
echo "[bench] battery after the run: $(battery)" | tee -a "$OUT/run-$STAMP.log"
echo "$OUT/run-$STAMP.log"
grep -E 'Present: frame|per frame|exit code' "$OUT/run-$STAMP.log" | tail -12
