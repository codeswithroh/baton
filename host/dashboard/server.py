#!/usr/bin/env python3
"""Baton dashboard: live view of the pendulum, the control loop and every
upgrade, fed by UDP telemetry from the QNX target. Standard library only.

    python3 host/dashboard/server.py                 # listen for a real target
    python3 host/dashboard/server.py --demo          # simulated data, UI preview

Then open http://localhost:8080.

The target sends JSON lines to UDP :7777 (batond -t, plant -t, balance -t).
"Nudge" sends a UDP command to the plant (default 127.0.0.1:7778; forward it
into QEMU with hostfwd=udp::7778-:7778).

SPDX-License-Identifier: Apache-2.0
"""
import argparse
import collections
import json
import math
import os
import queue
import socket
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))

clients = []
clients_lock = threading.Lock()
last_registry = None
recent_events = collections.deque(maxlen=600)


def broadcast(line):
    global last_registry
    try:
        msg = json.loads(line)
    except ValueError:
        return
    if msg.get("type") == "registry":
        last_registry = line
    elif msg.get("type") in ("event", "handoff", "trust"):
        recent_events.append(line)
    with clients_lock:
        for q in list(clients):
            try:
                q.put_nowait(line)
            except queue.Full:
                pass


def udp_listener(port):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("0.0.0.0", port))
    while True:
        data, _ = s.recvfrom(4096)
        for line in data.decode("utf-8", "replace").splitlines():
            if line.strip():
                broadcast(line.strip())


class Handler(BaseHTTPRequestHandler):
    plant_addr = ("127.0.0.1", 7778)
    demo = None

    def log_message(self, *args):
        pass

    def do_GET(self):
        page = {"/": "index.html", "/index.html": "index.html",
                "/site": "../site/index.html", "/site/": "../site/index.html"}.get(self.path)
        if page:
            with open(os.path.join(HERE, page), "rb") as f:
                body = f.read()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif self.path == "/events":
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-cache")
            self.end_headers()
            q = queue.Queue(maxsize=2000)
            with clients_lock:
                clients.append(q)
            try:
                hello = json.dumps({"src": "dashboard", "demo": bool(Handler.demo)})
                self.wfile.write(("data: %s\n\n" % hello).encode())
                if last_registry:
                    self.wfile.write(("data: %s\n\n" % last_registry).encode())
                for ev in list(recent_events):
                    self.wfile.write(("data: %s\n\n" % ev).encode())
                self.wfile.flush()
                while True:
                    try:
                        line = q.get(timeout=15)
                        self.wfile.write(("data: %s\n\n" % line).encode())
                    except queue.Empty:
                        self.wfile.write(b": keepalive\n\n")
                    self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError):
                pass
            finally:
                with clients_lock:
                    clients.remove(q)
        else:
            self.send_error(404)

    def do_POST(self):
        cmd = {"/nudge": b"nudge 0.6", "/reset": b"reset"}.get(self.path)
        if not cmd:
            self.send_error(404)
            return
        if Handler.demo:
            Handler.demo.command(cmd.decode())
        else:
            socket.socket(socket.AF_INET, socket.SOCK_DGRAM).sendto(cmd, Handler.plant_addr)
        self.send_response(204)
        self.end_headers()


class Demo:
    """Simulated target for previewing the UI. Not used for the real demo."""

    def __init__(self):
        self.x = self.xd = self.thd = 0.0
        self.th = 0.08
        self.cycles = 0
        self.misses = 0
        self.nudge = 0.0
        self.version = "1.0.0"
        self.lock = threading.Lock()
        self.t0 = time.time()

    def command(self, c):
        with self.lock:
            if c.startswith("nudge"):
                self.nudge += 0.6
            elif c == "reset":
                self.x = self.xd = self.thd = 0.0
                self.th = 0.05

    def step(self, f, dt):
        M, m, l, g = 1.0, 0.25, 0.5, 9.81
        st, ct = math.sin(self.th), math.cos(self.th)
        tmp = (f - 0.5 * self.xd + m * l * self.thd ** 2 * st) / (M + m)
        thdd = (g * st - ct * tmp) / (l * (4 / 3 - m * ct * ct / (M + m)))
        xdd = tmp - m * l * thdd * ct / (M + m)
        self.x += self.xd * dt
        self.xd += xdd * dt
        self.th += self.thd * dt
        self.thd += thdd * dt

    def ev(self, push, kind, text):
        broadcast(json.dumps({"src": "batond", "type": "event", "push": push, "kind": kind,
                              "t": int((time.time() - self.t0) * 1000), "text": text}))

    def handoff(self, push, what, us):
        broadcast(json.dumps({"src": "batond", "type": "handoff", "push": push, "what": what,
                              "t": int((time.time() - self.t0) * 1000), "hold_us": us,
                              "snap_us": us // 6, "state_us": us // 2, "detach_us": us // 12,
                              "rebind_us": us - us // 6 - us // 2 - us // 12, "prebound": 1}))

    def reg(self, rows):
        broadcast(json.dumps({"src": "batond", "type": "registry", "drivers": [
            {"path": p, "driver": d, "version": v, "pid": pid, "role": r} for p, d, v, pid, r in rows]}))

    def physics(self):
        k = (-31.1873, -35.0455, -189.9571, -42.9084)
        while True:
            with self.lock:
                self.thd += self.nudge
                self.nudge = 0.0
                for _ in range(20):
                    f = -(k[0] * self.x + k[1] * self.xd + k[2] * self.th + k[3] * self.thd)
                    f = max(-20.0, min(20.0, f))
                    for _ in range(4):
                        self.step(f, 0.00025)
                    self.cycles += 1
                broadcast(json.dumps({"src": "plant", "x": round(self.x, 4), "th": round(self.th, 4),
                                      "f": round(f, 3), "fallen": int(abs(self.th) > 0.6)}))
                broadcast(json.dumps({"src": "balance", "cycles": self.cycles, "misses": self.misses,
                                      "errors": 0, "force_mN": int(f * 1000)}))
            time.sleep(0.02)

    def script(self):
        imu = ("/dev/imu0", "imu", "1.0.0", 4101, "owner")
        self.reg([imu, ("/dev/motor0", "motor", "1.0.0", 4102, "owner")])
        push = 0
        while True:
            time.sleep(4)
            push += 1
            self.ev(push, "spawn", "push 1.0.0 -> /dev/motor0: started motor-2.0.0 (pid 4200)")
            self.ev(push, "shadow", "2.0.0 (abi 2) is up; replaying live traffic from 1.0.0")
            self.reg([imu, ("/dev/motor0", "motor", "1.0.0", 4102, "owner"),
                      ("/dev/motor0", "motor", "2.0.0", 4200, "incoming")])
            time.sleep(2)
            self.ev(push, "shadow", "shadow clean: 2000 ops replayed, 0 diverged; handing over")
            self.ev(push, "cutover", "cutover: 2.0.0 owns /dev/motor0; 1 connection(s) moved; clients held 41 us")
            self.handoff(push, "cutover", 41)
            self.ev(push, "cutover", "watching 2.0.0 for 5000 ms (budget 500 us per op); 1.0.0 on standby")
            self.reg([imu, ("/dev/motor0", "motor", "2.0.0", 4200, "owner"),
                      ("/dev/motor0", "motor", "1.0.0", 4102, "standby")])
            time.sleep(5)
            self.ev(push, "commit", "committed: 2.0.0 is live on /dev/motor0 (0 budget misses in 5000 ms watch)")
            self.reg([imu, ("/dev/motor0", "motor", "2.0.0", 4200, "owner"),
                      ("/dev/motor0", "motor", "1.0.0", 4102, "relay")])
            time.sleep(4)
            push += 1
            self.ev(push, "spawn", "push 2.0.0 -> /dev/motor0: started motor-2.0.1-bad (pid 4301)")
            self.ev(push, "shadow", "2.0.1-bad (abi 2) is up; replaying live traffic from 2.0.0")
            time.sleep(2.5)
            self.ev(push, "refused", "refused 2.0.1-bad: write #812: register write differs (reg 0x04: live 0x2b1c, new 0x7d0)")
            self.ev(push, "refused", "2.0.0 never stopped serving /dev/motor0")
            time.sleep(4)
            push += 1
            self.ev(push, "spawn", "push 2.0.0 -> /dev/motor0: started motor-2.0.2-slow (pid 4402)")
            self.ev(push, "shadow", "2.0.2-slow (abi 2) is up; replaying live traffic from 2.0.0")
            time.sleep(2)
            self.ev(push, "shadow", "shadow clean: 2000 ops replayed, 0 diverged; handing over")
            self.ev(push, "cutover", "cutover: 2.0.2-slow owns /dev/motor0; 1 connection(s) moved; clients held 38 us")
            self.reg([imu, ("/dev/motor0", "motor", "2.0.2-slow", 4402, "owner"),
                      ("/dev/motor0", "motor", "2.0.0", 4200, "standby")])
            time.sleep(0.3)
            with self.lock:
                self.misses += 1
            self.ev(push, "budget", "budget miss: an op on /dev/motor0 took 2071 us (budget 500 us)")
            self.ev(push, "rollback", "rolling back to 2.0.0: over budget")
            self.ev(push, "rollback", "rolled back: 2.0.0 is serving /dev/motor0 again; 2.0.2-slow retired")
            self.reg([imu, ("/dev/motor0", "motor", "2.0.0", 4200, "owner")])
            time.sleep(6)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--http", type=int, default=8080)
    ap.add_argument("--udp", type=int, default=7777)
    ap.add_argument("--plant", default="127.0.0.1:7778", help="where nudge/reset go")
    ap.add_argument("--demo", action="store_true", help="simulated data (UI preview only)")
    a = ap.parse_args()

    host, port = a.plant.rsplit(":", 1)
    Handler.plant_addr = (host, int(port))
    if a.demo:
        Handler.demo = Demo()
        threading.Thread(target=Handler.demo.physics, daemon=True).start()
        threading.Thread(target=Handler.demo.script, daemon=True).start()
    else:
        threading.Thread(target=udp_listener, args=(a.udp,), daemon=True).start()

    srv = ThreadingHTTPServer(("127.0.0.1", a.http), Handler)
    print("baton dashboard on http://localhost:%d%s" % (a.http, "  (DEMO DATA)" if a.demo else ""))
    srv.serve_forever()


if __name__ == "__main__":
    main()
