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
import heapq
import itertools
import json
import math
import os
import queue
import re
import socket
import sys
import threading
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

HERE = os.path.dirname(os.path.abspath(__file__))

clients = []
clients_lock = threading.Lock()
last_registry = None
# History replayed to a page that connects later. Both hold (seq, line) so the
# two can be merged back into arrival order.
seq = itertools.count()
recent_events = collections.deque(maxlen=600)
reports = collections.deque(maxlen=120)        # coverage, incident, summary
# Last event lines per push id, for the incident summary.
timelines = collections.OrderedDict()
timelines_lock = threading.Lock()


def remember_event(msg):
    push = msg.get("push")
    if not push:
        return
    with timelines_lock:
        tl = timelines.get(push)
        if tl is None:
            tl = timelines[push] = collections.deque(maxlen=40)
            while len(timelines) > 64:
                timelines.popitem(last=False)
        tl.append("%.3f %s %s" % (msg.get("t", 0) / 1000.0, msg.get("kind", ""), msg.get("text", "")))


def broadcast(line):
    global last_registry
    try:
        msg = json.loads(line)
    except ValueError:
        return
    kind = msg.get("type")
    if kind == "registry":
        last_registry = line
    elif kind in ("event", "handoff", "trust"):
        recent_events.append((next(seq), line))
        if kind == "event":
            remember_event(msg)
    elif kind in ("coverage", "incident", "summary"):
        reports.append((next(seq), line))
        if kind == "incident":
            threading.Thread(target=summarize, args=(msg,), daemon=True).start()
    with clients_lock:
        for q in list(clients):
            try:
                q.put_nowait(line)
            except queue.Full:
                pass


# ---------------------------------------------------------------- summaries

SUMMARY_SYSTEM = (
    "You write incident summaries for Baton, which live-upgrades QNX resource-manager "
    "drivers. Baton starts the new driver build as a shadow beside the live one, replays "
    "live traffic into it and compares every result, then hands the path over and watches "
    "the new build against a per-op time budget. On a problem it refuses the push or rolls "
    "back to the old build. Write 2 to 4 plain sentences for an engineer about this one "
    "incident: what diverged or failed, the evidence, and which build kept serving. Use "
    "numbers, units, versions and op names exactly as given; do not round or convert them. "
    "Say only what the data shows; do not guess at causes. No marketing words, no headings, "
    "no lists, no markdown. If the record has a replay command, end with it.")


def _num(v, nd=3):
    try:
        return "%.*f" % (nd, float(v))
    except (TypeError, ValueError):
        return str(v)


def template_summary(d):
    drv = d.get("driver") or "driver"
    frm, to = d.get("from") or "the old build", d.get("to") or "the new build"
    path = d.get("path") or "its path"
    outcome = d.get("outcome", "")
    reason = (d.get("reason") or "").strip().rstrip(".")
    out = []
    if outcome == "refused":
        out.append("Baton refused %s %s on %s." % (drv, to, path))
        if d.get("has_values") and d.get("op"):
            unit = d.get("unit") or ""
            reg = d.get("reg") or "the register"
            out.append("On %s #%s the running build wrote %s %s to %s; the new build would have written %s %s."
                       % (d["op"], d.get("seq", "?"), _num(d.get("live")), unit, reg,
                          _num(d.get("new")), unit))
        elif re.search(r"coverage|traffic|not enough|too few", reason):
            out.append("The shadow did not see enough to judge it: %s."
                       % re.sub(r"^not enough \w+:\s*", "", reason))
        elif reason:
            out.append("Reason: %s." % reason)
        out.append("The new build never touched the %s; %s kept serving." % (drv, frm))
    elif outcome == "rolled back":
        out.append("Baton rolled back %s %s on %s; %s is serving again." % (drv, to, path, frm))
        worst, budget = d.get("worst_us") or 0, d.get("budget_us") or 0
        if re.search(r"crash|died|exit|signal|killed", reason):
            out.append("The new build died and the standby took the path back. batond logged: %s." % reason)
        elif worst and budget and worst > budget:
            out.append("During the watch its slowest op took %d us against a budget of %d us."
                       % (worst, budget))
            if d.get("wait_new_us"):
                out.append("Replay shows the new build busy-waits up to %d us inside one op."
                           % d["wait_new_us"])
        elif reason:
            out.append("Reason: %s." % reason)
    else:
        out.append("The push of %s %s to %s failed: %s." % (drv, to, path, reason or "no reason given"))
        out.append("Check the timeline for which build serves %s now." % path)
    if d.get("recording") and d.get("replay"):
        out.append("Replay it with: %s." % d["replay"])
    return " ".join(out)


def claude_summary(d, timeline):
    key = os.environ.get("ANTHROPIC_API_KEY")
    model = os.environ.get("BATON_SUMMARY_MODEL", "claude-sonnet-5-5")
    content = "Incident record (JSON):\n%s\n\nTimeline for push #%s (batond events, oldest first):\n%s" % (
        json.dumps(d, indent=1), d.get("push"), "\n".join(timeline) or "(none kept)")
    body = {"model": model, "max_tokens": 300, "system": SUMMARY_SYSTEM,
            "output_config": {"effort": "low"},
            "messages": [{"role": "user", "content": content}]}
    if model.startswith("claude-sonnet-5-5"):
        body["thinking"] = {"type": "between_tools"}    # no thinking: a short summary
    req = urllib.request.Request(
        "https://api.anthropic.com/v1/messages", data=json.dumps(body).encode(), method="POST",
        headers={"x-api-key": key, "anthropic-version": "2023-06-01",
                 "content-type": "application/json"})
    with urllib.request.urlopen(req, timeout=20) as r:
        resp = json.loads(r.read())
    if resp.get("stop_reason") == "refusal":
        raise RuntimeError("model declined")
    text = " ".join(b.get("text", "") for b in resp.get("content", []) if b.get("type") == "text").strip()
    if not text:
        raise RuntimeError("empty reply (stop_reason %s)" % resp.get("stop_reason"))
    return text


def summarize(d):
    time.sleep(0.5)     # let the push's last events land first
    with timelines_lock:
        timeline = list(timelines.get(d.get("push"), []))
    by, text = "template", None
    if os.environ.get("ANTHROPIC_API_KEY"):
        try:
            text, by = claude_summary(d, timeline), "claude"
        except urllib.error.HTTPError as e:
            print("summary: Claude API returned HTTP %d; using the template" % e.code, file=sys.stderr)
        except Exception as e:  # network, timeout, bad reply
            print("summary: Claude API call failed (%s); using the template" % type(e).__name__, file=sys.stderr)
    if text is None:
        text = template_summary(d)
    broadcast(json.dumps({"src": "dashboard", "type": "summary", "id": d.get("id"),
                          "by": by, "text": text}))


# ---------------------------------------------------------------- transport

def udp_listener(port):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("0.0.0.0", port))
    while True:
        data, _ = s.recvfrom(65535)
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
                for _, ev in heapq.merge(list(recent_events), list(reports)):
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
        self.f = 0.0
        self.incidents = 0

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

    def ms(self):
        return int((time.time() - self.t0) * 1000)

    def coverage(self, push, to, lo, hi, n, need="", ok=True, why=""):
        missing = ["open", "close", "read", "devctl ENABLE", "devctl SET_LIMIT", "devctl SET_SLEW"]
        broadcast(json.dumps({"src": "batond", "type": "coverage", "push": push, "t": self.ms(),
                              "path": "/dev/motor0", "to": to, "seen": 2, "declared": 6,
                              "ops": "write %d, devctl GET_STATS 3" % n, "missing": ", ".join(missing),
                              "ranges": [{"reg": "FORCE", "kind": "w", "lo": lo, "hi": hi, "unit": "N", "n": n}],
                              "need": need, "ok": ok, "why": why}))

    def incident(self, push, frm, to, outcome, reason, **kw):
        self.incidents += 1
        i = self.incidents
        d = {"src": "batond", "type": "incident", "id": i, "push": push, "t": self.ms(),
             "path": "/dev/motor0", "driver": "motor", "from": frm, "to": to, "outcome": outcome,
             "reason": reason, "op": "", "seq": 0, "detail": "", "reg": "", "unit": "",
             "live": 0, "new": 0, "has_values": 0, "age_ms": 0, "ops": 0, "recording": 1,
             "dir": "/var/baton/incidents/%d" % i, "replay": "baton replay %d" % i,
             "wait_new_us": 0, "wait_live_us": 0, "budget_us": 500, "worst_us": 0}
        d.update(kw)
        broadcast(json.dumps(d))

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
                self.f = f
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
            self.coverage(push, "2.0.0", -4.12, 3.98, 1997)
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
            with self.lock:
                live = round(self.f, 3)
            if abs(live) < 0.5:     # pole near upright: use a command worth showing
                live = 3.5
            new = 2.0 if abs(live - 2.0) > 0.05 else -2.0
            why = "write #812: register write differs (reg 0x04: live 0x%x, new 0x%x)" % (
                int(live * 1000) & 0xffff, int(new * 1000) & 0xffff)
            self.coverage(push, "2.0.1-bad", -3.87, 4.05, 812)
            self.ev(push, "refused", "refused 2.0.1-bad: " + why)
            self.incident(push, "2.0.0", "2.0.1-bad", "refused", why, op="write", seq=812,
                          detail="force command %.3f N; FORCE: live wrote %.3f N, 2.0.1-bad wrote %.3f N" % (live, live, new),
                          reg="FORCE", unit="N", live=live, new=new, has_values=1, age_ms=34, ops=812)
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
            self.incident(push, "2.0.0", "2.0.2-slow", "rolled back",
                          "over budget: an op on /dev/motor0 took 2071 us (budget 500 us)",
                          ops=2000, worst_us=2071, wait_new_us=2000, wait_live_us=0)
            time.sleep(5)
            push += 1
            self.ev(push, "spawn", "push 2.0.0 -> /dev/motor0: started motor-2.1.0 (pid 4503)")
            self.ev(push, "shadow", "2.1.0 (abi 2) is up; replaying live traffic from 2.0.0")
            time.sleep(2)
            why = "shadow saw FORCE from -4.12 to 3.98 N, needs -30 to 30 N"
            self.coverage(push, "2.1.0", -4.12, 3.98, 1990, need="FORCE -30..30 N", ok=False, why=why)
            self.ev(push, "refused", "refused 2.1.0: not enough coverage: " + why)
            self.incident(push, "2.0.0", "2.1.0", "refused", "not enough coverage: " + why, ops=1990)
            self.ev(push, "refused", "2.0.0 never stopped serving /dev/motor0")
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
