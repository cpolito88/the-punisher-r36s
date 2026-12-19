#!/bin/bash
# The Punisher (2005, PC), static recompilation - launcher for R36S-class handhelds (PortMaster layout).
# ports/punisher/ holds the binary and, copied from the player's own installation of the original CDs, pun.exe
# (retail v1.00, used as it is) and dvd_pc/. Logs: ports/punisher/log.txt (the previous
# run's in log.prev.txt). Device setup (tty, vtconsole, KMSDRM, clocks, caches) follows the NFSU2 R36S launcher.

XDG_DATA_HOME=${XDG_DATA_HOME:-$HOME/.local/share}
if [ -d "/opt/system/Tools/PortMaster/" ]; then controlfolder="/opt/system/Tools/PortMaster"
elif [ -d "/opt/tools/PortMaster/" ]; then controlfolder="/opt/tools/PortMaster"
elif [ -d "$XDG_DATA_HOME/PortMaster/" ]; then controlfolder="$XDG_DATA_HOME/PortMaster"
else controlfolder="/roms/ports/PortMaster"; fi
# PortMaster is optional; without it there is no gptokeyb, so no pad controls (the game knows only keyboard+mouse).
if [ -f "$controlfolder/control.txt" ]; then
  source "$controlfolder/control.txt"
  [ -f "${controlfolder}/mod_${CFW_NAME}.txt" ] && source "${controlfolder}/mod_${CFW_NAME}.txt"
  get_controls
fi
SUDO="${ESUDO:-sudo}"
CURR_TTY="/dev/tty1"
exec < "$CURR_TTY"

GAMEDIR="$(cd "$(dirname "$(readlink -f "$0")")/punisher" && pwd)"
cd "$GAMEDIR" || exit 1
[ -f log.txt ] && mv -f log.txt log.prev.txt
exec > "$GAMEDIR/log.txt" 2>&1
echo "[launcher] $(date) device=${DEVICE_NAME:-?} cfw=${CFW_NAME:-?} controlfolder=$controlfolder gptokeyb=${GPTOKEYB:-none}"
uname -a; free -m

for f in punisher pun.exe dvd_pc/data/misc.vpp; do
  [ -e "$f" ] || { echo "[launcher] missing $GAMEDIR/$f: copy pun.exe and dvd_pc/ from your game installation (see README.txt)"; exit 1; }
done
chmod +x ./punisher 2>/dev/null

export LD_LIBRARY_PATH="$GAMEDIR/libs:$LD_LIBRARY_PATH"
[ -n "$sdl_controllerconfig" ] && export SDL_GAMECONTROLLERCONFIG="$sdl_controllerconfig"
export SDL_VIDEODRIVER=kmsdrm
export SDL_AUDIODRIVER=alsa
export SDL_VIDEO_GL_DRIVER=libGLESv2.so
export SDL_VIDEO_EGL_DRIVER=libEGL.so
# Performance figures in the log (off by default, it costs some CPU): e.g. 600 = every 600 frames, where the main
# thread spends its time (sampled every 1 ms).
export PUNISHER_PROF="${PUNISHER_PROF:-0}"
# Internal resolution in percent of 640x480 (e.g. 75: the 3D scene drawn at 480x360 and enlarged): fewer pixels for
# the GPU, a softer image. With the GL thread the first alley gains little (22.9 -> 23.2 fps): it may help where
# the GPU is the limit (smoke, explosions, many lights).
export PUNISHER_SCALE="${PUNISHER_SCALE:-100}"
# The circle button sends Return (confirm in the menus); in the game it is also E (Grab / Use). See punisher.gptk.
export PUNISHER_KEYALIAS="${PUNISHER_KEYALIAS:-Return=E}"

# CPU, GPU and memory clocks at their top step while the game runs; restored on exit.
CLOCK_STATE=""
for gov in /sys/devices/system/cpu/cpufreq/policy*/scaling_governor /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor \
           /sys/class/devfreq/*/governor; do
  [ -f "$gov" ] || continue
  old=$(cat "$gov" 2>/dev/null)
  echo performance | $SUDO tee "$gov" > /dev/null 2>&1 && CLOCK_STATE="$CLOCK_STATE $gov=$old"
done
echo "[launcher] clocks:$CLOCK_STATE"
cleanup() {
  for entry in $CLOCK_STATE; do echo "${entry#*=}" | $SUDO tee "${entry%%=*}" > /dev/null 2>&1 || true; done
  [ -n "${GPTOKEYB:-}" ] && pkill -f gptokeyb 2>/dev/null
  echo 1 | $SUDO tee /sys/class/vtconsole/vtcon0/bind > /dev/null 2>&1 || true
  echo 1 | $SUDO tee /sys/class/vtconsole/vtcon1/bind > /dev/null 2>&1 || true
  $SUDO systemctl restart oga_events > /dev/null 2>&1 &
  printf "\033c" > "$CURR_TTY" 2>/dev/null || true
  printf "\e[?25h" > "$CURR_TTY" 2>/dev/null || true
}
trap cleanup EXIT

# 1 GB of RAM: drop the page caches before starting
sync
echo 3 | $SUDO tee /proc/sys/vm/drop_caches > /dev/null 2>&1 || true

# KMSDRM needs the display: hide the text console
printf "\033c" > "$CURR_TTY" 2>/dev/null || true
printf "\e[?25l" > "$CURR_TTY" 2>/dev/null || true
echo 0 | $SUDO tee /sys/class/vtconsole/vtcon0/bind > /dev/null 2>&1 || true
echo 0 | $SUDO tee /sys/class/vtconsole/vtcon1/bind > /dev/null 2>&1 || true

# Keyboard and mouse from the pad (the game has no gamepad support): see punisher.gptk
if [ -n "${GPTOKEYB:-}" ]; then
  $GPTOKEYB "punisher" -c "$GAMEDIR/punisher.gptk" &
fi

./punisher pun.exe
rc=$?
echo "[launcher] exit code $rc"
exit $rc
