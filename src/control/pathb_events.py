#!/usr/bin/env python
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# pathb_events.py -- the shim's event socket, relayed to a file the daemon reads.
#
# Pure plumbing, no logic: bind the AF_UNIX datagram socket the shim sends
# session events to, append each datagram as one line, and never decide
# anything.  A shell cannot recvfrom(), which is why this exists; the daemon
# reads the lines with tail -c and stays a single /bin/sh process.
#
# On startup it also asks the shim "describe" from the bound socket, so the
# shim's answer (a missed session_started, e.g. across a daemon restart)
# arrives as an ordinary line.  Best effort: if the shim is not injected the
# send fails and nothing happens.
#
# py2/py3 compatible: the unit runs python 2.7, the desk runs python 3.
# THE py2 TRAP (paid for on the 2026-12-17 drive): on 2.7 socket.error is an
# IOError, NOT an OSError (they are siblings under EnvironmentError), so
# `except OSError:` around a socket call lets the error escape there while
# catching everything on py3 -- where socket.error IS an OSError alias.  The
# describe sendto then crash-looped the bridge 6051 times (1.5 MB of
# tracebacks in pathb_events.log) while /dev/shm/pathb_ask.sock was missing,
# which also meant NO event socket for the shim, so every session edge was
# lost until the socket appeared.  Every socket/file except here must name
# BOTH exception classes.
#
#   pathb_events.py [event-sock] [lines-file] [ask-sock]
#
# RAM only; a reboot erases it.
# ============================================================================
import os
import socket
import sys

DEFAULT_EVENT_SOCK = "/dev/shm/pathb_event.sock"
DEFAULT_LINES = "/dev/shm/pathb_event.lines"
DEFAULT_ASK_SOCK = "/dev/shm/pathb_ask.sock"


def main():
    event_sock = sys.argv[1] if len(sys.argv) > 1 else DEFAULT_EVENT_SOCK
    lines_path = sys.argv[2] if len(sys.argv) > 2 else DEFAULT_LINES
    ask_sock = sys.argv[3] if len(sys.argv) > 3 else DEFAULT_ASK_SOCK

    try:
        os.unlink(event_sock)
    except OSError:
        pass
    receiver = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
    receiver.bind(event_sock)
    try:
        os.chmod(event_sock, 0o777)
    except OSError:
        pass

    # ask the shim for the current session; its reply lands on this socket
    # and is relayed like any other event.  b"" works on py2 and py3 alike.
    # (OSError, socket.error): py2 needs both -- see the header note.
    try:
        receiver.sendto(b"describe", ask_sock)
    except (OSError, IOError, socket.error):
        pass

    while True:
        try:
            data = receiver.recv(256)
        except (OSError, IOError, socket.error):
            continue
        line = data.decode("utf-8", "replace").strip()
        if not line:
            continue
        try:
            out = open(lines_path, "a")
            out.write(line + "\n")
            out.close()
        except (IOError, OSError):
            continue


if __name__ == "__main__":
    main()
