#!/usr/bin/env bash
# Runs port/dc/bench.sh on a snapshot of a commit, in a build folder of its own. From the
# repository's root:
#   tools/dc_measure/bench_clean.sh [label] [seconds]
#
# BENCH_REF=COMMIT     the commit to build (HEAD)
# BENCH_PATCH=FILE     a patch to apply to the snapshot
# BENCH_DIR=build/NAME the snapshot's folder (build/dc_clean)
# BENCH_IMAGE=NAME     the toolchain image (rhdc-toolchain)
# BENCH_SCENES="2 3"   only these scenes
# BENCH_ARGS="..."     more words for rhdc_args.txt, such as "RH_SAMPLE=300,500 RH_MISSMAP=1"
# BENCH_DEFINES="..."  RT_DEFINES for the build
# BENCH_HUD=2          time the two CPUs separately
# BENCH_FILES="..."    more files for the discs' root
#
# The ROM and scene states come from the working tree. Output in the snapshot's build/dc/bench.
set -euo pipefail

LABEL="${1:-run}"
SECS="${2:-110}"
ROOT="$(pwd -W 2> /dev/null || pwd)"
DIR="${BENCH_DIR:-build/dc_clean}"
SNAP="$ROOT/$DIR"
REF="$(git rev-parse "${BENCH_REF:-HEAD}")"
SCENES="${BENCH_SCENES:-1 2 3 4}"
DEFINES="${BENCH_DEFINES:-}"
OUT=build/dc/bench
KEY="$REF ${BENCH_PATCH:+$(git hash-object "$BENCH_PATCH")} $DEFINES"

# build a snapshot of another commit, patch or set of defines from scratch
if [ "$(cat "$SNAP/.key" 2> /dev/null || true)" != "$KEY" ]; then
    rm -rf "$SNAP"
    mkdir -p "$SNAP"
    git archive "$REF" port tools game_data | tar -x -C "$SNAP"
    if [ -n "${BENCH_PATCH:-}" ]; then
        git -C "$SNAP" init -q
        git -C "$SNAP" apply --ignore-whitespace "$ROOT/$BENCH_PATCH"
    fi
    echo "$KEY" > "$SNAP/.key"
fi
mkdir -p "$SNAP/$OUT"
FILES=""
for f in ${BENCH_FILES:-}; do
    cp -f "$f" "$SNAP/$OUT/"
    FILES="$FILES $OUT/$(basename "$f")"
done

export MSYS_NO_PATHCONV=1
MOUNTS=(-v "$SNAP:/src"
        -v "$ROOT/baserom.nds:/src/baserom.nds:ro" -v "$ROOT/build/dcscenes:/src/build/dcscenes:ro")

docker run --rm "${MOUNTS[@]}" -w /src "${BENCH_IMAGE:-rhdc-toolchain}" bash -c "
    source /opt/toolchains/dc/kos/environ.sh > /dev/null
    make -f port/dc/Makefile -j16 all RT_DEFINES='$DEFINES' 2>&1 | grep -E ' error|Error |undefined' && exit 1
    for n in $SCENES; do
        make -f port/dc/Makefile cdi RT_DEFINES='$DEFINES' CDI=$OUT/scene\$n.cdi SCENES=build/dcscenes/scene\$n.state \
            RHDC_FILES='$FILES' RHDC_ARGS='RH_HUD=${BENCH_HUD:-1} RH_HUD_LOG=2 RH_SCENE='\$n' ${BENCH_ARGS:-}' 2>&1 | grep -E ' error|Error ' && exit 1
    done
    sh-elf-nm -n --defined-only build/dc/rh-dc.elf > $OUT/$LABEL-syms.txt
    sh-elf-size build/dc/rh-dc.elf | tail -1
"

for n in $SCENES; do
    docker run --rm -e FLYCAST_REND=0 -e FLYCAST_DYNAREC=no -e FLYCAST_BIN=/opt/flycast-cache/flycast \
        -e FC_MISS_OUT=/src/$OUT/$LABEL-miss$n.txt -e FLYCAST_HOME=/src/$OUT/home$n -e FLYCAST_SHOTS=$OUT/shots$n \
        "${MOUNTS[@]}" -w /src rhdc-flycast-cache \
        bash port/dc/run_flycast.sh $OUT/scene$n.cdi "$SECS" $((SECS - 4)) > "$SNAP/$OUT/$LABEL-scene$n.log" 2>&1 &
done
wait
for n in $SCENES; do
    cp -f "$SNAP/$OUT/shots$n"/shot_*.png "$SNAP/$OUT/$LABEL-scene$n.png" 2> /dev/null || true
done
python tools/dc_bench.py "$LABEL" $(for n in $SCENES; do echo "$SNAP/$OUT/$LABEL-scene$n.log"; done)
echo "symbols: $DIR/$OUT/$LABEL-syms.txt"
