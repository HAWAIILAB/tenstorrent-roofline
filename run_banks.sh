#!/bin/bash
# DRAM bank placement (copy with data in chosen banks, both NoC assignments), REPEATS times,
# device profiler off. Results go to results_<date>_banks/
#
# Usage on headnode:
#   srun -w csg-torrent -p torrent --gres=tt:n300s:4 --time=00:30:00 --pty bash -lc \
#     'cd /csghome/sc323/tt-analysis && bash run_banks.sh'
set -uo pipefail

THESIS=/csghome/sc323/tt-analysis
TT_METAL=/csghome/sc323/tt-metal
CONTAINER=/csghome/sc323/tt-metalium-ubuntu-22.04-release-amd64_latest-rc.sif
BUILD=$THESIS/build
OUT=${OUT:-$THESIS/results_$(date +%Y-%m-%d)_banks}
REPEATS=${REPEATS:-5}

# step <name> <cmd...>: runs cmd, saves output to $OUT/<name>.txt, records exit status
step() {
    local name="$1"
    shift
    echo
    echo "=== $name ==="
    "$@" 2>&1 | tee "$OUT/${name}.txt"
    local status=${PIPESTATUS[0]}
    echo "$name,$status" >> "$OUT/status.csv"
    [ "$status" = "0" ] || echo "WARNING: $name exited with $status"
}

run_full() {
    cd "$THESIS"
    export TT_METAL_HOME="$TT_METAL"
    export TT_METAL_RUNTIME_ROOT="$TT_METAL"
    export LD_LIBRARY_PATH="$TT_METAL/build_Release/tt_metal:$TT_METAL/build_Release/tt_stl:$TT_METAL/build_Release/tt_metal/third_party/umd/lib:${LD_LIBRARY_PATH:-}"
    unset TT_METAL_DEVICE_PROFILER

    mkdir -p "$OUT" "$BUILD"
    echo "step,exit_status" > "$OUT/status.csv"
    echo "Output: $OUT"

    cmake -S "$THESIS" -B "$BUILD" -G Ninja \
        -DCMAKE_CXX_COMPILER=clang++-20 -DCMAKE_BUILD_TYPE=Release \
        > "$OUT/cmake_configure.txt" 2>&1 || { echo "CMake configure failed, see $OUT/cmake_configure.txt"; exit 1; }
    step build_dram_bank_placement cmake --build "$BUILD" --target dram_bank_placement

    for rep in $(seq 1 "$REPEATS"); do
        step "dram_bank_placement_${rep}" "$BUILD/dram_bank_placement" "$OUT/dram_bank_placement_${rep}.csv"
    done

    echo
    echo "Done. Step status:"
    cat "$OUT/status.csv"
}

if [ "${RUN_BATCH_INNER:-0}" = "1" ]; then
    run_full
    exit 0
fi

APPTAINER_BIN="$(command -v apptainer || command -v singularity || true)"
if [ -z "$APPTAINER_BIN" ]; then
    echo "Apptainer not found; run inside the container with RUN_BATCH_INNER=1."
    exit 127
fi

"$APPTAINER_BIN" exec \
    --bind /csghome/sc323:/csghome/sc323 \
    "$CONTAINER" \
    bash -lc "RUN_BATCH_INNER=1 OUT=\"$OUT\" REPEATS=$REPEATS bash \"$THESIS/run_banks.sh\""
