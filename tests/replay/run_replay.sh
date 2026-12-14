#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# =============================================================================
# run_replay.sh -- the offline falsification bench for the Path B controller.
#
# It drives the real sender through its only input (the Unix socket), in real
# time, with a source calibrated from the 2026-11-18 car capture. Nothing here
# touches a car, a unit, SSH or a service -- and nothing here runs systemctl.
#
# THREE SCENARIOS, because they answer different questions:
#   steady    constant pace + calibrated bursts/holes/drops: is the adopted
#             interval stable, or is the loop limit-cycling?
#   startup   the capture's opening 57 -> 18 fps step: can the loop refill after
#             a rate change, or does it sit at zero depth? This is where the
#             clamped build fails.
#   bursty    a real 120 s navigation window: depth, underrun and peak density.
#
# FOUR BUILDS of one source, differing only in PATHB_PACE_VARIANT:
#   0  no rate feedback          (reference)
#   1  clamped proportional      (the car's e86665f2: could not refill)
#   2  PI on depth               (the car's be201b63: limit-cycled)
#   3  production                (must pass)
#
# usage: run_replay.sh [--quick]
#        REPLAY_SECONDS=... REPLAY_SCENARIOS="steady bursty" REPLAY_VARIANTS="3"
# =============================================================================
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
OUT="${REPLAY_OUT:-$REPO/tests/build/replay}"
TARGET="${REPLAY_TARGET_MS:-450}"
CC="${CC:-cc}"
QUICK=0
[ "${1:-}" = "--quick" ] && QUICK=1
STATUS=0

mkdir -p "$OUT"
pass(){ echo "REPLAY $1 PASS  $2"; }
fail(){ echo "REPLAY $1 FAIL  $2"; STATUS=1; }

echo "############ 0: calibrate and generate the plans ############"
python3 "$HERE/calibrate.py" >"$OUT/calibrate.log" 2>&1 || { echo "calibrate failed"; exit 1; }
cat "$OUT/calibrate.log"
python3 "$HERE/gen_plan.py" -o "$OUT/plan.steady.jsonl"  --seconds 60  --rate 23 --seed 7  | tee "$OUT/plan.steady.log"
python3 "$HERE/gen_plan.py" -o "$OUT/plan.startup.jsonl" --seconds 60  --start 0  --seed 5  | tee "$OUT/plan.startup.log"
python3 "$HERE/gen_plan.py" -o "$OUT/plan.bursty.jsonl"  --seconds 120 --start 600 --seed 3 | tee "$OUT/plan.bursty.log"

echo; echo "############ 1: build the variants ############"
for variant in 0 1 2 3; do
  if ! "$CC" -O2 -Wall -Wextra -DPATHB_PACE_VARIANT=$variant \
        -o "$OUT/senderv$variant" "$REPO/src/sender/mib3clusterstream.c" 2>"$OUT/build.v$variant.log"; then
    fail "build_v$variant" "$(tail -1 "$OUT/build.v$variant.log")"
  else
    pass "build_v$variant" "$(wc -c < "$OUT/senderv$variant") bytes"
  fi
done
[ $STATUS -eq 0 ] || exit $STATUS

run_one()
{
  scenario="$1"; variant="$2"
  PLAN="$OUT/plan.$scenario.jsonl"
  NAME="$scenario-v$variant"
  SOCK="$OUT/au.$NAME.sock"
  TRACE="$OUT/trace.$NAME.tsv"
  DGRAMS="$OUT/out.$NAME.dgrams"
  LOG="$OUT/sender.$NAME.log"
  ARRIVALS="$OUT/arrivals.$NAME.tsv"
  rm -f "$SOCK" "$TRACE" "$DGRAMS" "$LOG" "$ARRIVALS"

  "$OUT/senderv$variant" --in "unix:$SOCK" --out "file:$DGRAMS" \
      --jit-ms "$TARGET" --trace "$TRACE" --conn-state off >"$LOG" 2>&1 &
  PID=$!
  for _ in $(seq 1 200); do [ -S "$SOCK" ] && break; sleep 0.05; done
  if [ ! -S "$SOCK" ]; then
    fail "replay_$NAME" "sender never listened"
    kill "$PID" 2>/dev/null; wait "$PID" 2>/dev/null
    return 1
  fi
  python3 "$HERE/replay.py" --socket "$SOCK" --plan "$PLAN" \
          --arrivals "$ARRIVALS" >"$OUT/replay.$NAME.log" 2>&1
  sleep 1.4
  kill "$PID" 2>/dev/null; wait "$PID" 2>/dev/null
  python3 "$HERE/measure.py" --trace "$TRACE" --target "$TARGET" \
          --label "$NAME" --json "$OUT/metrics.$NAME.json" | tee "$OUT/report.$NAME.txt"
}

echo; echo "############ 2: the matrix ############"
if [ $QUICK -eq 1 ]; then
  MATRIX="steady:3 startup:1 startup:2 bursty:3"
else
  MATRIX="steady:0 steady:1 steady:2 steady:3 startup:0 startup:1 startup:2 startup:3 bursty:1 bursty:3"
fi
for item in $MATRIX; do
  run_one "${item%%:*}" "${item##*:}"
done

echo; echo "############ 3: the two failures the car already paid for ############"
check_metric()
{
  scenario="$1"; variant="$2"; key="$3"; wanted="$4"; description="$5"
  file="$OUT/metrics.$scenario-v$variant.json"
  [ -f "$file" ] || { echo "REPLAY check_$key SKIP  (no $scenario v$variant run)"; return; }
  got=$(python3 - "$file" "$key" <<'PY'
import json,sys
m=json.load(open(sys.argv[1]))
value=m["diagnosis"][sys.argv[2]]
print("true" if value else "false")
PY
)
  if [ "$got" = "$wanted" ]; then pass "reproduce_$key" "$description ($scenario v$variant)"; else fail "reproduce_$key" "$description ($scenario v$variant)"; fi
}
# e86665f2: a clamped correction could not refill against the estimate's bias.
check_metric startup 1 refill_failure true "clamped P held depth below the band"
# be201b63: the PI loop limit-cycled even with a steady source.
check_metric steady 2 limit_cycle true "PI oscillated interval and depth"

echo; echo "############ 4: the production controller ############"
accept()
{
  scenario="$1"
  file="$OUT/metrics.$scenario-v3.json"
  [ -f "$file" ] || { echo "REPLAY accept_$scenario SKIP  (not run)"; return; }
  if python3 - "$file" "$TARGET" <<'PY'
import json,sys
m=json.load(open(sys.argv[1])); target=int(sys.argv[2])
checks={
 "depth_p50_in_band": m["verdict"]["depth_p50_in_band"],
 "underrun_below_ecu_fallback": m["verdict"]["underrun_below_ecu_fallback"],
 "peak_under_61": m["verdict"]["peak_under_61"],
}
for k,ok in checks.items(): print("  %-32s %s" % (k, "ok" if ok else "MISSED"))
d=m["depth_ms"]; u=m["underrun"]
print("  depth active p50=%d (target %d, band %s, in %0.0f%%)  underrun max=%.0fms  peak25=%d  interval %d-%d"
      % (d["active_p50"], target, m["band_ms"], d["active_in_band_pct"], u["max_ms"],
         m["peak_datagrams_25ms"], m["interval_ms"]["min"], m["interval_ms"]["max"]))
sys.exit(0 if all(checks.values()) else 1)
PY
  then pass "accept_$scenario" "depth, underrun, peak"; else fail "accept_$scenario" "a bound was missed"; fi
}
accept steady
accept bursty

echo; echo "############ 5: file-mode wire output is byte-identical ############"
FIXTURE="$REPO/tests/fixtures/pathb_base.264"
GOLDEN=$(awk '/file_mode.golden/{print $1}' "$HERE/golden/file_mode.sha256")
for variant in 0 1 2 3; do
  FILE="$OUT/file.v$variant.dgrams"
  "$OUT/senderv$variant" --in "$FIXTURE" --out "file:$FILE" --gap-ms 1 --fps 30 \
      --conn-state off >/dev/null 2>"$OUT/file.v$variant.log"
  HASH=$(shasum -a 256 "$FILE" | awk '{print $1}')
  if [ "$HASH" = "$GOLDEN" ]; then
    pass "file_identical_v$variant" "$HASH"
  else
    fail "file_identical_v$variant" "got $HASH want $GOLDEN"
  fi
done

echo
if [ $STATUS -eq 0 ]; then
  echo "REPLAY VERDICT PASS -- artifacts in $OUT"
else
  echo "REPLAY VERDICT FAIL -- artifacts in $OUT"
fi
exit $STATUS
