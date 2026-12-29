#!/usr/bin/env python
# SPDX-License-Identifier: GPL-3.0-or-later
# ============================================================================
# pathb_events.py -- the shim's event socket, relayed to a file the daemon reads.
#
# Pure plumbing, no logic: bind the AF_UNIX datagram socket the shim sends
# session events to, label it for carplay::app BEFORE sending "describe" (so
# the shim's reply never hits a startup SMACK race), append each datagram as
# one line, and never decide anything.
#
# py2/py3 compatible: the unit runs python 2.7, the desk runs python 3.
# THE py2 TRAP (paid for on the 2026-12-17 drive): on 2.7 socket.error is an
# IOError, NOT an OSError (they are siblings under EnvironmentError), so
# every socket except must name (OSError, IOError, socket.error) and every
# file except must name (IOError, OSError).
#
#   pathb_events.py [event-sock] [lines-file] [ask-sock]
#
# RAM only; a reboot erases it.
# ============================================================================
import os
import socket
import subprocess
import sys

DEFAULT_EVENT_SOCK = "/dev/shm/pathb_event.sock"
DEFAULT_LINES = "/dev/shm/pathb_event.lines"
DEFAULT_ASK_SOCK = "/dev/shm/pathb_ask.sock"


def _label_socket(path):
    """Best-effort SMACK label before sending describe (no-op on non-SMACK hosts)."""
    try:
        devnull = open(os.devnull, "wb")
        try:
            subprocess.call(["chsmack", "-a", "carplay::app", path],
                            stdout=devnull, stderr=devnull)
        finally:
            devnull.close()
    except (IOError, OSError):
        pass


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
    _label_socket(event_sock)

    # ask the shim for the current session; its reply lands on this socket
    # and is relayed like any other event.  b"" works on py2 and py3 alike.
    # (OSError, IOError, socket.error): py2 needs all three -- see header note.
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
            try:
                out.write(line + "\n")
            finally:
                out.close()
        except (IOError, OSError):
            continue


if __name__ == "__main__":
    main()
