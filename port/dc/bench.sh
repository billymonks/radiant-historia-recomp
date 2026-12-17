#!/usr/bin/env bash
# Runs scenes 1 to 4 (build/dcscenes/sceneN.state) in the Flycast with cache timing and prints a
# table. Run from the repository's root:
#   port/dc/bench.sh [label] [seconds] [make arguments...]
# BENCH_ARGS: more words for rhdc_args.txt. BENCH_SCENES="2 3": only these scenes.
# BENCH_HUD=2: time the two CPUs separately (costs some time itself).
#
# Output in build/dc/bench: LABEL-sceneN.log, LABEL-missN.txt, LABEL-syms.txt (symbols, for
# tools/dc_profile.py and dc_missmap.py).
set -euo pipefail

LABEL="${1:-run}"
SECS="${2:-110}"
shift $(( $# > 2 ? 2 : $# ))
ROOT="$(pwd -W 2> /dev/null || pwd)"
SCENES="${BENCH_SCENES:-1 2 3 4}"
OUT=build/dc/bench
mkdir -p "$OUT"

export MSYS_NO_PATHCONV=1
docker run --rm -v "$ROOT:/src" -w /src "${BENCH_IMAGE:-rhdc-toolchain}" bash -c "
    source /opt/toolchains/dc/kos/environ.sh > /dev/null
    make -f port/dc/Makefile -j16 all $* 2>&1 | grep -E ' error|Error |undefined' && exit 1
    for n in $SCENES; do
        make -f port/dc/Makefile cdi $* CDI=$OUT/scene\$n.cdi SCENES=build/dcscenes/scene\$n.state \
            RHDC_ARGS='RH_HUD=${BENCH_HUD:-1} RH_HUD_LOG=2 RH_SCENE='\$n' ${BENCH_ARGS:-}' 2>&1 | grep -E ' error|Error ' && exit 1
    done
    sh-elf-nm -n --defined-only build/dc/rh-dc.elf > $OUT/$LABEL-syms.txt
    sh-elf-size build/dc/rh-dc.elf | tail -1
"

for n in $SCENES; do
    docker run --rm -e FLYCAST_REND=0 -e FLYCAST_DYNAREC=no -e FLYCAST_BIN=/opt/flycast-cache/flycast \
        -e FC_MISS_OUT=/src/$OUT/$LABEL-miss$n.txt -e FLYCAST_HOME=/src/$OUT/home$n -e FLYCAST_SHOTS=$OUT/shots$n -v "$ROOT:/src" -w /src rhdc-flycast-cache \
        bash port/dc/run_flycast.sh $OUT/scene$n.cdi "$SECS" $((SECS - 4)) > "$OUT/$LABEL-scene$n.log" 2>&1 &
done
wait
for n in $SCENES; do
    cp -f "$OUT/shots$n"/shot_*.png "$OUT/$LABEL-scene$n.png" 2> /dev/null || true
done
python tools/dc_bench.py "$LABEL" $(for n in $SCENES; do echo "$OUT/$LABEL-scene$n.log"; done)
echo "symbols: $OUT/$LABEL-syms.txt"
