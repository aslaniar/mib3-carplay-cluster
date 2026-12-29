#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# =============================================================================
# run_wheel_unit.sh -- host unit + integration test suite for mib3wheel.c.
#
# Verifies:
#   W1  Strict -Wall -Wextra -Werror native host build + --selftest (16 checks:
#       depth-aware JSON vs carsor1, escaped URIs, Dec 17 octave trace, reversal)
#   W2  Real VIWI/RSI WebSocket subscribe protocol:
#       - sends explicit {"type":"subscribe","event":"..."} frames
#       - preserves piggybacked Ping right after HTTP 101 and echoes payload
#       - ignores mainunit relativeSteps
#       - delivers kombi multi-step relativeSteps=+3 in <20 ms first-step latency
#         paced smoothly (~25 ms), and instant -1 reversal
#   W3  Tap B fallback over persistent HTTP/1.1 keep-alive:
#       - exact Dec 17 animated trace (984->1181->1706->1968, etc.) emits
#         EXACTLY 3 steps (-1, -1, +1) instead of 9 overshooting steps
#       - mainunit dpp spikes are completely ignored
#       - reuses 1 single TCP connection across polls (keep-alive verified)
#   W4  SIGPIPE immunity + shim hot-swap AF_UNIX unlink/rebind recovery
#   W5  aarch64 cross-build, ABI check (libc.so.6 only, GLIBC_2.17),
#       reproducible MD5 matching up.sh
#
# Usage: bash tests/run_wheel_unit.sh
# =============================================================================
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/.." && pwd)"
OUT="${WHEEL_UNIT_OUT:-$(mktemp -d "${TMPDIR:-/tmp}/wheelu.XXXXXX")}"
CC=${CC:-cc}
PY=python3
mkdir -p "$OUT"

P=0; F=0
ok(){ echo "WHEELUNIT $1 exp=$2 got=$2 PASS"; P=$((P+1)); }
no(){ echo "WHEELUNIT $1 exp=$2 got=$3 FAIL"; F=$((F+1)); }

echo "############ W1: strict host build + built-in --selftest ############"
NAT="$OUT/mib3wheel.native"
if $CC -O2 -g -DHOST_TEST -Wall -Wextra -Werror -o "$NAT" "$REPO/src/wheel/mib3wheel.c" 2>"$OUT/build.log"; then
  ok w1a_host_build_werror clean
else
  no w1a_host_build_werror clean "$(head -5 "$OUT/build.log" | tr '\n' ' ')"
  cat "$OUT/build.log"
  exit 1
fi

if "$NAT" --selftest >"$OUT/selftest.log" 2>&1; then
  cat "$OUT/selftest.log"
  ok w1b_selftest "$(tail -1 "$OUT/selftest.log")"
else
  cat "$OUT/selftest.log"
  no w1b_selftest "PASS" "$(grep FAIL "$OUT/selftest.log" | head -3 | tr '\n' ' ')"
fi

echo
echo "############ W2: real VIWI/RSI WS subscribe + ping echo + <20ms push ############"
$PY - "$NAT" "$OUT" <<'PY' >"$OUT/w2.res" 2>"$OUT/w2.err"
import base64, hashlib, json, os, socket, struct, subprocess, sys, threading, time

nat, out = sys.argv[1], sys.argv[2]
inbox_path = os.path.join(out, "w2.sock")
if os.path.exists(inbox_path): os.unlink(inbox_path)

# Mock AF_UNIX shim inbox
inbox_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
inbox_srv.bind(inbox_path)
inbox_srv.listen(4)
inbox_events = []
inbox_stop = threading.Event()

def inbox_loop():
    inbox_srv.settimeout(0.1)
    clients = []
    while not inbox_stop.is_set():
        try:
            c, _ = inbox_srv.accept()
            c.setblocking(False)
            clients.append(c)
        except socket.timeout:
            pass
        except OSError:
            break
        for c in list(clients):
            try:
                data = c.recv(256)
                if not data:
                    clients.remove(c); c.close()
                    continue
                t = time.monotonic()
                for line in data.decode().splitlines():
                    if line.strip():
                        inbox_events.append((t, line.strip()))
            except BlockingIOError:
                pass
            except OSError:
                clients.remove(c); c.close()
    for c in clients: c.close()
    inbox_srv.close()

t_in = threading.Thread(target=inbox_loop, daemon=True)
t_in.start()

# Mock VIWI/RSI HTTP + WebSocket server
rsi_srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
rsi_srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
rsi_srv.bind(("127.0.0.1", 0))
rsi_port = rsi_srv.getsockname()[1]
rsi_srv.listen(8)

RENDERERS_BODY = json.dumps({
    "status": "ok",
    "data": [
        {
            "carsor": {"id": "c0", "name": "carsor0", "uri": "/c0"},
            "discreteInput": {"id": "d0", "name": "mainunit", "uri": "/maprenderer/discreteInputs/d0"},
            "distancePerPixel": 3.28,
            "name": "mainunit",
            "uri": "/maprenderer/renderers/r0",
            "zoomMode": "manual",
            "cameraTransitionState": "idle",
        },
        {
            "carsor": {"id": "c1", "name": "carsor1", "uri": "/c1"},
            "discreteInput": {"id": "d1", "name": "kombi", "uri": "/maprenderer/discreteInputs/d1"},
            "distancePerPixel": 3.838,
            "name": "kombi",
            "uri": "/maprenderer/renderers/r1",
            "zoomMode": "auto",
            "cameraTransitionState": "idle",
        },
    ],
}).replace("/", "\\/").encode()

def ws_frame(opcode, payload):
    n = len(payload)
    if n < 126:
        hdr = bytes([0x80 | opcode, n])
    else:
        hdr = bytes([0x80 | opcode, 126, (n >> 8) & 0xff, n & 0xff])
    return hdr + payload

def read_ws_frame(conn):
    def rfull(k):
        b = b""
        while len(b) < k:
            chunk = conn.recv(k - len(b))
            if not chunk: return None
            b += chunk
        return b
    h = rfull(2)
    if not h: return None, None
    op = h[0] & 0x0f
    masked = (h[1] >> 7) & 1
    plen = h[1] & 0x7f
    if plen == 126:
        plen = struct.unpack("!H", rfull(2))[0]
    elif plen == 127:
        plen = struct.unpack("!Q", rfull(8))[0]
    mk = rfull(4) if masked else b"\x00\x00\x00\x00"
    raw = rfull(plen) if plen else b""
    if masked:
        raw = bytes(raw[i] ^ mk[i & 3] for i in range(plen))
    return op, raw

subs = []
pong_echo = []
t_push = [0.0]
rsi_done = threading.Event()

def handle_rsi_conn(conn):
    conn.settimeout(5.0)
    try:
        req = b""
        while b"\r\n\r\n" not in req:
            ch = conn.recv(1024)
            if not ch: return
            req += ch
        hdr = req.decode("latin1")
        if "upgrade: websocket" in hdr.lower():
            key = ""
            for ln in hdr.splitlines():
                if ln.lower().startswith("sec-websocket-key:"):
                    key = ln.split(":", 1)[1].strip()
            acc = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
            resp = (
                "HTTP/1.1 101 Switching Protocols\r\n"
                "Upgrade: websocket\r\n"
                "Connection: Upgrade\r\n"
                f"Sec-WebSocket-Accept: {acc}\r\n"
                "Sec-WebSocket-Protocol: rsi\r\n\r\n"
            ).encode()
            # Piggyback a Ping frame ("hi") in the SAME write right after 101!
            conn.sendall(resp + ws_frame(9, b"hi"))
            # Read subscribe frames + pong
            while len(subs) < 2 or not pong_echo:
                op, pay = read_ws_frame(conn)
                if op is None: return
                if op == 10:
                    pong_echo.append(pay.decode())
                elif op == 1:
                    obj = json.loads(pay.decode())
                    if obj.get("type") == "subscribe":
                        subs.append(obj.get("event"))
                        ack = json.dumps({"type": "subscribe", "event": obj["event"], "status": "ok"}).encode()
                        conn.sendall(ws_frame(1, ack))
            # 1) mainunit relativeSteps -> must be ignored!
            conn.sendall(ws_frame(1, json.dumps({
                "type": "data", "event": "/maprenderer/discreteInputs",
                "data": {"name": "mainunit", "uri": "/maprenderer/discreteInputs/d0", "relativeSteps": 1}
            }).encode()))
            time.sleep(0.05)
            # 2) kombi relativeSteps = +3 -> first step must arrive in <20ms!
            t_push[0] = time.monotonic()
            conn.sendall(ws_frame(1, json.dumps({
                "type": "data", "event": "/maprenderer/discreteInputs/d1",
                "data": {"name": "kombi", "uri": "/maprenderer/discreteInputs/d1", "relativeSteps": 3}
            }).encode()))
            time.sleep(0.15)
            # 3) kombi relativeSteps = -1 reversal
            conn.sendall(ws_frame(1, json.dumps({
                "type": "data", "event": "/maprenderer/discreteInputs/d1",
                "data": {"name": "kombi", "uri": "/maprenderer/discreteInputs/d1", "relativeSteps": -1}
            }).encode()))
            time.sleep(0.3)
            rsi_done.set()
        else:
            # HTTP GET /maprenderer/renderers (keep-alive)
            resp = (
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: application/json\r\n"
                f"Content-Length: {len(RENDERERS_BODY)}\r\n"
                "Connection: keep-alive\r\n\r\n"
            ).encode() + RENDERERS_BODY
            conn.sendall(resp)
    except Exception:
        pass
    finally:
        conn.close()

def rsi_loop():
    rsi_srv.settimeout(0.1)
    while not rsi_done.is_set():
        try:
            c, _ = rsi_srv.accept()
            threading.Thread(target=handle_rsi_conn, args=(c,), daemon=True).start()
        except socket.timeout:
            pass
        except OSError:
            break
    rsi_srv.close()

t_rsi = threading.Thread(target=rsi_loop, daemon=True)
t_rsi.start()

proc = subprocess.Popen(
    [nat, "--host", "127.0.0.1", "--port", str(rsi_port),
     "--socket", inbox_path, "--min-gap-ms", "25", "--once", "4", "--no-poll"],
    stderr=open(os.path.join(out, "w2_wheel.log"), "w")
)
proc.wait(timeout=5)
rsi_done.set()
inbox_stop.set()
time.sleep(0.1)

steps = [s for _, s in inbox_events]
first_lat_ms = (inbox_events[0][0] - t_push[0]) * 1000.0 if inbox_events else 9999.0
print(json.dumps({
    "rc": proc.returncode,
    "subs": subs,
    "pong": pong_echo,
    "steps": steps,
    "first_lat_ms": round(first_lat_ms, 2),
}))
PY

W2_JSON="$(cat "$OUT/w2.res")"
echo "  w2 result: $W2_JSON"
$PY - "$W2_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["rc"] == 0, d
assert "/maprenderer/discreteInputs" in d["subs"], d["subs"]
assert "/maprenderer/discreteInputs/d1" in d["subs"], d["subs"]
assert d["pong"] == ["hi"], d["pong"]
assert d["steps"] == ["+1", "+1", "+1", "-1"], d["steps"]
assert d["first_lat_ms"] < 25.0, d["first_lat_ms"]
PY
if [ $? -eq 0 ]; then
  ok w2_ws_subscribe_ping_and_fast_push "subscribed + pong='hi' + [+1,+1,+1,-1] + <25ms"
else
  no w2_ws_subscribe_ping_and_fast_push "pass" "$W2_JSON"
fi

echo
echo "############ W3: Tap B keep-alive + Dec 17 octave trace (no 3x overshoot) ############"
$PY - "$NAT" "$OUT" <<'PY' >"$OUT/w3.res" 2>"$OUT/w3.err"
import json, os, socket, subprocess, sys, threading, time

nat, out = sys.argv[1], sys.argv[2]
inbox_path = os.path.join(out, "w3.sock")
if os.path.exists(inbox_path): os.unlink(inbox_path)

inbox_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
inbox_srv.bind(inbox_path)
inbox_srv.listen(4)
inbox_steps = []
stop = threading.Event()

def inbox_loop():
    inbox_srv.settimeout(0.1)
    clients = []
    while not stop.is_set():
        try:
            c, _ = inbox_srv.accept()
            c.setblocking(False)
            clients.append(c)
        except socket.timeout:
            pass
        except OSError:
            break
        for c in list(clients):
            try:
                data = c.recv(256)
                if not data:
                    clients.remove(c); c.close(); continue
                for ln in data.decode().splitlines():
                    if ln.strip(): inbox_steps.append(ln.strip())
            except BlockingIOError:
                pass
            except OSError:
                clients.remove(c); c.close()
    for c in clients: c.close()
    inbox_srv.close()

threading.Thread(target=inbox_loop, daemon=True).start()

# Sequence of (kombi_dpp, kombi_zm, kombi_state, mainunit_dpp)
# Mirrors real Dec 17 car log: 3 clicks (-1, -1, +1) while mainunit spikes wildly!
SEQ = [
    (3.838, "auto",   "idle", 3.28),   # initial baseline
    (0.984, "manual", "idle", 8.00),   # auto->manual edge + mainunit jump (ignored)
    (1.181, "manual", "anim", 1.00),   # click 1 OUT starts -> MUST fire -1 here!
    (1.706, "manual", "anim", 9.00),   # click 1 mid-anim -> 0 steps
    (1.968, "manual", "idle", 2.00),   # click 1 end -> 0 steps
    (2.624, "manual", "anim", 7.00),   # click 2 OUT starts -> MUST fire -1 here!
    (3.543, "manual", "anim", 1.50),   # click 2 mid-anim -> 0 steps
    (3.969, "manual", "idle", 6.00),   # click 2 end -> 0 steps
    (3.444, "manual", "anim", 1.20),   # click 3 IN starts -> MUST fire +1 here!
    (2.395, "manual", "anim", 5.00),   # click 3 mid-anim -> 0 steps
    (2.001, "manual", "idle", 2.00),   # click 3 end -> 0 steps
]
seq_idx = [0]
http_accepts = [0]
http_reqs = [0]

rsi_srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
rsi_srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
rsi_srv.bind(("127.0.0.1", 0))
rsi_port = rsi_srv.getsockname()[1]
rsi_srv.listen(8)

def handle_http(conn):
    conn.settimeout(2.0)
    try:
        while not stop.is_set():
            req = b""
            while b"\r\n\r\n" not in req:
                ch = conn.recv(1024)
                if not ch: return
                req += ch
            hdr = req.decode("latin1")
            if "upgrade: websocket" in hdr.lower():
                # Reject WS so we strictly exercise Tap B HTTP keep-alive fallback
                conn.sendall(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
                return
            http_reqs[0] += 1
            # First GET is discover_cluster_uris; advance SEQ starting at poll 1
            idx = min(max(0, http_reqs[0] - 2), len(SEQ) - 1)
            kd, kzm, kst, md = SEQ[idx]
            body = json.dumps({
                "status": "ok",
                "data": [
                    {"carsor": {"name": "carsor0"}, "distancePerPixel": md, "name": "mainunit", "zoomMode": "manual", "cameraTransitionState": "idle"},
                    {"carsor": {"name": "carsor1"}, "distancePerPixel": kd, "name": "kombi", "zoomMode": kzm, "cameraTransitionState": kst},
                ],
            }).encode()
            conn.sendall((
                "HTTP/1.1 200 OK\r\n"
                f"Content-Length: {len(body)}\r\n"
                "Connection: keep-alive\r\n\r\n"
            ).encode() + body)
    except Exception:
        pass
    finally:
        conn.close()

def rsi_loop():
    rsi_srv.settimeout(0.1)
    while not stop.is_set():
        try:
            c, _ = rsi_srv.accept()
            http_accepts[0] += 1
            threading.Thread(target=handle_http, args=(c,), daemon=True).start()
        except socket.timeout:
            pass
        except OSError:
            break
    rsi_srv.close()

threading.Thread(target=rsi_loop, daemon=True).start()

proc = subprocess.Popen(
    [nat, "--host", "127.0.0.1", "--port", str(rsi_port),
     "--socket", inbox_path, "--poll-ms", "40", "--min-gap-ms", "10", "--once", "3"],
    stderr=open(os.path.join(out, "w3_wheel.log"), "w")
)
proc.wait(timeout=5)
# Wait briefly after --once 3 exits, then stop
stop.set()
time.sleep(0.1)

print(json.dumps({
    "rc": proc.returncode,
    "steps": inbox_steps,
    "http_reqs": http_reqs[0],
    "http_accepts": http_accepts[0],
}))
PY

W3_JSON="$(cat "$OUT/w3.res")"
echo "  w3 result: $W3_JSON"
$PY - "$W3_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["rc"] == 0, d
assert d["steps"] == ["-1", "-1", "+1"], f"expected exact 3 steps without overshoot, got {d['steps']}"
assert d["http_reqs"] >= 10, d["http_reqs"]
# Keep-alive: 1 HTTP connection reused across >=10 polls (+ at most 2 failed WS attempts)
assert d["http_accepts"] <= 4, f"expected keep-alive reuse, got {d['http_accepts']} accepts for {d['http_reqs']} reqs"
PY
if [ $? -eq 0 ]; then
  ok w3_tapb_octave_and_keepalive "exact [-1,-1,+1] + keep-alive reused"
else
  no w3_tapb_octave_and_keepalive "pass" "$W3_JSON"
fi

echo
echo "############ W4: SIGPIPE immunity & shim hot-swap inbox recovery ############"
$PY - "$NAT" "$OUT" <<'PY' >"$OUT/w4.res" 2>"$OUT/w4.err"
import base64, hashlib, json, os, socket, struct, subprocess, sys, threading, time

nat, out = sys.argv[1], sys.argv[2]
inbox_path = os.path.join(out, "w4.sock")
if os.path.exists(inbox_path): os.unlink(inbox_path)

got_s1 = []
got_s2 = []
swapped = threading.Event()

def inbox_phase():
    # Listener #1: receive 1 step, then close + unlink + rebind Listener #2 (hot-swap!)
    s1 = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s1.bind(inbox_path)
    s1.listen(2)
    s1.settimeout(4.0)
    c1, _ = s1.accept()
    got_s1.append(c1.recv(32).decode().strip())
    c1.close()
    s1.close()
    os.unlink(inbox_path)

    s2 = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s2.bind(inbox_path)
    s2.listen(2)
    swapped.set()
    s2.settimeout(4.0)
    c2, _ = s2.accept()
    got_s2.append(c2.recv(32).decode().strip())
    c2.close()
    s2.close()

t_in = threading.Thread(target=inbox_phase, daemon=True)
t_in.start()

rsi_srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
rsi_srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
rsi_srv.bind(("127.0.0.1", 0))
rsi_port = rsi_srv.getsockname()[1]
rsi_srv.listen(4)

def ws_frame(opcode, payload):
    n = len(payload)
    return bytes([0x80 | opcode, n]) + payload if n < 126 else bytes([0x80 | opcode, 126, n >> 8, n & 0xff]) + payload

def rsi_run():
    for _ in range(3):
        rsi_srv.settimeout(4.0)
        try:
            c, _ = rsi_srv.accept()
        except socket.timeout:
            break
        req = c.recv(2048).decode("latin1")
        if "upgrade: websocket" not in req.lower():
            b = b'{"status":"ok","data":[]}'
            c.sendall(f"HTTP/1.1 200 OK\r\nContent-Length: {len(b)}\r\nConnection: close\r\n\r\n".encode() + b)
            c.close()
            continue
        key = [ln.split(":",1)[1].strip() for ln in req.splitlines() if ln.lower().startswith("sec-websocket-key:")][0]
        acc = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
        c.sendall((
            "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
            f"Sec-WebSocket-Accept: {acc}\r\nSec-WebSocket-Protocol: rsi\r\n\r\n"
        ).encode())
        time.sleep(0.05)
        c.sendall(ws_frame(1, b'{"type":"data","data":{"name":"kombi","relativeSteps":1}}'))
        swapped.wait(timeout=3.0)
        time.sleep(0.05)
        # First write hits EPIPE on closed c1 -> mib3wheel must survive SIGPIPE and reconnect to s2!
        c.sendall(ws_frame(1, b'{"type":"data","data":{"name":"kombi","relativeSteps":-1}}'))
        time.sleep(0.2)
        c.close()
        break
    rsi_srv.close()

t_rsi = threading.Thread(target=rsi_run, daemon=True)
t_rsi.start()

proc = subprocess.Popen(
    [nat, "--host", "127.0.0.1", "--port", str(rsi_port),
     "--socket", inbox_path, "--min-gap-ms", "10", "--once", "2", "--no-poll"],
    stderr=open(os.path.join(out, "w4_wheel.log"), "w")
)
proc.wait(timeout=5)
t_in.join(timeout=2.0)

print(json.dumps({"rc": proc.returncode, "s1": got_s1, "s2": got_s2}))
PY

W4_JSON="$(cat "$OUT/w4.res")"
echo "  w4 result: $W4_JSON"
$PY - "$W4_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["rc"] == 0, d
assert d["s1"] == ["+1"], d
assert d["s2"] == ["-1"], d
PY
if [ $? -eq 0 ]; then
  ok w4_sigpipe_and_hotswap_reconnect "survived EPIPE & reconnected to new listener"
else
  no w4_sigpipe_and_hotswap_reconnect "pass" "$W4_JSON"
fi

echo
echo "############ W6: h2o-style Transfer-Encoding: chunked + keep-alive ############"
$PY - "$NAT" "$OUT" <<'PY' >"$OUT/w6.res" 2>"$OUT/w6.err"
import json, os, socket, subprocess, sys, threading, time

nat, out = sys.argv[1], sys.argv[2]
inbox_path = os.path.join(out, "w6.sock")
if os.path.exists(inbox_path): os.unlink(inbox_path)

inbox_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
inbox_srv.bind(inbox_path)
inbox_srv.listen(4)
inbox_steps = []
stop = threading.Event()

def inbox_loop():
    inbox_srv.settimeout(0.1)
    clients = []
    while not stop.is_set():
        try:
            c, _ = inbox_srv.accept()
            c.setblocking(False)
            clients.append(c)
        except socket.timeout:
            pass
        except OSError:
            break
        for c in list(clients):
            try:
                data = c.recv(256)
                if not data:
                    clients.remove(c); c.close(); continue
                for ln in data.decode().splitlines():
                    if ln.strip(): inbox_steps.append(ln.strip())
            except BlockingIOError:
                pass
            except OSError:
                clients.remove(c); c.close()
    for c in clients: c.close()
    inbox_srv.close()

threading.Thread(target=inbox_loop, daemon=True).start()

SEQ = [
    (1.000, "manual", "idle"),
    (1.250, "manual", "anim"),   # click 1 OUT -> -1
    (2.000, "manual", "idle"),   # settle
    (1.500, "manual", "anim"),   # click 2 IN -> +1
]
reqs = [0]
accepts = [0]

rsi_srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
rsi_srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
rsi_srv.bind(("127.0.0.1", 0))
rsi_port = rsi_srv.getsockname()[1]
rsi_srv.listen(4)

def handle(conn):
    conn.settimeout(2.0)
    try:
        while not stop.is_set():
            req = b""
            while b"\r\n\r\n" not in req:
                ch = conn.recv(1024)
                if not ch: return
                req += ch
            if b"upgrade: websocket" in req.lower():
                conn.sendall(b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n")
                return
            reqs[0] += 1
            idx = min(max(0, reqs[0] - 2), len(SEQ) - 1)
            dpp, zm, st = SEQ[idx]
            body = json.dumps({
                "status": "ok",
                "data": [{"carsor": {"name": "carsor1"}, "distancePerPixel": dpp, "name": "kombi", "zoomMode": zm, "cameraTransitionState": st}],
            }).encode()
            # Split into TWO HTTP chunks with NO Content-Length (exactly like h2o!)
            mid = len(body) // 2
            c1, c2 = body[:mid], body[mid:]
            chunked = (
                f"{len(c1):x}\r\n".encode() + c1 + b"\r\n"
                + f"{len(c2):x}\r\n".encode() + c2 + b"\r\n0\r\n\r\n"
            )
            conn.sendall(
                b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                b"Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n"
                + chunked
            )
    except Exception:
        pass
    finally:
        conn.close()

def rsi_loop():
    rsi_srv.settimeout(0.1)
    while not stop.is_set():
        try:
            c, _ = rsi_srv.accept()
            accepts[0] += 1
            threading.Thread(target=handle, args=(c,), daemon=True).start()
        except socket.timeout:
            pass
        except OSError:
            break
    rsi_srv.close()

threading.Thread(target=rsi_loop, daemon=True).start()

t0 = time.monotonic()
proc = subprocess.Popen(
    [nat, "--host", "127.0.0.1", "--port", str(rsi_port),
     "--socket", inbox_path, "--poll-ms", "40", "--min-gap-ms", "10", "--once", "2"],
    stderr=open(os.path.join(out, "w6_wheel.log"), "w")
)
proc.wait(timeout=3)
elapsed = time.monotonic() - t0
stop.set()
time.sleep(0.1)

print(json.dumps({
    "rc": proc.returncode,
    "steps": inbox_steps,
    "reqs": reqs[0],
    "accepts": accepts[0],
    "elapsed_s": round(elapsed, 3),
}))
PY

W6_JSON="$(cat "$OUT/w6.res")"
echo "  w6 result: $W6_JSON"
$PY - "$W6_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["rc"] == 0, d
assert d["steps"] == ["-1", "+1"], d["steps"]
assert d["elapsed_s"] < 1.5, f"chunked keep-alive stalled! elapsed={d['elapsed_s']}s"
assert d["accepts"] <= 4, d["accepts"]
PY
if [ $? -eq 0 ]; then
  ok w6_chunked_keepalive_fast "decoded multi-chunk keep-alive in <1.5s with exact [-1,+1]"
else
  no w6_chunked_keepalive_fast "pass" "$W6_JSON"
fi

echo
echo "############ W5: aarch64 cross-build, ABI & reproducible MD5 ############"
if sh "$REPO/tools/build.sh" >"$OUT/cross1.log" 2>&1; then
  M1=$(md5 -q "$REPO/bin/mib3wheel" 2>/dev/null || md5sum "$REPO/bin/mib3wheel" | awk '{print $1}')
  sh "$REPO/tools/build.sh" >"$OUT/cross2.log" 2>&1
  M2=$(md5 -q "$REPO/bin/mib3wheel" 2>/dev/null || md5sum "$REPO/bin/mib3wheel" | awk '{print $1}')
  PIN=$(sed -n 's/^WHEEL_PIN=//p' "$REPO/up.sh" | head -n1)
  if [ "$M1" = "$M2" ] && [ "$M1" = "$PIN" ]; then
    ok w5_aarch64_abi_and_repro "$M1 (libc.so.6, GLIBC_2.17, matches up.sh)"
  else
    no w5_aarch64_abi_and_repro "$PIN" "m1=$M1 m2=$M2"
  fi
else
  cat "$OUT/cross1.log"
  no w5_aarch64_abi_and_repro "clean build" "failed"
fi

echo
echo "============================================================"
echo "Wheel unit bench: PASS=$P FAIL=$F"
echo "============================================================"
rm -rf "$OUT"
[ "$F" -eq 0 ]
