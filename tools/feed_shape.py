#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""feed_shape.py -- feed the sender a BURSTY, HOLEY stream, the way a phone does.

The other feeders send at a uniform rate. That cannot exercise the pacing, because
a uniform source is the one case a trivial sender handles. This one reproduces the
measured shape of a real phone session:

  * frames arrive in short bursts, not evenly;
  * the long-run average is ~17 fps;
  * every so often the phone stops for a few hundred milliseconds.

It exists so a change to the sender's pacing can be measured rather than argued
about. Pair it with --stats-timing, which is the only place the sender reports WHEN
it wrote each datagram (a datagram capture carries no timestamps).

usage: feed_shape.py <file.264> <socket> [--frames N] [--fps 17]
                                      [--burst 6] [--hole-ms 300] [--hole-every 20]
"""
import socket
import struct
import sys
import time


def option(name, default):
    if name in sys.argv:
        return type(default)(sys.argv[sys.argv.index(name) + 1])
    return default


def split_records(data):
    """Same framing the shim uses: one config record, then slices-only frames."""
    nals = []
    index = 0
    while index + 3 < len(data):
        if data[index] == 0 and data[index + 1] == 0 and data[index + 2] == 1:
            end = index + 3
            while end + 3 < len(data) and not (
                data[end] == 0 and data[end + 1] == 0 and data[end + 2] == 1
            ):
                end += 1
            nals.append(data[index:end])
            index = end
        else:
            index += 1

    sps = b""
    pps = b""
    frames = []
    for nal in nals:
        kind = nal[3] & 0x1F
        if kind == 7:
            sps = nal
        elif kind == 8:
            pps = nal
        elif kind in (1, 5):
            frames.append((sps + pps, nal))
    return frames


def main():
    path = sys.argv[1]
    socket_path = sys.argv[2]
    total = option("--frames", 50)
    fps = option("--fps", 17.0)
    burst = max(1, option("--burst", 6))
    hole_ms = option("--hole-ms", 300)
    hole_every = max(1, option("--hole-every", 20))

    frames = split_records(open(path, "rb").read())
    if not frames:
        print("feed_shape: no frames in %s" % path)
        return 2

    connection = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    for _ in range(50):
        try:
            connection.connect(socket_path)
            break
        except OSError:
            time.sleep(0.1)
    else:
        print("feed_shape: cannot connect to %s" % socket_path)
        return 2

    sequence = 0

    def send(payload):
        nonlocal sequence
        sequence += 1
        connection.sendall(struct.pack("<IIQ", 0x4D334331, len(payload), sequence) + payload)

    interval = 1.0 / fps
    started = time.time()
    for index in range(total):
        header, slice_record = frames[index % len(frames)]
        if header:
            send(header)                      # parameter sets as their own record
        send(slice_record)                    # then the frame, slices only

        # A burst: several frames back to back inside a couple of milliseconds.
        position_in_burst = index % burst
        if position_in_burst + 1 < burst and index + 1 < total:
            time.sleep(0.002)
            continue

        # End of a burst: wait out the rest of the burst's time budget.
        spent = time.time() - started
        wanted = ((index + 1) / fps)
        if wanted > spent:
            time.sleep(wanted - spent)

        if (index + 1) % hole_every == 0 and index + 1 < total:
            time.sleep(hole_ms / 1000.0)      # the phone went quiet

    connection.close()
    print(
        "feed_shape: %d records (incl. config), %.1fs, fps=%.1f burst=%d hole=%dms/%d"
        % (sequence, time.time() - started, fps, burst, hole_ms, hole_every)
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
