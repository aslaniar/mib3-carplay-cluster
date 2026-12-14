#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# =============================================================================
# run_wire_shape.sh -- measure WHEN the sender writes, not what it writes.
#
# The other benches prove the container byte-for-byte. A datagram capture carries
# no timestamps, so none of them can see the thing that actually broke the cluster
# in the past: a frame leaving as a clump. --stats-timing records the monotonic
# time of every write and reports the inter-datagram gap distribution and the peak
# number of datagrams inside any 25 ms window. That is the only desk measurement
# of pacing.
#
# The feed is deliberately bursty and has holes (tools/feed_shape.py), because a
# uniform source cannot distinguish a good pacer from no pacer.
#
# Prints the numbers either way; asserts only the bound that has an external
# justification: the unit's own stream peaks at 61 datagrams per 25 ms on this
# interface, so anything at or below that is not denser than the reference.
#
# usage: run_wire_shape.sh [binary]
# =============================================================================
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/.." && pwd)"
OUT="${WIRE_SHAPE_OUT:-$REPO/tests/build/wire-shape}"
FIXTURE="$REPO/tests/fixtures/pathb_base.264"
SENDER="${1:-}"

mkdir -p "$OUT"
if [ -z "$SENDER" ]; then
  SENDER="$OUT/sender"
  cc -O2 -o "$SENDER" "$REPO/src/sender/mib3clusterstream.c" || {
    echo "wire-shape: build failed"; exit 1; }
fi

SOCKET="$OUT/au.sock"
DATAGRAMS="$OUT/out.dgrams"
LOG="$OUT/sender.log"
rm -f "$SOCKET" "$DATAGRAMS" "$LOG"

"$SENDER" --in "unix:$SOCKET" --out "file:$DATAGRAMS" --stats-timing \
          --jit-ms "${WIRE_SHAPE_JIT_MS:-300}" 2>"$LOG" &
PID=$!
for _ in $(seq 1 100); do [ -S "$SOCKET" ] && break; sleep 0.05; done

python3 "$REPO/tools/feed_shape.py" "$FIXTURE" "$SOCKET" \
        --frames 50 --fps 17 --burst 6 --hole-ms 300 --hole-every 20 >"$OUT/feed.log" 2>&1
sleep 1.0
kill "$PID" 2>/dev/null; wait "$PID" 2>/dev/null

SUMMARY=$(grep -m1 'timing: writes=' "$LOG")
if [ -z "$SUMMARY" ]; then
  echo "wire-shape: no --stats-timing report (sender log follows)"
  tail -5 "$LOG"
  exit 1
fi

PEAK=$(sed -n 's/.*peak-dg\/25ms=\([0-9]*\).*/\1/p' "$LOG" | head -1)
LONGEST=$(sed -n 's/.*longest-gap=\([0-9]*\) us.*/\1/p' "$LOG" | head -1)
GAPS=$(sed -n 's/.*gaps>20ms=\([0-9]*\).*/\1/p' "$LOG" | head -1)
WRITES=$(sed -n 's/.*writes=\([0-9]*\).*/\1/p' "$LOG" | head -1)

echo "wire-shape: $SUMMARY"
grep -E '^  timing:' "$LOG" | sed 's/^/  /'

STATUS=0
# The unit's own sender peaks at 61 datagrams per 25 ms on the same interface.
if [ "${PEAK:-9999}" -le 61 ]; then
  echo "wire-shape: peak-dg/25ms=$PEAK <= 61 PASS (reference stream's peak)"
else
  echo "wire-shape: peak-dg/25ms=$PEAK > 61 FAIL (denser than the reference stream)"
  STATUS=1
fi
echo "wire-shape: writes=$WRITES longest-gap=${LONGEST}us gaps>20ms=${GAPS}"
echo "wire-shape: artifacts in $OUT"
exit $STATUS
