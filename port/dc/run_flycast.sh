#!/usr/bin/env bash
# Boots a disc image in headless Flycast and prints the serial console. port/dc/flycast.ps1 runs
# this inside the Flycast image.
#   run_flycast.sh [disc image] [seconds] [seconds between screenshots, 0 for none]
#
# Screenshots go to build/dc/screens/, including one whenever the console prints "[rhdc] SHOT
# <name>" (--shot). Settings and VMUs are kept in build/dc/flycast-home.
set -euo pipefail

DISC="${1:-build/dc/rh-dc.cdi}"
SECONDS_TO_RUN="${2:-60}"
SHOT_INTERVAL="${3:-0}"
SHOTS="${FLYCAST_SHOTS:-build/dc/screens}"

export HOME="${FLYCAST_HOME:-$PWD/build/dc/flycast-home}"
export XDG_CONFIG_HOME="$HOME/.config"
export XDG_DATA_HOME="$HOME/.local/share"
export SDL_AUDIODRIVER=dummy
mkdir -p "$XDG_CONFIG_HOME/flycast" "$XDG_DATA_HOME/flycast" "$SHOTS"

cat > "$XDG_CONFIG_HOME/flycast/emu.cfg" <<CFG
[config]
Debug.SerialConsoleEnabled = yes
Dynarec.Enabled = ${FLYCAST_DYNAREC:-yes}
pvr.rend = ${FLYCAST_REND:-0}
rend.Resolution = 480
audio.backend = null

[window]
fullscreen = yes
width = 640
height = 480
CFG

export DISPLAY=:99
Xvfb :99 -screen 0 640x480x24 -nolisten tcp > /dev/null 2>&1 &
xvfb_pid=$!
sleep 1
rm -f "$SHOTS"/shot_*.png

stdbuf -oL -eL "${FLYCAST_BIN:-/opt/flycast/AppRun}" "$DISC" 2>&1 | while IFS= read -r line; do
    line="${line%$'\r'}"
    printf '%s\n' "$line"
    case "$line" in
        *"[rhdc] SHOT "*)
            name="${line##*SHOT }"
            name="${name//[^A-Za-z0-9_.-]/_}"
            import -window root "$SHOTS/${name%.bmp}.png" 2> /dev/null || true
            ;;
    esac
done &

if [ "$SHOT_INTERVAL" -gt 0 ]; then
    (
        n=0
        while sleep "$SHOT_INTERVAL"; do
            n=$((n + SHOT_INTERVAL))
            import -window root "$SHOTS/shot_$(printf %04d "$n").png" 2> /dev/null || true
        done
    ) &
    shots_pid=$!
fi

sleep "$SECONDS_TO_RUN"
echo "[run_flycast] stopped after ${SECONDS_TO_RUN}s"
[ -n "${shots_pid:-}" ] && kill "$shots_pid" 2> /dev/null || true
pkill -f flycast 2> /dev/null || true
sleep 1
kill "$xvfb_pid" 2> /dev/null || true
wait 2> /dev/null || true
