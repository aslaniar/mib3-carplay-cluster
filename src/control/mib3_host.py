#!/usr/bin/env python
# SPDX-License-Identifier: GPL-3.0-or-later
"""mib3_host.py -- runtime discovery of host services and cluster transport.

Read-only.  Python 2.7 / 3 compatible (the unit runs 2.7, the desk runs 3).
Every decision is validated against the service's own response; nothing is
selected merely because it was the first process/port that answered.

Commands (machine output on stdout, one line):
  rsi-port <displaymanagement|maprenderer>      -> TCP port
  mss-pids [--name NAME]                        -> pids, one per line
  mss-port [--pid N | --name NAME]              -> UDP source port
  transport [--dmp PORT]                        -> "<group> <port>"
  dims [--dmp PORT]                             -> "<width> <height>"

Global options (also read from env):
  --proc-root DIR     MIB3_PROC_ROOT          default /proc
  --rsi-host HOST     MIB3_RSI_HOST           default 127.0.0.1
  --timeout SECONDS   MIB3_HOST_TIMEOUT       default 1.0
  --log FILE          MIB3_DISCOVERY_LOG      optional diagnostics log

Explicit failures go to stderr and exit non-zero.  Diagnostics (selected
pid/port/basis and rejected candidates) go to --log when set, else stderr.
"""
from __future__ import print_function
import json
import os
import re
import socket
import sys

EXIT_UNAVAILABLE = 2
EXIT_AMBIGUOUS = 3
EXIT_INVALID = 4

UDP_PORTS = ("udp6", "udp")
TCP_PORTS = ("tcp6", "tcp")

_LOGFILE = None
_RSI_HOST = "127.0.0.1"
_TIMEOUT = 1.0


def _log(msg, error=False):
    line = "[mib3_host] %s\n" % msg
    if _LOGFILE:
        try:
            with open(_LOGFILE, "a") as fh:
                fh.write(line)
        except (IOError, OSError):
            if error:
                sys.stderr.write(line)
            return
        if error:
            sys.stderr.write(line)
        return
    sys.stderr.write(line)


def _read(path):
    try:
        with open(path, "rb") as fh:
            return fh.read()
    except (IOError, OSError):
        return None


def _decode(raw):
    if isinstance(raw, bytes):
        return raw.decode("utf-8", "replace")
    return raw


def _cmdline(proc_root, pid):
    raw = _read(os.path.join(proc_root, str(pid), "cmdline"))
    if not raw:
        return []
    return [_decode(p) for p in raw.split(b"\0") if p]


def _proc_pids(proc_root):
    out = []
    try:
        entries = os.listdir(proc_root)
    except OSError:
        return out
    for entry in entries:
        if entry.isdigit():
            out.append(int(entry))
    out.sort()
    return out


def _matching_pids(proc_root, patterns):
    compiled = [re.compile(p) for p in patterns]
    out = []
    for pid in _proc_pids(proc_root):
        argv = _cmdline(proc_root, pid)
        if not argv:
            continue
        base = os.path.basename(argv[0].rstrip("/"))
        if any(rx.search(base) for rx in compiled):
            out.append(pid)
    return out


def _socket_inodes(proc_root, pid):
    out = set()
    fd_dir = os.path.join(proc_root, str(pid), "fd")
    try:
        names = os.listdir(fd_dir)
    except OSError:
        return out
    for name in names:
        link = None
        try:
            link = os.readlink(os.path.join(fd_dir, name))
        except OSError:
            continue
        if link and link.startswith("socket:[") and link.endswith("]"):
            try:
                out.add(int(link[8:-1]))
            except ValueError:
                pass
    return out


def _port_table(proc_root, files):
    """inode -> set(ports) from <proc_root>/net/{tcp,tcp6} or {udp,udp6}."""
    table = {}
    for name in files:
        raw = _read(os.path.join(proc_root, "net", name))
        if not raw:
            continue
        lines = _decode(raw).splitlines()
        for line in lines[1:]:
            fields = line.split()
            if len(fields) < 10:
                continue
            local, inode = fields[1], fields[9]
            if ":" not in local or not inode.isdigit():
                continue
            try:
                port = int(local.rsplit(":", 1)[1], 16)
                ino = int(inode)
            except ValueError:
                continue
            if port > 0:
                table.setdefault(ino, set()).add(port)
    return table


def _listening_tcp_ports(proc_root, pids):
    raw_tables = {}
    for name in TCP_PORTS:
        raw = _read(os.path.join(proc_root, "net", name))
        if not raw:
            continue
        lines = _decode(raw).splitlines()
        for line in lines[1:]:
            fields = line.split()
            if len(fields) < 10 or fields[3] != "0A":
                continue
            local, inode = fields[1], fields[9]
            if ":" not in local or not inode.isdigit():
                continue
            try:
                port = int(local.rsplit(":", 1)[1], 16)
                raw_tables[int(inode)] = port
            except ValueError:
                continue
    ports = set()
    for pid in pids:
        for ino in _socket_inodes(proc_root, pid):
            if ino in raw_tables:
                ports.add(raw_tables[ino])
    return sorted(ports)


def _udp_ports_for_pids(proc_root, pids):
    table = {}
    for name in UDP_PORTS:
        raw = _read(os.path.join(proc_root, "net", name))
        if not raw:
            continue
        for line in _decode(raw).splitlines()[1:]:
            fields = line.split()
            if len(fields) < 10:
                continue
            local, inode = fields[1], fields[9]
            if ":" not in local or not inode.isdigit():
                continue
            try:
                port = int(local.rsplit(":", 1)[1], 16)
                ino = int(inode)
            except ValueError:
                continue
            if port > 0:
                table.setdefault(ino, set()).add(port)
    ports = set()
    for pid in pids:
        for ino in _socket_inodes(proc_root, pid):
            ports.update(table.get(ino, ()))
    return sorted(ports)


def _decode_chunked(data):
    out = []
    pos = 0
    length = len(data)
    while pos < length:
        end = data.find(b"\r\n", pos)
        if end < 0:
            break
        line = data[pos:end].split(b";", 1)[0].strip()
        try:
            count = int(line, 16)
        except ValueError:
            break
        pos = end + 2
        if count == 0:
            break
        if pos + count > length:
            break
        out.append(data[pos:pos + count])
        pos += count
        if data[pos:pos + 2] == b"\r\n":
            pos += 2
    return b"".join(out)


def http_get(host, port, path, timeout):
    """HTTP GET with chunked-decoding; returns (status, body_bytes)."""
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.settimeout(timeout)
    try:
        sock.connect((host, int(port)))
        req = ("GET %s HTTP/1.1\r\nHost: %s:%d\r\nConnection: close\r\n"
               "User-Agent: mib3-host/1\r\n\r\n" % (path, host, int(port)))
        sock.sendall(req.encode("ascii"))
        chunks = []
        total = 0
        while total < (4 << 20):
            try:
                data = sock.recv(65536)
            except socket.timeout:
                break
            if not data:
                break
            chunks.append(data)
            total += len(data)
    finally:
        sock.close()
    raw = b"".join(chunks)
    split = raw.find(b"\r\n\r\n")
    if split < 0:
        raise ValueError("no HTTP header terminator")
    head = _decode(raw[:split]).splitlines()
    if not head:
        raise ValueError("empty HTTP response")
    parts = head[0].split()
    if len(parts) < 2 or not parts[1].isdigit():
        raise ValueError("bad HTTP status line")
    status = int(parts[1])
    headers = {}
    for line in head[1:]:
        if ":" in line:
            key, value = line.split(":", 1)
            headers[key.strip().lower()] = value.strip().lower()
    body = raw[split + 4:]
    if "chunked" in headers.get("transfer-encoding", ""):
        body = _decode_chunked(body)
    return status, body


def _get_json(host, port, path, timeout):
    status, body = http_get(host, port, path, timeout)
    if status != 200:
        raise ValueError("HTTP %d" % status)
    try:
        return json.loads(_decode(body))
    except ValueError as exc:
        raise ValueError("invalid JSON (%s)" % exc)


def _json_ok_object(obj):
    if not isinstance(obj, dict):
        return False
    status = obj.get("status")
    if isinstance(status, str) and status.lower() == "error":
        return False
    return isinstance(obj.get("data"), list)


def _valid_maprenderer(obj):
    if not _json_ok_object(obj):
        return False
    for item in obj.get("data", []):
        if not isinstance(item, dict):
            continue
        if "distancePerPixel" in item or "zoomMode" in item:
            return True
        if item.get("name") in ("kombi", "mainunit") and "uri" in item:
            return True
    return False


def _valid_displaymanagement(obj, allow_empty):
    if not _json_ok_object(obj):
        return False
    data = obj.get("data", [])
    if not data:
        return allow_empty
    for item in data:
        if not isinstance(item, dict):
            continue
        if "name" in item and ("width" in item or "renderingSurfaces" in item or "uri" in item):
            return True
    return False


_RSI_SERVICES = {
    "maprenderer": (
        ["/maprenderer/renderers"],
        [
            (["map[-_]?renderer", r"tsd\.nav\.mainapp", r"navi[-_]?engine", r"navi\.mainapp"],
             [lambda o: _valid_maprenderer(o)]),
        ],
    ),
    "displaymanagement": (
        ["/displaymanagement/displays"],
        [
            (["rsi[-_]display[-_]management", "display[-_]?management",
              "display[-_]?manager", "display[-_]?mgmt"],
             [lambda o: _valid_displaymanagement(o, True)]),
            # Some trains host the service inside mcu-interpreter; only fall
            # back to it when a non-empty displaymanagement response proves it.
            (["mcu[-_]?interpreter"],
             [lambda o: _valid_displaymanagement(o, False)]),
        ],
    ),
}


def discover_rsi_port(proc_root, service, timeout):
    paths, groups = _RSI_SERVICES[service]
    tried = []
    for patterns, validators in groups:
        pids = _matching_pids(proc_root, patterns)
        if not pids:
            continue
        ports = _listening_tcp_ports(proc_root, pids)
        if not ports:
            tried.append("pids %s hold no listening TCP port" % pids)
            continue
        for port in ports:
            for path in paths:
                try:
                    obj = _get_json(_RSI_HOST, port, path, timeout)
                except (socket.error, ValueError, OSError) as exc:
                    tried.append("pid(s) %s port %d %s: %s" %
                                 (pids, port, path, exc))
                    continue
                if any(validate(obj) for validate in validators):
                    _log("%s: pid %s port %d validated via %s" %
                         (service, "/".join(str(p) for p in pids), port, path))
                    return port
                tried.append("pid(s) %s port %d %s: unexpected response" %
                             (pids, port, path))
    detail = "; ".join(tried) if tried else "no matching process under %s" % proc_root
    _log("%s: no validated service (%s)" % (service, detail), error=True)
    return None


def _mss_pids(proc_root, name=None):
    if name:
        return _matching_pids(proc_root, ["^%s$" % re.escape(name)])
    return _matching_pids(proc_root, ["^multi[-_]screen(?:[-_]server)?$"])


def discover_mss_port(proc_root, want_pid=None, name=None):
    pids = [want_pid] if want_pid else _mss_pids(proc_root, name)
    if not pids:
        _log("mss: no multi-screen-server process under %s" % proc_root, error=True)
        return None, EXIT_UNAVAILABLE
    ports = _udp_ports_for_pids(proc_root, pids)
    if len(ports) == 1:
        _log("mss: pid %s udp port %d" % ("/".join(str(p) for p in pids), ports[0]))
        return ports[0], 0
    if not ports:
        _log("mss: pid %s owns no bound UDP socket" % "/".join(str(p) for p in pids),
             error=True)
        return None, EXIT_UNAVAILABLE
    _log("mss: ambiguous UDP ports %s on pid %s" % (ports, pids), error=True)
    return None, EXIT_AMBIGUOUS


def _displaymanagement_obj(proc_root, dmp, path, timeout):
    if not dmp:
        dmp = discover_rsi_port(proc_root, "displaymanagement", timeout)
        if not dmp:
            return None
    try:
        return _get_json(_RSI_HOST, int(dmp), path, timeout)
    except (socket.error, ValueError, OSError) as exc:
        _log("displaymanagement port %s %s: %s" % (dmp, path, exc), error=True)
        return None


def discover_transport(proc_root, dmp, timeout):
    obj = _displaymanagement_obj(proc_root, dmp,
                                 "/displaymanagement/streamParameters", timeout)
    if not isinstance(obj, dict) or not isinstance(obj.get("data"), list):
        return None, None
    chosen = None
    fallback = None
    for item in obj["data"]:
        if not isinstance(item, dict):
            continue
        if fallback is None:
            fallback = item
        if item.get("name") == "navi-kombi-streamparameters":
            chosen = item
            break
    if chosen is None:
        chosen = fallback
    if not isinstance(chosen, dict):
        return None, None
    group = chosen.get("ip")
    port = chosen.get("port")
    if not isinstance(group, str) or not group:
        return None, None
    if isinstance(port, bool) or port is None:
        return None, None
    port_text = str(port)
    if not port_text.isdigit():
        return None, None
    _log("transport: group %s port %s (name %s)" %
         (group, port_text, chosen.get("name", "?")))
    return group, int(port_text)


def discover_dims(proc_root, dmp, timeout):
    for path in ("/displaymanagement/renderingSurfaces",
                 "/displaymanagement/displays"):
        obj = _displaymanagement_obj(proc_root, dmp, path, timeout)
        if not isinstance(obj, dict) or not isinstance(obj.get("data"), list):
            continue
        for item in obj["data"]:
            if not isinstance(item, dict):
                continue
            name = item.get("name")
            if name not in ("navi-kombi-renderingsurface", "navi-kombi-display"):
                continue
            width, height = item.get("width"), item.get("height")
            if isinstance(width, bool) or isinstance(height, bool):
                continue
            try:
                width, height = int(width), int(height)
            except (TypeError, ValueError):
                continue
            if 320 <= width <= 4096 and 200 <= height <= 2160:
                _log("dims: %dx%d (%s)" % (width, height, name))
                return width, height
    _log("dims: no valid navi-kombi display dimensions", error=True)
    return None


def main(argv):
    global _LOGFILE, _RSI_HOST, _TIMEOUT
    proc_root = os.environ.get("MIB3_PROC_ROOT", "/proc")
    _RSI_HOST = os.environ.get("MIB3_RSI_HOST", "127.0.0.1")
    _LOGFILE = os.environ.get("MIB3_DISCOVERY_LOG") or None
    try:
        _TIMEOUT = float(os.environ.get("MIB3_HOST_TIMEOUT", "1.0"))
    except ValueError:
        _TIMEOUT = 1.0

    args = list(argv[1:])
    pos = []
    i = 0
    while i < len(args):
        arg = args[i]
        if arg == "--proc-root" and i + 1 < len(args):
            proc_root = args[i + 1]; i += 2
        elif arg == "--rsi-host" and i + 1 < len(args):
            _RSI_HOST = args[i + 1]; i += 2
        elif arg == "--timeout" and i + 1 < len(args):
            try:
                _TIMEOUT = float(args[i + 1])
            except ValueError:
                pass
            i += 2
        elif arg == "--log" and i + 1 < len(args):
            _LOGFILE = args[i + 1]; i += 2
        elif arg in ("--name", "--pid", "--dmp") and i + 1 < len(args):
            pos.append(arg); pos.append(args[i + 1]); i += 2
        elif arg.startswith("--"):
            sys.stderr.write("mib3_host: unknown option %s\n" % arg)
            return EXIT_INVALID
        else:
            pos.append(arg); i += 1

    if not pos:
        sys.stderr.write(__doc__)
        return EXIT_INVALID

    cmd = pos[0]
    rest = pos[1:]

    def _opt(name):
        if name in rest:
            idx = rest.index(name)
            if idx + 1 < len(rest):
                return rest[idx + 1]
        return None

    if cmd == "rsi-port":
        if not rest or rest[0] not in _RSI_SERVICES:
            sys.stderr.write("mib3_host: rsi-port needs displaymanagement|maprenderer\n")
            return EXIT_INVALID
        port = discover_rsi_port(proc_root, rest[0], _TIMEOUT)
        if port is None:
            return EXIT_UNAVAILABLE
        sys.stdout.write("%d\n" % port)
        return 0

    if cmd == "mss-pids":
        name = _opt("--name")
        for pid in _mss_pids(proc_root, name):
            sys.stdout.write("%d\n" % pid)
        return 0

    if cmd == "mss-port":
        pid_text = _opt("--pid")
        name = _opt("--name")
        want_pid = int(pid_text) if pid_text and pid_text.isdigit() else None
        port, rc = discover_mss_port(proc_root, want_pid, name)
        if rc:
            return rc
        sys.stdout.write("%d\n" % port)
        return 0

    if cmd == "transport":
        dmp = _opt("--dmp")
        group, port = discover_transport(proc_root, dmp, _TIMEOUT)
        if group is None:
            _log("transport: streamParameters unavailable", error=True)
            return EXIT_UNAVAILABLE
        sys.stdout.write("%s %d\n" % (group, port))
        return 0

    if cmd == "dims":
        dmp = _opt("--dmp")
        dims = discover_dims(proc_root, dmp, _TIMEOUT)
        if dims is None:
            return EXIT_UNAVAILABLE
        sys.stdout.write("%d %d\n" % dims)
        return 0

    sys.stderr.write("mib3_host: unknown command %s\n" % cmd)
    return EXIT_INVALID


if __name__ == "__main__":
    sys.exit(main(sys.argv))
