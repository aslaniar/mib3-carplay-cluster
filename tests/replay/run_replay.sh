#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# =============================================================================
# run_replay.sh -- real-time offline replay bench for the modular Path B sender.
#
# Drives the real sender over its Unix socket in real time across four scenarios:
#   ppid30    30 fps PPID stream (Dec 20 regime, redundant per-frame cfg,
#             default adaptive mode 140..550 ms): low lag, smooth cadence
#   steady    Nov 18 calibrated 23 fps + 380-590 ms holes (--jit-ms 450)
#   startup   Nov 18 opening 57 -> 18 fps step (--jit-ms 450)
#   bursty    Nov 18 real navigation window with holes & storms (--jit-ms 450)
#
# Also asserts byte-identical file-mode output against golden/file_mode.sha256.
#
# usage: run_replay.sh [--quick]
# =============================================================================
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
OUT="${REPLAY_OUT:-$REPO/tests/build/replay}"
CC="${CC:-cc}"
QUICK=0
[ "${1:-}" = "--quick" ] && QUICK=1
STATUS=0

mkdir -p "$OUT"
pass(){ echo "REPLAY $1 PASS  $2"; }
fail(){ echo "REPLAY $1 FAIL  $2"; STATUS=1; }

echo "############ 0: calibrate and generate plans ############"
python3 "$HERE/calibrate.py" >"$OUT/calibrate.log" 2>&1 || { echo "calibrate failed"; exit 1; }

DUR=40
[ $QUICK -eq 1 ] && DUR=30

python3 - "$OUT/plan.ppid30.jsonl" "$DUR" <<'PY'
import json, random, sys
out, dur = sys.argv[1], int(sys.argv[2])
rng = random.Random(42)
recs, seq, last_t = [], 0, 0.0
for i in range(dur * 30):
    is_idr = 1 if (i % 15 == 0) else 0
    sz = rng.randint(45000, 75000) if is_idr else rng.randint(4000, 14000)
    nominal = i * (1000.0 / 30.0)
    jitter = rng.uniform(0.0, 28.0) if (i % 7 != 0) else rng.uniform(25.0, 45.0)
    t = max(last_t + 1.5, nominal + jitter)
    last_t = t
    seq += 1; recs.append({"t": round(t, 3), "kind": "cfg", "bytes": 36, "idr": 0, "drop": 0, "seq": seq})
    seq += 1; recs.append({"t": round(t + 0.1, 3), "kind": "au", "bytes": sz, "idr": is_idr, "drop": 0, "seq": seq})
with open(out, "w") as f:
    f.write(json.dumps({"kind": "plan", "scenario": "ppid30"}) + "\n")
    for r in recs: f.write(json.dumps(r) + "\n")
PY
python3 "$HERE/gen_plan.py" -o "$OUT/plan.steady.jsonl"  --seconds "$DUR" --rate 23 --seed 7   >"$OUT/plan.steady.log"
python3 "$HERE/gen_plan.py" -o "$OUT/plan.startup.jsonl" --seconds "$DUR" --start 0  --seed 5  >"$OUT/plan.startup.log"
python3 "$HERE/gen_plan.py" -o "$OUT/plan.bursty.jsonl"  --seconds "$DUR" --start 600 --seed 3 >"$OUT/plan.bursty.log"

echo; echo "############ 1: build modular sender ############"
SENDER="$OUT/mib3clusterstream.native"
if "$CC" -O2 -Wall -Wextra -Werror -o "$SENDER" "$REPO"/src/sender/*.c 2>"$OUT/build.log"; then
  pass build "$(wc -c < "$SENDER" | tr -d ' ') bytes"
else
  fail build "$(tail -2 "$OUT/build.log" | tr '\n' ' ')"
  exit 1
fi

run_one() {
  local name="$1" target="$2"; shift 2
  local plan="$OUT/plan.$name.jsonl"
  local sock="$OUT/au.$name.sock"
  local trace="$OUT/trace.$name.tsv"
  local dg="$OUT/out.$name.dgrams"
  local logf="$OUT/sender.$name.log"
  rm -f "$sock" "$trace" "$dg" "$logf"

  "$SENDER" --in "unix:$sock" --out "file:$dg" --trace "$trace" --conn-state off "$@" >"$logf" 2>&1 &
  local pid=$!
  for _ in $(seq 1 100); do [ -S "$sock" ] && break; sleep 0.02; done
  if [ ! -S "$sock" ]; then
    fail "replay_$name" "sender never listened"
    kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null
    return 1
  fi
  python3 "$HERE/replay.py" --socket "$sock" --plan "$plan" --linger 0.8 >"$OUT/replay.$name.log" 2>&1
  sleep 0.4
  kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null
  python3 "$HERE/measure.py" --trace "$trace" --target "$target" --label "$name" \
          --json "$OUT/metrics.$name.json" >"$OUT/report.$name.txt"
}

echo; echo "############ 2: run all 4 scenarios in parallel (${DUR}s) ############"
run_one ppid30  140 &
P1=$!
run_one steady  450 --jit-ms 450 &
P2=$!
run_one startup 450 --jit-ms 450 &
P3=$!
run_one bursty  450 --jit-ms 450 &
P4=$!
wait $P1 $P2 $P3 $P4

for name in ppid30 steady startup bursty; do
  cat "$OUT/report.$name.txt"
done

echo; echo "############ 3: verdicts ############"
accept() {
  local name="$1" require_band="$2"
  local file="$OUT/metrics.$name.json"
  if python3 - "$file" "$require_band" <<'PY'
import json, sys
m = json.load(open(sys.argv[1]))
req_band = sys.argv[2] == "1"
v = m["verdict"]
ok = v["peak_under_61"] and v["underrun_below_ecu_fallback"] and (v["depth_p50_in_band"] or not req_band)
sys.exit(0 if ok else 1)
PY
  then pass "accept_$name" "ok"
  else fail "accept_$name" "missed bound (see report above)"
  fi
}
accept ppid30  1
accept steady  1
accept startup 1
accept bursty  1

echo; echo "############ 4: file-mode golden SHA-256 ############"
FIXTURE="$REPO/tests/fixtures/pathb_base.264"
GOLDEN=$(awk '/file_mode.golden/{print $1}' "$HERE/golden/file_mode.sha256")
"$SENDER" --in "$FIXTURE" --out "file:$OUT/file.dgrams" --gap-ms 1 --fps 30 --conn-state off >/dev/null 2>&1
HASH=$(shasum -a 256 "$OUT/file.dgrams" | awk '{print $1}')
if [ "$HASH" = "$GOLDEN" ]; then
  pass file_golden "$HASH"
else
  fail file_golden "got $HASH want $GOLDEN"
fi

echo
if [ $STATUS -eq 0 ]; then
  echo "REPLAY VERDICT PASS -- artifacts in $OUT"
else
  echo "REPLAY VERDICT FAIL -- artifacts in $OUT"
fi
exit $STATUS
