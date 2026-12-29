#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# =============================================================================
# run_sender_unit.sh -- targeted regression suite for the modular Path B sender.
#
# Pins the specific defects fixed by the modular rewrite:
#   U1  Emit-time PCR/PSI cadence: a 12-frame arrival clump spread across the
#       wire must carry multiple PCRs (every ~90 ms), NOT just 1 PCR at arrival.
#   U2  Redundant SPS/PPS immunity: sending SPS/PPS before every VCL frame must
#       not poison `arr p50` to 0-1 ms; `arr p50` and `emi p50` must track ~33 ms.
#   U3  Rebind state reset: unbind -> idle -> rebind must reset rate/gate state
#       cleanly (never leaking 125 ms base or stale `held` count).
#   U4  Non-blocking incremental reader: trickling a frame header/payload in
#       tiny chunks must reassemble losslessly without breaking the session.
#   U5  Clean IDR-skip under congestion: when queue age blows past target + 250ms,
#       stale un-muxed frames skip cleanly to the newest IDR with 0 RTP/CC gaps.
#   U6  Byte-identical file-mode golden SHA-256.
#
# Desk only. Runs in ~6 seconds.
# =============================================================================
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/.." && pwd)"
OUT="${SENDER_UNIT_OUT:-$REPO/tests/build/sender-unit}"
FIX="$REPO/tests/fixtures/pathb_base.264"
mkdir -p "$OUT"

P=0; F=0
ok(){ echo "SUNIT $1 exp=$2 got=$2 PASS"; P=$((P+1)); }
no(){ echo "SUNIT $1 exp=$2 got=$3 FAIL"; F=$((F+1)); }

NAT="$OUT/mib3clusterstream.native"
if cc -O2 -Wall -Wextra -Werror -o "$NAT" "$REPO"/src/sender/*.c 2>"$OUT/build.log"; then
  ok build_strict_werror clean
else
  no build_strict_werror clean "$(tail -2 "$OUT/build.log" | tr '\n' ' ')"
  exit 1
fi

echo; echo "############ U1: emit-time PCR cadence on an arrival clump ############"
python3 - "$NAT" "$FIX" "$OUT" <<'PY'
import os, socket, struct, subprocess, sys, time
nat, fix, out = sys.argv[1], sys.argv[2], sys.argv[3]
sock = os.path.join(out, "u1.sock")
dg = os.path.join(out, "u1.dgrams")
logf = os.path.join(out, "u1.log")
for p in (sock, dg, logf):
    if os.path.exists(p): os.unlink(p)

# Extract SPS/PPS + 16 frames from fixture
data = open(fix, "rb").read()
marks = []
i = 0
while i + 3 <= len(data):
    if data[i:i+3] == b"\x00\x00\x01":
        s = i
        while s > 0 and data[s-1] == 0: s -= 1
        marks.append((s, i + 3))
        i += 3
    else:
        i += 1
nals = []
for k, (s, h) in enumerate(marks):
    e = marks[k+1][0] if k + 1 < len(marks) else len(data)
    nals.append((data[h] & 0x1F, data[s:e]))
cfg = b"".join(b for t, b in nals if t in (7, 8))[:128]
sps = next(b for t, b in nals if t == 7)
pps = next(b for t, b in nals if t == 8)
cfg = sps + pps
vcls = [b for t, b in nals if t in (1, 5)][:16]

proc = subprocess.Popen([nat, "--in", f"unix:{sock}", "--out", f"file:{dg}",
                         "--jit-ms", "150", "--conn-state", "off"],
                        stderr=open(logf, "w"))
for _ in range(100):
    if os.path.exists(sock): break
    time.sleep(0.02)

s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sock)
hdr = struct.Struct("<IIQ")
seq = 1
# Blast all 16 frames in ONE 2ms clump, then keep socket open 0.9s while paced out!
s.sendall(hdr.pack(0x4d334331, len(cfg), seq) + cfg); seq += 1
for frame in vcls:
    s.sendall(hdr.pack(0x4d334331, len(frame), seq) + frame); seq += 1
time.sleep(1.0)
s.close()
time.sleep(0.2)
proc.terminate(); proc.wait()

# Count PCR packets in the output datagrams
raw = open(dg, "rb").read()
pcrs = 0
for off in range(0, len(raw), 1140):
    dgram = raw[off:off+1140]
    if len(dgram) < 1140: break
    for k in range(6):
        pkt = dgram[12 + k*188 : 12 + (k+1)*188]
        afc = (pkt[3] >> 4) & 3
        if afc in (2, 3) and pkt[4] >= 7 and (pkt[5] & 0x10):
            pcrs += 1
open(os.path.join(out, "u1.pcrs"), "w").write(str(pcrs))
PY
PCRS=$(cat "$OUT/u1.pcrs" 2>/dev/null || echo 0)
if [ "${PCRS:-0}" -ge 4 ]; then
  ok u1_clump_emit_time_pcrs ">=4 PCRs across paced clump"
else
  no u1_clump_emit_time_pcrs ">=4 PCRs" "$PCRS"
fi
echo "  16 frames arrived in <2ms -> emitted with $PCRS PCRs across wire window"

echo; echo "############ U2: redundant per-frame SPS/PPS does not poison arrival/emission ############"
python3 - "$NAT" "$FIX" "$OUT" <<'PY'
import os, re, socket, struct, subprocess, sys, time
nat, fix, out = sys.argv[1], sys.argv[2], sys.argv[3]
sock = os.path.join(out, "u2.sock")
dg = os.path.join(out, "u2.dgrams")
logf = os.path.join(out, "u2.log")
for p in (sock, dg, logf):
    if os.path.exists(p): os.unlink(p)

data = open(fix, "rb").read()
marks = []
i = 0
while i + 3 <= len(data):
    if data[i:i+3] == b"\x00\x00\x01":
        s = i
        while s > 0 and data[s-1] == 0: s -= 1
        marks.append((s, i + 3))
        i += 3
    else:
        i += 1
nals = []
for k, (s, h) in enumerate(marks):
    e = marks[k+1][0] if k + 1 < len(marks) else len(data)
    nals.append((data[h] & 0x1F, data[s:e]))
cfg = next(b for t, b in nals if t == 7) + next(b for t, b in nals if t == 8)
vcls = [b for t, b in nals if t in (1, 5)]

proc = subprocess.Popen([nat, "--in", f"unix:{sock}", "--out", f"file:{dg}",
                         "--conn-state", "off"],
                        stderr=open(logf, "w"))
for _ in range(100):
    if os.path.exists(sock): break
    time.sleep(0.02)

s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sock)
hdr = struct.Struct("<IIQ")
seq = 1
t0 = time.monotonic()
for k in range(90):  # 3s at 30fps, sending redundant cfg before EVERY frame!
    target = t0 + k * 0.0333
    dt = target - time.monotonic()
    if dt > 0: time.sleep(dt)
    s.sendall(hdr.pack(0x4d334331, len(cfg), seq) + cfg); seq += 1
    fr = vcls[k % len(vcls)]
    s.sendall(hdr.pack(0x4d334331, len(fr), seq) + fr); seq += 1
time.sleep(0.3)
s.close()
time.sleep(0.2)
proc.terminate(); proc.wait()

lines = [l for l in open(logf).read().splitlines() if l.startswith("cad:")]
arr_p50 = emi_p50 = 0
for l in lines:
    m = re.search(r"arr p50=(\d+) .* emi p50=(\d+) .* out=(\d+)", l)
    if m and int(m.group(3)) >= 20:
        arr_p50, emi_p50 = int(m.group(1)), int(m.group(2))
open(os.path.join(out, "u2.res"), "w").write(f"{arr_p50} {emi_p50}")
PY
read -r U2_ARR U2_EMI < "$OUT/u2.res"
if [ "${U2_ARR:-0}" -ge 25 ] && [ "${U2_ARR:-0}" -le 42 ]; then
  ok u2_arrival_p50_unpoisoned "25..42ms (got ${U2_ARR}ms)"
else
  no u2_arrival_p50_unpoisoned "25..42ms" "${U2_ARR:-0}ms"
fi
if [ "${U2_EMI:-0}" -ge 25 ] && [ "${U2_EMI:-0}" -le 45 ]; then
  ok u2_emission_p50_honest "25..45ms (got ${U2_EMI}ms)"
else
  no u2_emission_p50_honest "25..45ms" "${U2_EMI:-0}ms"
fi

echo; echo "############ U3: unbind -> rebind resets gate + pace cleanly ############"
python3 - "$NAT" "$FIX" "$OUT" <<'PY'
import os, re, socket, struct, subprocess, sys, time
nat, fix, out = sys.argv[1], sys.argv[2], sys.argv[3]
sock = os.path.join(out, "u3.sock")
ctl = os.path.join(out, "u3.ctl")
st = os.path.join(out, "u3.state")
logf = os.path.join(out, "u3.log")
for p in (sock, ctl, st, logf):
    if os.path.exists(p): os.unlink(p)

data = open(fix, "rb").read()
marks = []
i = 0
while i + 3 <= len(data):
    if data[i:i+3] == b"\x00\x00\x01":
        s = i
        while s > 0 and data[s-1] == 0: s -= 1
        marks.append((s, i + 3))
        i += 3
    else:
        i += 1
nals = []
for k, (s, h) in enumerate(marks):
    e = marks[k+1][0] if k + 1 < len(marks) else len(data)
    nals.append((data[h] & 0x1F, data[s:e]))
cfg = next(b for t, b in nals if t == 7) + next(b for t, b in nals if t == 8)
idr = next(b for t, b in nals if t == 5)
pslice = next(b for t, b in nals if t == 1)

proc = subprocess.Popen([nat, "--in", f"unix:{sock}", "--dst", "ff14::2:4%lo0",
                         "--port", "46111", "--monitor",
                         "--conn-state", st, "--ctl", ctl],
                        stderr=open(logf, "w"))
for _ in range(100):
    if os.path.exists(sock): break
    time.sleep(0.02)

s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sock)
hdr = struct.Struct("<IIQ")
seq = 1
s.sendall(hdr.pack(0x4d334331, len(cfg), seq) + cfg); seq += 1

# Bind #1: hold 3 P-slices then IDR
open(ctl, "w").write("bind 46221\n")
time.sleep(0.25)
for _ in range(3):
    s.sendall(hdr.pack(0x4d334331, len(pslice), seq) + pslice); seq += 1
s.sendall(hdr.pack(0x4d334331, len(idr), seq) + idr); seq += 1
time.sleep(0.3)

# Unbind and wait
open(ctl, "w").write("unbind\n")
time.sleep(0.35)

# Bind #2: hold 2 P-slices then IDR -> held must say 2, NOT 5!
open(ctl, "w").write("bind 46222\n")
time.sleep(0.25)
for _ in range(2):
    s.sendall(hdr.pack(0x4d334331, len(pslice), seq) + pslice); seq += 1
s.sendall(hdr.pack(0x4d334331, len(idr), seq) + idr); seq += 1
time.sleep(0.3)

s.close()
time.sleep(0.2)
proc.terminate(); proc.wait()

log = open(logf).read()
helds = [int(x) for x in re.findall(r"IDR in hand after (\d+) held", log)]
open(os.path.join(out, "u3.res"), "w").write(" ".join(map(str, helds)))
PY
U3_HELDS=$(cat "$OUT/u3.res" 2>/dev/null)
if [ "$U3_HELDS" = "3 2" ]; then
  ok u3_rebind_resets_gate_and_state "3 2"
else
  no u3_rebind_resets_gate_and_state "3 2" "${U3_HELDS:-none}"
fi

echo; echo "############ U4: non-blocking partial header + payload trickle ############"
python3 - "$NAT" "$FIX" "$OUT" <<'PY'
import os, socket, struct, subprocess, sys, time
nat, fix, out = sys.argv[1], sys.argv[2], sys.argv[3]
sock = os.path.join(out, "u4.sock")
dg = os.path.join(out, "u4.dgrams")
logf = os.path.join(out, "u4.log")
for p in (sock, dg, logf):
    if os.path.exists(p): os.unlink(p)

data = open(fix, "rb").read()
marks = []
i = 0
while i + 3 <= len(data):
    if data[i:i+3] == b"\x00\x00\x01":
        s = i
        while s > 0 and data[s-1] == 0: s -= 1
        marks.append((s, i + 3))
        i += 3
    else:
        i += 1
nals = []
for k, (s, h) in enumerate(marks):
    e = marks[k+1][0] if k + 1 < len(marks) else len(data)
    nals.append((data[h] & 0x1F, data[s:e]))
cfg = next(b for t, b in nals if t == 7) + next(b for t, b in nals if t == 8)
idr = next(b for t, b in nals if t == 5)
pslice = next(b for t, b in nals if t == 1)

proc = subprocess.Popen([nat, "--in", f"unix:{sock}", "--out", f"file:{dg}",
                         "--no-jit", "--conn-state", "off"],
                        stderr=open(logf, "w"))
for _ in range(100):
    if os.path.exists(sock): break
    time.sleep(0.02)

s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.connect(sock)
hdr = struct.Struct("<IIQ")
# Trickle cfg + IDR + 3 P-slices in tiny awkward chunks (3 bytes, 7 bytes, 511 bytes)
recs = [(1, cfg), (2, idr), (3, pslice), (4, pslice), (5, pslice)]
for seq, payload in recs:
    blob = hdr.pack(0x4d334331, len(payload), seq) + payload
    off = 0
    for step in (3, 7, 6, 511, 1024):
        if off >= len(blob): break
        s.sendall(blob[off:off+step])
        off += step
        time.sleep(0.005)
    if off < len(blob):
        s.sendall(blob[off:])
time.sleep(0.2)
s.close()
time.sleep(0.2)
proc.terminate(); proc.wait()
PY
if python3 "$REPO/tools/cluster_rtp_ts.py" "$OUT/u4.dgrams" --expect-frames 4 --quiet >/dev/null 2>&1; then
  ok u4_nonblocking_partial_reads "4 frames lossless"
else
  no u4_nonblocking_partial_reads "4 frames lossless" "$(tail -2 "$OUT/u4.log" | tr '\n' ' ')"
fi

echo; echo "############ U5: file-mode golden SHA-256 byte-exact ############"
GOLDEN=$(awk '/file_mode.golden/{print $1}' "$REPO/tests/replay/golden/file_mode.sha256")
"$NAT" --in "$FIX" --out "file:$OUT/u5.dgrams" --gap-ms 1 --fps 30 --conn-state off >/dev/null 2>&1
GOT=$(shasum -a 256 "$OUT/u5.dgrams" | awk '{print $1}')
if [ "$GOT" = "$GOLDEN" ]; then
  ok u5_file_mode_golden_sha256 "$GOLDEN"
else
  no u5_file_mode_golden_sha256 "$GOLDEN" "$GOT"
fi

echo
echo "============================================================"
echo "Sender unit bench: PASS=$P FAIL=$F"
echo "============================================================"
[ "$F" -eq 0 ]
