#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""replay.py -- drive the Path B sender over its Unix socket, in real time.

The sender's only input is `--in unix:<path>`; this connects to that socket and
writes the shim's framing (`u32 LE magic, u32 LE length, u64 LE sequence`, then
the record). The plan comes from gen_plan.py, so the timing, sizes, keyframe
cadence and drop bursts are the calibrated ones.

The payload is synthetic but structurally real: a four-byte Annex-B start code,
a NAL header of the right type (0x65 IDR / 0x41 delta), and filler bytes that
never contain a start code, so the sender's single NAL walk sees exactly one
NAL of the intended type. No fixture frame is reused here; the fixture is only
used for its SPS/PPS and for the file-mode byte-identity check.

usage: replay.py --socket /tmp/au.sock --plan plan.jsonl [--lead-ms 250]
                 [--arrivals arrivals.tsv] [--speed 1.0]
"""
import json
import os
import socket
import struct
import sys
import time


HERE = os.path.dirname(os.path.abspath(__file__))
MAGIC = 0x4D334331
HEADER = struct.Struct("<IIQ")


def option(name, default):
    if name in sys.argv:
        return type(default)(sys.argv[sys.argv.index(name) + 1])
    return default


def annexb_parameter_sets():
    """SPS and PPS from the bench fixture, with four-byte start codes.

    The fixture mixes three- and four-byte start codes, so the split has to use
    the three-byte marker and then normalise. Searching for a four-byte marker
    made the first SPS swallow the whole file (which the sender then read as one
    giant AU, counting a config record as a picture and inflating the rate).
    """
    path = os.path.join(HERE, "..", "fixtures", "pathb_base.264")
    data = open(path, "rb").read()
    marks = []
    index = 0
    while index + 3 <= len(data):
        if data[index:index + 3] == b"\x00\x00\x01":
            marks.append(index + 3)
            index += 3
        else:
            index += 1
    found = {}
    for number, header in enumerate(marks):
        end = marks[number + 1] - 3 if number + 1 < len(marks) else len(data)
        kind = data[header] & 0x1F
        if kind in (7, 8) and kind not in found:
            found[kind] = b"\x00\x00\x00\x01" + data[header:end]
    if 7 not in found or 8 not in found:
        raise SystemExit("replay: fixture has no SPS/PPS")
    return found[7] + found[8]


def make_payload(kind, size, idr, config):
    if kind == "cfg":
        return config
    header = 0x65 if idr else 0x41
    filler = size - 5
    if filler < 1:
        filler = 1
    # 0x88/0x55 never form 00 00 01, so the NAL walk cannot split the AU.
    pattern = (b"\x88\x55\xaa\x44" * ((filler + 3) // 4))[:filler]
    return b"\x00\x00\x00\x01" + bytes([header]) + pattern


def main():
    socket_path = option("--socket", "")
    plan_path = option("--plan", os.path.join(HERE, "plan.jsonl"))
    arrivals_path = option("--arrivals", "")
    lead_ms = option("--lead-ms", 250.0)
    speed = option("--speed", 1.0)
    if not socket_path:
        print(__doc__)
        return 2

    records = []
    header = None
    with open(plan_path) as handle:
        for line in handle:
            item = json.loads(line)
            if item.get("kind") == "plan":
                header = item
            else:
                records.append(item)
    if not records:
        print("replay: empty plan")
        return 2

    config = annexb_parameter_sets()
    connection = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    for _ in range(200):
        try:
            connection.connect(socket_path)
            break
        except OSError:
            time.sleep(0.05)
    else:
        print("replay: cannot connect to %s" % socket_path)
        return 2

    arrivals = open(arrivals_path, "w") if arrivals_path else None
    if arrivals:
        arrivals.write("#t_ns\tkind\tbytes\tidr\tdrop\tseq\n")

    started = time.monotonic()
    base = started + lead_ms / 1000.0
    sent = 0
    dropped = 0
    for record in records:
        deadline = base + record["t"] / 1000.0 / speed
        delay = deadline - time.monotonic()
        if delay > 0.004:
            time.sleep(delay - 0.002)
        while time.monotonic() < deadline:
            pass
        now_ns = time.monotonic_ns()
        if record["drop"]:
            dropped += 1
            if arrivals:
                arrivals.write("%d\t%s\t%d\t%d\t1\t%d\n"
                               % (now_ns, record["kind"], record["bytes"],
                                  record["idr"], record["seq"]))
            continue
        payload = make_payload(record["kind"], record["bytes"], record["idr"], config)
        connection.sendall(HEADER.pack(MAGIC, len(payload), record["seq"]) + payload)
        sent += 1
        if arrivals:
            arrivals.write("%d\t%s\t%d\t%d\t0\t%d\n"
                           % (now_ns, record["kind"], record["bytes"],
                              record["idr"], record["seq"]))

    # Keep the socket open long enough for the sender to drain the schedule.
    time.sleep(float(option("--linger", 1.2)))
    connection.close()
    if arrivals:
        arrivals.close()
    elapsed = time.monotonic() - started
    eff = (sent - 0) / max(0.001, elapsed)
    summary = {
        "sent": sent,
        "dropped": dropped,
        "elapsed_s": round(elapsed, 3),
        "effective_fps": round(eff, 3),
        "plan_mean_fps": header.get("mean_fps") if header else None,
    }
    print("replay: %s" % json.dumps(summary, sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
