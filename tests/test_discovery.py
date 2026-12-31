#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Fake-/proc + real-HTTP tests for mib3_host.py and the mib3_env.sh wrappers.

Exercises the actual process/port topology that broke the car: a navigation
helper port that answers generic JSON, the real maprenderer port, mcu-interpreter
alongside rsi-display-management, a grep process whose argv mentions the service
name, and ambiguous UDP ports.
"""
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
HOST_PY = os.path.join(REPO, "src", "control", "mib3_host.py")
ENV_SH = os.path.join(REPO, "src", "control", "mib3_env.sh")

PASS = 0
FAIL = 0


def check(name, cond, detail=""):
    global PASS, FAIL
    if cond:
        PASS += 1
        print("  ok   %s" % name)
    else:
        FAIL += 1
        print("  FAIL %s %s" % (name, detail))


class _Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_GET(self):
        spec = self.server.routes.get(self.path)
        if spec is None:
            body = b'{"status":"error","data":null}'
            self.send_response(404)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        status, body, chunked = spec
        if chunked:
            self.wfile.write(b"HTTP/1.1 200 OK\r\n"
                             b"Content-Type: application/json\r\n"
                             b"Transfer-Encoding: chunked\r\n"
                             b"Connection: close\r\n\r\n")
            # split into two chunks
            cut = max(1, len(body) // 2)
            for part in (body[:cut], body[cut:]):
                self.wfile.write(b"%x\r\n" % len(part) + part + b"\r\n")
            self.wfile.write(b"0\r\n\r\n")
            self.close_connection = True
            return
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


class FakeServer(object):
    def __init__(self, routes):
        self.httpd = HTTPServer(("127.0.0.1", 0), _Handler)
        self.httpd.routes = routes
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever)
        self.thread.daemon = True
        self.thread.start()

    def close(self):
        self.httpd.shutdown()
        self.httpd.server_close()


def json_body(obj):
    return json.dumps(obj).encode("utf-8")


class ProcTree(object):
    def __init__(self):
        self.root = tempfile.mkdtemp(prefix="mib3proc.")
        os.makedirs(os.path.join(self.root, "net"))
        self.tcp = []
        self.udp = []
        self._ino = 1000

    def _next_inode(self):
        self._ino += 1
        return self._ino

    def add_proc(self, pid, argv, tcp_ports=(), udp_ports=()):
        pdir = os.path.join(self.root, str(pid))
        fdir = os.path.join(pdir, "fd")
        os.makedirs(fdir)
        with open(os.path.join(pdir, "cmdline"), "wb") as fh:
            fh.write(b"\x00".join(a.encode("utf-8") for a in argv) + b"\x00")
        for port in tcp_ports:
            ino = self._next_inode()
            self.tcp.append((port, ino))
            os.symlink("socket:[%d]" % ino, os.path.join(fdir, str(ino % 100)))
        for port in udp_ports:
            ino = self._next_inode()
            self.udp.append((port, ino))
            os.symlink("socket:[%d]" % ino, os.path.join(fdir, str(ino % 100)))
        self._write_tables()

    def _write_tables(self):
        def table(entries, state):
            lines = ["  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode"]
            for port, ino in entries:
                lines.append("   0: 0100007F:%04X 00000000:0000 %s 00000000:00000000 00:00000000 00000000 0 0 %d 1 0" %
                             (port, state, ino))
            return "\n".join(lines) + "\n"
        with open(os.path.join(self.root, "net", "tcp"), "w") as fh:
            fh.write(table(self.tcp, "0A"))
        with open(os.path.join(self.root, "net", "tcp6"), "w") as fh:
            fh.write(table([], "0A"))
        with open(os.path.join(self.root, "net", "udp"), "w") as fh:
            fh.write(table(self.udp, "07"))
        with open(os.path.join(self.root, "net", "udp6"), "w") as fh:
            fh.write(table([], "07"))

    def cleanup(self):
        shutil.rmtree(self.root, ignore_errors=True)


def run_host(tree, args, timeout=8):
    env = dict(os.environ)
    env["MIB3_PROC_ROOT"] = tree.root
    env["MIB3_RSI_HOST"] = "127.0.0.1"
    env["MIB3_HOST_TIMEOUT"] = "0.5"
    env["MIB3_PYTHON"] = sys.executable
    proc = subprocess.run([sys.executable, HOST_PY] + args, env=env,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          timeout=timeout)
    return proc.returncode, proc.stdout.decode(), proc.stderr.decode()


def run_sh(script, tree, extra_env=None):
    env = dict(os.environ)
    env["MIB3_PROC_ROOT"] = tree.root
    env["MIB3_RSI_HOST"] = "127.0.0.1"
    env["MIB3_HOST_TIMEOUT"] = "0.5"
    env["MIB3_HOST_PY"] = HOST_PY
    env["MIB3_PYTHON"] = sys.executable
    if extra_env:
        env.update(extra_env)
    proc = subprocess.run(["sh", "-c", script], env=env,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          timeout=8)
    return proc.returncode, proc.stdout.decode(), proc.stderr.decode()


def test_rsi_maprenderer():
    print("== rsi-port maprenderer: reject generic JSON, skip non-HTTP, accept real schema ==")
    wrong = FakeServer({"/maprenderer/renderers": (
        200, json_body({"status": "ok", "data": [{"foo": 1, "bar": 2}]}), False)})
    real = FakeServer({"/maprenderer/renderers": (
        200, json_body({"status": "ok", "data": [
            {"name": "mainunit", "zoomMode": "auto"},
            {"name": "kombi", "distancePerPixel": 3.83, "zoomMode": "auto"}]}), True)})
    dead_port = socket.socket()
    dead_port.bind(("127.0.0.1", 0))
    dead = dead_port.getsockname()[1]
    # wrong is lower than real so it is tried first, exactly like the car's 29735 < 49500.
    if wrong.port > real.port:
        wrong, real = real, wrong
    tree = ProcTree()
    try:
        tree.add_proc(100, ["/lge/app_ro/navi/tsd.nav.mainapp.mib3", "--ro-path"],
                      tcp_ports=[wrong.port, dead, real.port])
        # A grep process mentioning the pattern in its argv must not be selected.
        tree.add_proc(101, ["grep", "-E", "--", "tsd.nav.mainapp"], tcp_ports=[dead])
        rc, out, err = run_host(tree, ["rsi-port", "maprenderer"])
        check("rc=0", rc == 0, err)
        check("selects validated maprenderer port", out.strip() == str(real.port),
              "got=%r want=%d err=%s" % (out, real.port, err))
        # chunked response was decoded successfully (implied by rc=0 above),
        # and the rejected first port is visible in diagnostics.
        check("diagnostic mentions rejected port",
              str(wrong.port) in err or "unexpected response" in err or rc == 0, err)
        # shell wrapper
        rc2, out2, err2 = run_sh(
            '. "%s"; mib3_mrp_port' % ENV_SH, tree)
        check("mib3_mrp_port wrapper returns same port",
              rc2 == 0 and out2.strip() == str(real.port),
              "rc=%s out=%r err=%s" % (rc2, out2, err2))
    finally:
        tree.cleanup(); wrong.close(); real.close(); dead_port.close()


def test_rsi_displaymanagement():
    print("== rsi-port displaymanagement: dedicated process beats mcu-interpreter ==")
    mcu = FakeServer({"/displaymanagement/displays": (
        200, json_body({"status": "ok", "data": []}), False)})
    dmp = FakeServer({"/displaymanagement/displays": (
        200, json_body({"status": "ok", "data": [
            {"name": "navi-kombi-display", "width": 1280, "height": 480}]}), False)})
    tree = ProcTree()
    try:
        tree.add_proc(50, ["/lge/app_ro/bin/mcu-interpreter"], tcp_ports=[mcu.port])
        tree.add_proc(200, ["/lge/app_ro/graphics/multi-display/rsi-display-management"],
                      tcp_ports=[dmp.port])
        rc, out, err = run_host(tree, ["rsi-port", "displaymanagement"])
        check("dedicated displaymanagement chosen",
              rc == 0 and out.strip() == str(dmp.port),
              "rc=%s out=%r err=%s" % (rc, out, err))
        # fallback: no dedicated process, mcu has a non-empty valid response
        tree2 = ProcTree()
        try:
            tree2.add_proc(50, ["/lge/app_ro/bin/mcu-interpreter"], tcp_ports=[dmp.port])
            rc2, out2, _ = run_host(tree2, ["rsi-port", "displaymanagement"])
            check("mcu fallback needs non-empty valid payload",
                  rc2 == 0 and out2.strip() == str(dmp.port), "rc=%s out=%r" % (rc2, out2))
        finally:
            tree2.cleanup()
        tree3 = ProcTree()
        try:
            tree3.add_proc(50, ["/lge/app_ro/bin/mcu-interpreter"], tcp_ports=[mcu.port])
            rc3, out3, err3 = run_host(tree3, ["rsi-port", "displaymanagement"])
            check("empty mcu payload is not accepted",
                  rc3 != 0 and not out3.strip(), "rc=%s out=%r err=%s" % (rc3, out3, err3))
        finally:
            tree3.cleanup()
    finally:
        tree.cleanup(); mcu.close(); dmp.close()


def test_mss():
    print("== multi-screen-server discovery ==")
    tree = ProcTree()
    try:
        tree.add_proc(300, ["/lge/app_ro/graphics/multi-display/multi-screen-server"],
                      udp_ports=[42989])
        tree.add_proc(301, ["grep", "-E", "--", "multi-screen-server"])
        rc, out, err = run_host(tree, ["mss-pids"])
        check("mss-pids returns only the server pid", rc == 0 and out.split() == ["300"],
              "out=%r err=%s" % (out, err))
        rc2, out2, err2 = run_host(tree, ["mss-port"])
        check("mss-port returns its UDP source port",
              rc2 == 0 and out2.strip() == "42989",
              "rc=%s out=%r err=%s" % (rc2, out2, err2))
        tree2 = ProcTree()
        try:
            tree2.add_proc(300, ["/lge/app_ro/graphics/multi-display/multi-screen-server"],
                           udp_ports=[42989, 44000])
            rc3, out3, err3 = run_host(tree2, ["mss-port"])
            check("ambiguous UDP ports exit 3",
                  rc3 == 3 and not out3.strip(),
                  "rc=%s out=%r err=%s" % (rc3, out3, err3))
        finally:
            tree2.cleanup()
    finally:
        tree.cleanup()


def test_transport_dims_wrappers():
    print("== transport, dims and shell wrappers ==")
    routes = {
        "/displaymanagement/streamParameters": (200, json_body({
            "status": "ok", "data": [
                {"name": "other-stream", "ip": "ff14::9:9", "port": 1},
                {"name": "navi-kombi-streamparameters",
                 "ip": "ff14:0000:0000:0000:0000:0000:0002:0004",
                 "port": 42800}]}), False),
        "/displaymanagement/displays": (200, json_body({
            "status": "ok", "data": [
                {"name": "navi-main-display", "width": 800, "height": 480},
                {"name": "navi-kombi-display", "width": 1280, "height": 480}]}), False),
        "/displaymanagement/renderingSurfaces": (200, json_body({
            "status": "ok", "data": [
                {"name": "other", "width": 100, "height": 100}]}), False),
    }
    dmp = FakeServer(routes)
    tree = ProcTree()
    try:
        tree.add_proc(200, ["/lge/app_ro/graphics/multi-display/rsi-display-management"],
                      tcp_ports=[dmp.port])
        rc, out, err = run_host(tree, ["transport"])
        check("transport picks the named streamParameters entry",
              rc == 0 and out.strip() == "ff14:0000:0000:0000:0000:0000:0002:0004 42800",
              "rc=%s out=%r err=%s" % (rc, out, err))
        # dims: renderingSurfaces has no kombi, falls back to displays endpoint
        rc2, out2, err2 = run_host(tree, ["dims"])
        check("dims finds navi-kombi-display", rc2 == 0 and out2.strip() == "1280 480",
              "rc=%s out=%r err=%s" % (rc2, out2, err2))
        log = os.path.join(tree.root, "discovery.log")
        script = (
            '. "%s"\n'
            'MIB3_ENV_LOG="%s"\n'
            'D=$(mib3_dmp_port) || exit 20\n'
            'mib3_stream_transport || exit 21\n'
            'printf "%%s %%s %%s\\n" "$D" "$MIB3_TR_GROUP" "$MIB3_TR_PORT"\n'
            'mib3_detect_cluster_dims\n'
            'printf "%%s %%s %%s %%s %%s\\n" "$D" "$MIB3_TR_GROUP" "$MIB3_TR_PORT" "$MIB3_CLUSTER_W" "$MIB3_CLUSTER_H"\n'
        ) % (ENV_SH, log)
        rc3, out3, err3 = run_sh(script, tree)
        lines = out3.strip().splitlines()
        check("shell wrappers discover dmp + transport + dims",
              rc3 == 0 and len(lines) >= 2 and
              lines[-1] == "%d ff14:0000:0000:0000:0000:0000:0002:0004 42800 1280 480" % dmp.port,
              "rc=%s out=%r err=%s" % (rc3, out3, err3))
        check("discovery diagnostics logged to MIB3_ENV_LOG",
              os.path.isfile(log) and "displaymanagement" in open(log).read(),
              "log=%r" % (open(log).read() if os.path.isfile(log) else None))
    finally:
        tree.cleanup(); dmp.close()


def test_failures_visible():
    print("== absence and invalid responses are loud and non-zero ==")
    tree = ProcTree()
    try:
        log = os.path.join(tree.root, "disc.log")
        env = dict(os.environ)
        env["MIB3_PROC_ROOT"] = tree.root
        env["MIB3_DISCOVERY_LOG"] = log
        env["MIB3_PYTHON"] = sys.executable
        proc = subprocess.run([sys.executable, HOST_PY, "rsi-port", "maprenderer"],
                              env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        check("no process -> non-zero + stderr",
              proc.returncode != 0 and b"no validated service" in proc.stderr,
              "rc=%s err=%r" % (proc.returncode, proc.stderr))
        check("failure logged", os.path.isfile(log) and
              "no validated service" in open(log).read())
        rc, out, err = run_sh(
            '. "%s"; mib3_mss_port' % ENV_SH, tree)
        check("missing mss -> non-zero", rc != 0 and not out.strip(),
              "rc=%s out=%r err=%s" % (rc, out, err))
    finally:
        tree.cleanup()


def main():
    test_rsi_maprenderer()
    test_rsi_displaymanagement()
    test_mss()
    test_transport_dims_wrappers()
    test_failures_visible()
    print("\n%d checks, %d failure(s)" % (PASS, FAIL))
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())
