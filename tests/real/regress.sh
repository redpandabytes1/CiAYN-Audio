#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Full CiAYN regression (M19 suites + M20 tools), as run for P0 and v1.0.0.
#
# Everything runs on private PipeWire + WirePlumber stacks (ciayn-test-*
# user units) or in isolated HOMEs. The real session is only READ: before
# and after every step a one-line snapshot (PipeWire / WirePlumber / pulse
# PIDs, effective and configured default output, force-rate, CiAYN entries in
# the real runtime directory, leftover ciayn-test-* units, CiAYN nodes in the
# real graph) is appended to summary.txt, and a read-only preflight taken at
# the start is compared at the end. Nothing here enables routing, restarts a
# real service, changes the default output or writes the real HOME.
#
# Usage: tests/real/regress.sh [--release DIR] [--work DIR] [--quick]
#   --release DIR  Release build to test (default: build-release). Built
#                  (cmake --build) before testing; must be configured with
#                  GUI and PipeWire on and CIAYN_TEST_HOOKS off.
#   --work DIR     Work directory (default: build/m20-work/regress-<time>);
#                  the Debug, DSP-only and test-hooks builds go there.
#   --quick        One parallel CTest run instead of three, one rehearsal
#                  and one lifecycle / validation_private run.
# Environment: PY  Python with numpy for the audio-measuring suites
#                  (default: python3). Run with `-I` semantics.
#
# Exit status: 0 when every step passed, 1 otherwise (see summary.txt).
set -u

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
REL=$ROOT/build-release
WORK=$ROOT/build/m20-work/regress-$(date +%Y%m%d-%H%M%S)
QUICK=0
while [ $# -gt 0 ]; do
    case "$1" in
        --release) REL=$(cd "$2" && pwd); shift 2 ;;
        --work) WORK=$2; shift 2 ;;
        --quick) QUICK=1; shift ;;
        -h|--help) sed -n '3,27p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done
PY=${PY:-python3}
mkdir -p "$WORK"
WORK=$(cd "$WORK" && pwd)
SUM=$WORK/summary.txt
B=$REL/bin
J=$(nproc)
FAILED=0
cd "$ROOT" || exit 2

if grep -q "CIAYN_TEST_HOOKS:BOOL=ON" "$REL/CMakeCache.txt" 2>/dev/null; then
    echo "refusing: $REL is a CIAYN_TEST_HOOKS build" >&2
    exit 2
fi

snapshot() {
    local s c
    s=$(for u in wireplumber pipewire pipewire-pulse; do
            printf '%s=%s ' "$u" "$(systemctl --user show "$u.service" -p MainPID --value 2>/dev/null)"
        done)
    s+="default=$(pw-metadata 0 default.audio.sink 2>/dev/null | grep -o '"name":"[^"]*"' | head -1 | cut -d'"' -f4) "
    s+="configured=$(pw-metadata 0 default.configured.audio.sink 2>/dev/null | grep -o '"name":"[^"]*"' | head -1 | cut -d'"' -f4) "
    s+="force_rate=$(pw-metadata -n settings 0 clock.force-rate 2>/dev/null | grep -o "value:'[^']*'" | head -1 | cut -d"'" -f2) "
    c=$(find "${XDG_RUNTIME_DIR:-/run/user/$(id -u)}" -maxdepth 3 -name 'ciayn*' 2>/dev/null | grep -vc 'ciayn-audio/.*\.lock$')
    s+="runtime_ciayn=$c "
    s+="test_units=$(systemctl --user list-units --all --plain --no-legend 'ciayn-test-*' 2>/dev/null | wc -l) "
    s+="real_graph_ciayn=$(pw-dump 2>/dev/null | grep -c '"node.name": "ciayn-audio')"
    echo "$s"
}

step() {  # step NAME CMD...
    local name=$1; shift
    local t0=$SECONDS rc
    echo "== $name: $*" | tee -a "$WORK/commands.txt"
    "$@" > "$WORK/$name.log" 2>&1
    rc=$?
    [ $rc -eq 0 ] || FAILED=$((FAILED + 1))
    echo "$name rc=$rc $((SECONDS - t0))s | $(snapshot)" | tee -a "$SUM"
}

cmake_build() {  # DIR [configure args...] : configure if needed, build
    local dir=$1; shift
    if [ ! -f "$dir/CMakeCache.txt" ]; then
        cmake -S "$ROOT" -B "$dir" -G "Unix Makefiles" "$@" || return 1
    fi
    cmake --build "$dir" -j"$J"
}

echo "START $(date -Iseconds) | $(snapshot)" | tee "$SUM"
"$PY" -I tests/real/preflight.py --out "$WORK/preflight-start.json" > "$WORK/preflight-start.log" 2>&1 \
    || echo "note: preflight at start returned $? (see preflight-start.log)" | tee -a "$SUM"

# --- builds and CTest ---------------------------------------------------------
step build-release cmake --build "$REL" -j"$J"
step build-debug cmake_build "$WORK/build-debug" -DCMAKE_BUILD_TYPE=Debug \
    -DCIAYN_BUILD_GUI=ON -DCIAYN_BUILD_PIPEWIRE=ON -DCIAYN_TEST_HOOKS=OFF
step build-dsp cmake_build "$WORK/build-dsp" -DCMAKE_BUILD_TYPE=Release \
    -DCIAYN_BUILD_GUI=OFF -DCIAYN_BUILD_PIPEWIRE=OFF -DCIAYN_TEST_HOOKS=OFF
step build-hooks cmake_build "$WORK/build-hooks" -DCMAKE_BUILD_TYPE=Release \
    -DCIAYN_BUILD_GUI=OFF -DCIAYN_BUILD_PIPEWIRE=ON -DCIAYN_TEST_HOOKS=ON
HOOKS=$WORK/build-hooks/bin/ciayn-audio

RUNS=3; [ $QUICK -eq 1 ] && RUNS=1
for i in $(seq 1 $RUNS); do
    step ctest-release-j16-$i ctest --test-dir "$REL" -j16 --output-on-failure
done
[ $QUICK -eq 0 ] && step ctest-release-serial ctest --test-dir "$REL" --output-on-failure
step ctest-debug ctest --test-dir "$WORK/build-debug" -j"$J" --output-on-failure
step ctest-dsp ctest --test-dir "$WORK/build-dsp" -j"$J" --output-on-failure

# --- installer check in an isolated HOME ---------------------------------------
mkdir -p "$WORK/install-home"
step install-check-isolated "$PY" -I tools/ciayn-install --home "$WORK/install-home" check --build "$REL"

# --- live suites (private stacks) ----------------------------------------------
step guard_safety "$PY" -I tests/live/guard_safety.py
step gate_topology_standin "$PY" -I tests/live/gate_topology.py
step gate_topology_engine "$PY" -I tests/live/gate_topology.py --engine "$B/ciayn-audio" \
    --presets "$B/ciayn-presets" --hooks-engine "$HOOKS"
step routing_safety "$PY" -I tests/live/routing_safety.py --engine "$B/ciayn-audio" \
    --presets "$B/ciayn-presets" --hooks-engine "$HOOKS"
step preset_status_live "$PY" -I tests/live/preset_status_live.py "$B/ciayn-audio" "$B/ciayn-presets"
for i in $(seq 1 $RUNS); do
    step lifecycle_$i "$PY" -I tests/gui/live_gui_lifecycle.py "$B/ciayn-audio-gui" "$B/ciayn-audio" "$B/ciayn-presets"
done
step gui_routing "$PY" -I tests/gui/live_gui_routing.py "$B/ciayn-audio-gui" "$B/ciayn-audio" "$B/ciayn-presets"
step gui_controls "$PY" -I tests/gui/live_gui_controls.py "$B/ciayn-audio-gui" "$B/ciayn-audio" \
    "$B/ciayn-presets" "$WORK/w-controls"
step gui_presets "$PY" -I tests/gui/live_gui_presets.py "$B/ciayn-audio" "$B/ciayn-presets" "$WORK/w-presets"
step gui_transfer "$PY" -I tests/gui/live_gui_transfer.py "$B/ciayn-audio-gui" "$B/ciayn-audio" \
    "$B/ciayn-presets" "$WORK/w-transfer"
for i in $(seq 1 $RUNS); do
    step validation_private_$i "$PY" -I tests/live/validation_private.py "$B/ciayn-audio" "$B/ciayn-presets" \
        "$WORK/w-val$i"
done
step control_validation "$PY" -I tests/live/run_private.py --engine "$B/ciayn-audio" --presets "$B/ciayn-presets" -- \
    tools/control_validation.py "$B/ciayn-audio" tools/ciayn-ctl "$WORK/w-ctl"
step pipewire_validation "$PY" -I tests/live/run_private.py --engine "$B/ciayn-audio" --presets "$B/ciayn-presets" -- \
    tools/pipewire_validation.py "$B/ciayn-audio" "$WORK/w-pw"

# --- M20 private rehearsal -----------------------------------------------------
REH=2; [ $QUICK -eq 1 ] && REH=1
for i in $(seq 1 $REH); do
    step m20_rehearsal_$i "$PY" -I tests/real/rehearsal.py --engine "$B/ciayn-audio" --presets "$B/ciayn-presets" \
        --build "$REL" --baseline "$WORK/preflight-start.json"
done

# --- the real session must be unchanged ---------------------------------------
step m20_preflight_compare "$PY" -I tests/real/preflight.py --compare "$WORK/preflight-start.json" \
    --out "$WORK/preflight-end.json"

echo "END $(date -Iseconds) failed_steps=$FAILED | $(snapshot)" | tee -a "$SUM"
[ $FAILED -eq 0 ]
