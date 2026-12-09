#!/usr/bin/env python3
"""Baton dashboard: live view of the pendulum, the control loop and every
upgrade, fed by UDP telemetry from the QNX target. Standard library only.

    python3 host/dashboard/server.py                 # listen for a real target
    python3 host/dashboard/server.py --demo          # simulated data, UI preview
    python3 host/dashboard/server.py --run "scripts/vm.sh ssh 'cd /data/baton; sh ./scenario.sh {}'"
                                                     # scenario buttons drive the target

Then open http://localhost:8080.

The target sends JSON lines to UDP :7777 (batond -t, plant -t, balance -t).
"Nudge" sends a UDP command to the plant (default 127.0.0.1:7778; forward it
into QEMU with hostfwd=udp::7778-:7778): "nudge 0.6" for pole 0, "nudge1 0.6"
for pole 1 (POST /nudge?pole=1), "reset" for both.

Scenario buttons POST /run/<name>; the name must be one of SCENARIOS and the
command is the --run template with {} replaced. One runs at a time (409 while
busy); its output streams to the page as {"src":"dashboard","type":"run",...}.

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
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.parse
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


# Pole angles as they arrive, per pole, so an incident gets the angle at the
# moment it happened even if no page was open then.
pole_hist = collections.defaultdict(lambda: collections.deque(maxlen=4000))
pole_lock = threading.Lock()


def angle_at(path, age_ms):
    """(degrees, note) for the pole driven by path, age_ms before now."""
    m = re.search(r"(\d+)$", path or "")
    pole = int(m.group(1)) if m else 0
    t = time.monotonic() - (age_ms or 0) / 1000.0
    with pole_lock:
        hist = list(pole_hist.get(pole, ()))
    if not hist:
        return None, "no plant data"
    best = min(hist, key=lambda s: abs(s[0] - t))
    if abs(best[0] - t) > 0.1:
        return None, "no sample near that moment"
    note = ("%d ms before save" % age_ms if age_ms else "at save time") + \
        " · ±%d ms" % max(1, round(abs(best[0] - t) * 1000))
    return math.degrees(best[1]), note


def broadcast(line):
    global last_registry
    try:
        msg = json.loads(line)
    except ValueError:
        return
    kind = msg.get("type")
    if msg.get("src") == "plant" and kind is None and "th" in msg:
        with pole_lock:
            pole_hist[int(msg.get("pole", 0))].append((time.monotonic(), float(msg["th"])))
    if kind == "incident" and "ang_deg" not in msg:
        ang, note = angle_at(msg.get("path"), msg.get("age_ms"))
        msg["ang_deg"] = None if ang is None else round(ang, 3)
        msg["ang_note"] = note
        line = json.dumps(msg)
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


# ---------------------------------------------------------------- scenarios

# The scenario buttons. Only these names can run. The argument given to the
# --run template is built here, never taken from a request.
SCENARIOS = collections.OrderedDict([
    ("good", "good"), ("bad", "bad"), ("slow", "slow"), ("crash", "crash"),
    ("rollout", "rollout"), ("rollout-bad", "rollout-bad"), ("coverage", "coverage"),
    ("replay", "replay"), ("soak", "soak 10"),
])
RUN_HINT = ("Start the dashboard with --run TEMPLATE to drive the target, e.g. "
            "--run \"scripts/vm.sh ssh 'cd /data/baton; sh ./scenario.sh {}'\"")


def run_line(name, line):
    broadcast(json.dumps({"src": "dashboard", "type": "run", "name": name, "line": line[:2000]}))


def run_done(name, rc):
    broadcast(json.dumps({"src": "dashboard", "type": "run", "name": name, "done": True, "rc": rc}))


class Runner:
    """Runs one scenario at a time on the target through the --run template."""
    template = None
    cwd = None
    lock = threading.Lock()
    name = None

    @classmethod
    def state(cls):
        demo = Handler.demo
        if demo:
            return {"enabled": True, "demo": True, "running": demo.current or demo.pending,
                    "scenarios": list(SCENARIOS)}
        return {"enabled": bool(cls.template), "demo": False, "running": cls.name,
                "scenarios": list(SCENARIOS), "hint": "" if cls.template else RUN_HINT}

    @classmethod
    def start(cls, name):
        """An HTTP status: 202 started, 409 one is running, 403 not enabled."""
        if not cls.template:
            return 403
        with cls.lock:
            if cls.name:
                return 409
            cls.name = name
        # The template comes from our own command line and the argument from
        # SCENARIOS, so nothing from the request reaches the shell.
        cmd = cls.template.replace("{}", SCENARIOS[name])
        threading.Thread(target=cls._run, args=(name, cmd), daemon=True).start()
        return 202

    @classmethod
    def _run(cls, name, cmd):
        rc = -1
        try:
            run_line(name, "$ " + cmd)
            p = subprocess.Popen(cmd, shell=True, cwd=cls.cwd, stdin=subprocess.DEVNULL,
                                 stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            for raw in p.stdout:
                run_line(name, raw.decode("utf-8", "replace").rstrip("\r\n"))
            rc = p.wait()
        except OSError as e:
            run_line(name, "could not start: %s" % e)
        finally:
            with cls.lock:
                cls.name = None
            run_done(name, rc)


# ---------------------------------------------------------------- http

class Handler(BaseHTTPRequestHandler):
    plant_addr = ("127.0.0.1", 7778)
    demo = None

    def log_message(self, *args):
        pass

    def reply_json(self, code, obj):
        body = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Cache-Control", "no-cache")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def same_origin(self):
        # A browser sends Origin on a cross-site POST; refuse those so another
        # page cannot press our buttons. curl sends none.
        origin = self.headers.get("Origin")
        return not origin or origin == "http://" + (self.headers.get("Host") or "")

    def do_GET(self):
        path = urllib.parse.urlsplit(self.path).path
        page = {"/": "index.html", "/index.html": "index.html",
                "/site": "../site/index.html", "/site/": "../site/index.html"}.get(path)
        if page:
            with open(os.path.join(HERE, page), "rb") as f:
                body = f.read()
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        elif path == "/run":
            self.reply_json(200, Runner.state())
        elif path == "/events":
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-cache")
            self.end_headers()
            q = queue.Queue(maxsize=2000)
            with clients_lock:
                clients.append(q)
            try:
                hello = json.dumps({"src": "dashboard", "demo": bool(Handler.demo),
                                    "run": Runner.state()})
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
        if not self.same_origin():
            self.send_error(403, "cross-origin request refused")
            return
        u = urllib.parse.urlsplit(self.path)
        if u.path.startswith("/run/"):
            name = u.path[len("/run/"):]
            if name not in SCENARIOS:
                self.send_error(404, "unknown scenario")
                return
            code = Handler.demo.request(name) if Handler.demo else Runner.start(name)
            st = Runner.state()
            if code == 403:
                st["error"] = RUN_HINT
            elif code == 409:
                st["error"] = "%s is still running" % (st.get("running") or "a scenario")
            self.reply_json(code, st)
            return
        if u.path == "/nudge":
            pole = urllib.parse.parse_qs(u.query).get("pole", ["0"])[0]
            cmd = {"0": "nudge 0.6", "1": "nudge1 0.6"}.get(pole)
            if not cmd:
                self.send_error(400, "pole must be 0 or 1")
                return
        elif u.path == "/reset":
            cmd = "reset"
        else:
            self.send_error(404)
            return
        if Handler.demo:
            Handler.demo.command(cmd)
        else:
            socket.socket(socket.AF_INET, socket.SOCK_DGRAM).sendto(cmd.encode(), Handler.plant_addr)
        self.send_response(204)
        self.end_headers()


# ---------------------------------------------------------------- demo

class Pole:
    """One simulated cart-pole and its balance loop."""
    K = (-31.1873, -35.0455, -189.9571, -42.9084)

    def __init__(self, th, limit):
        self.th0, self.limit = th, limit
        self.cycles = self.misses = 0
        self.reset()

    def reset(self):
        self.x = self.xd = self.thd = 0.0
        self.th = self.th0
        self.f = self.kick = 0.0
        self.lo = self.hi = 0.0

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

    def tick(self):
        """20 control cycles of 1 ms; returns the last force."""
        self.thd += self.kick
        self.kick = 0.0
        k = self.K
        f = 0.0
        for _ in range(20):
            f = -(k[0] * self.x + k[1] * self.xd + k[2] * self.th + k[3] * self.thd)
            f = max(-self.limit, min(self.limit, f))
            for _ in range(4):
                self.step(f, 0.00025)
            self.cycles += 1
        self.f = f
        self.lo, self.hi = min(self.lo, f), max(self.hi, f)
        return f


class Demo:
    """Simulated target for previewing the UI and rehearsing the video.
    Plays the story on its own until a scenario button is pressed; from then
    on it only plays what is asked for."""

    AUTO = ("rollout", "bad", "slow", "coverage", "rollout-bad", "crash")
    MOTORS = ("/dev/motor0", "/dev/motor1")

    def __init__(self):
        self.lock = threading.Lock()            # physics
        self.poles = [Pole(0.08, 20.0), Pole(-0.06, 12.0)]
        self.t0 = time.time()
        self.incidents = 0
        self.npush = 0
        self.nextpid = 4200
        self.last_divergence = None
        # path -> (driver, version, pid) of the owner; plus other builds per path
        self.drv = collections.OrderedDict([
            ("/dev/imu0", ("imu", "1.0.0", 4101)), ("/dev/motor0", ("motor", "1.0.0", 4102)),
            ("/dev/imu1", ("imu", "1.0.0", 4103)), ("/dev/motor1", ("motor", "1.0.0", 4104))])
        self.extra = {}
        # scenario runner
        self.rlock = threading.Lock()
        self.wake = threading.Event()
        self.manual = False
        self.pending = None
        self.current = None
        self.current_manual = False

    # -- commands from the page
    def command(self, c):
        with self.lock:
            if c.startswith("nudge1"):
                self.poles[1].kick += 0.6
            elif c.startswith("nudge"):
                self.poles[0].kick += 0.6
            elif c == "reset":
                for p in self.poles:
                    p.reset()

    def request(self, name):
        with self.rlock:
            if (self.current and self.current_manual) or self.pending:
                return 409
            self.manual = True
            self.pending = name
        self.wake.set()
        return 202

    # -- telemetry
    def ms(self):
        return int((time.time() - self.t0) * 1000)

    def ev(self, push, kind, text):
        broadcast(json.dumps({"src": "batond", "type": "event", "push": push, "kind": kind,
                              "t": self.ms(), "text": text}))

    def note(self, text):
        self.ev(0, "rollout", text)

    def handoff(self, push, what, us):
        broadcast(json.dumps({"src": "batond", "type": "handoff", "push": push, "what": what,
                              "t": self.ms(), "hold_us": us,
                              "snap_us": us // 6, "state_us": us // 2, "detach_us": us // 12,
                              "rebind_us": us - us // 6 - us // 2 - us // 12, "prebound": 1}))

    def coverage(self, push, path, to, lo, hi, n, need="", ok=True, why=""):
        missing = ["open", "close", "read", "devctl ENABLE", "devctl SET_LIMIT", "devctl SET_SLEW"]
        broadcast(json.dumps({"src": "batond", "type": "coverage", "push": push, "t": self.ms(),
                              "path": path, "to": to, "seen": 2, "declared": 6,
                              "ops": "write %d, devctl GET_STATS 3" % n, "missing": ", ".join(missing),
                              "ranges": [{"reg": "FORCE", "kind": "w", "lo": round(lo, 2),
                                          "hi": round(hi, 2), "unit": "N", "n": n}],
                              "need": need, "ok": ok, "why": why}))

    def incident(self, push, path, frm, to, outcome, reason, **kw):
        self.incidents += 1
        i = self.incidents
        d = {"src": "batond", "type": "incident", "id": i, "push": push, "t": self.ms(),
             "path": path, "driver": "motor", "from": frm, "to": to, "outcome": outcome,
             "reason": reason, "op": "", "seq": 0, "detail": "", "reg": "", "unit": "",
             "live": 0, "new": 0, "has_values": 0, "age_ms": 0, "ops": 0, "recording": 1,
             "dir": "/var/baton/incidents/%d" % i, "replay": "baton replay %d" % i,
             "wait_new_us": 0, "wait_live_us": 0, "budget_us": 500, "worst_us": 0}
        d.update(kw)
        broadcast(json.dumps(d))
        return i

    def publish(self):
        rows = []
        for path, (drv, ver, pid) in self.drv.items():
            rows.append({"path": path, "driver": drv, "version": ver, "pid": pid, "role": "owner"})
            for ver2, pid2, role in self.extra.get(path, ()):
                rows.append({"path": path, "driver": drv, "version": ver2, "pid": pid2, "role": role})
        broadcast(json.dumps({"src": "batond", "type": "registry", "drivers": rows}))

    def physics(self):
        while True:
            with self.lock:
                for i, p in enumerate(self.poles):
                    f = p.tick()
                    broadcast(json.dumps({"src": "plant", "pole": i, "x": round(p.x, 4),
                                          "th": round(p.th, 4), "f": round(f, 3),
                                          "fallen": int(abs(p.th) > 0.6)}))
                    broadcast(json.dumps({"src": "balance", "id": i, "cycles": p.cycles,
                                          "misses": p.misses, "errors": 0, "imu_err": 0,
                                          "motor_err": 0, "errno": 0, "force_mN": int(f * 1000)}))
            time.sleep(0.02)

    # -- one push, the way batond reports it
    def push(self, path, to, mode="good", watch_ms=5000, shadow_s=2.0):
        """mode: good | bad | slow | crash | coverage | limit. Returns the outcome."""
        self.npush += 1
        p = self.npush
        pole = self.poles[int(path[-1])]
        drv, frm, opid = self.drv[path]
        npid = self.nextpid = self.nextpid + 1
        budget = 5000 if mode == "crash" else 500
        with self.lock:
            pole.lo = pole.hi = pole.f
        self.ev(p, "spawn", "push %s -> %s: started %s-%s (pid %d)" % (frm, path, drv, to, npid))
        self.extra[path] = [(to, npid, "incoming")]
        if mode != "crash":                     # crash runs with --no-shadow
            self.ev(p, "shadow", "%s (abi 2) is up; replaying live traffic from %s" % (to, frm))
            self.publish()
            if mode == "limit":                 # make the 12 N clamp visible
                with self.lock:
                    pole.kick += 0.9
            time.sleep(shadow_s)
            with self.lock:
                live, lo, hi = round(pole.f, 3), pole.lo, pole.hi
            if mode in ("bad", "limit"):
                if mode == "bad":
                    if abs(live) < 0.5:         # pole near upright: use a command worth showing
                        live = 3.5
                    new, seq = (2.0 if abs(live - 2.0) > 0.05 else -2.0), 812
                    why = "write #812: register write differs (reg 0x04: live 0x%x, new 0x%x)" % (
                        int(live * 1000) & 0xffff, int(new * 1000) & 0xffff)
                    detail = "force command %.3f N; FORCE: live wrote %.3f N, %s wrote %.3f N" % (
                        live, live, to, new)
                else:
                    live, new, seq = pole.limit, 14.3, 437
                    why = "write #%d: FORCE: live wrote %g N, %s wrote %g N" % (seq, live, to, new)
                    detail = "force command 14.300 N; limit %g N (DCMD_MOTOR_SET_LIMIT); FORCE: live wrote %.3f N, %s wrote %.3f N" % (
                        pole.limit, live, to, new)
                self.coverage(p, path, to, lo, hi, seq)
                self.ev(p, "refused", "refused %s: %s" % (to, why))
                self.extra[path] = []
                self.publish()
                i = self.incident(p, path, frm, to, "refused", why, op="write", seq=seq, detail=detail,
                                  reg="FORCE", unit="N", live=live, new=new, has_values=1,
                                  age_ms=34, ops=seq)
                self.last_divergence = (i, to, seq)
                self.ev(p, "refused", "%s never stopped serving %s" % (frm, path))
                return "refused"
            if mode == "coverage":
                why = "shadow saw FORCE from %.2f to %.2f N, needs -25 to 25 N" % (lo, hi)
                self.coverage(p, path, to, lo, hi, 300, need="FORCE -25..25 N", ok=False, why=why)
                self.ev(p, "refused", "refused %s: not enough coverage: %s" % (to, why))
                self.extra[path] = []
                self.publish()
                self.incident(p, path, frm, to, "refused", "not enough coverage: " + why, ops=300)
                self.ev(p, "refused", "%s never stopped serving %s" % (frm, path))
                return "refused"
            self.coverage(p, path, to, lo, hi, 1997)
            self.ev(p, "quiet", "quiet: FORCE has stayed within +-1 N for 1418 ms")
            self.ev(p, "shadow", "shadow clean: 2000 ops replayed, 0 diverged; handing over")
        else:
            self.publish()
            time.sleep(1.0)
        held = 36 + (p * 7) % 13
        self.ev(p, "cutover", "cutover: %s owns %s; 1 connection(s) moved; clients held %d us" % (to, path, held))
        self.handoff(p, "cutover", held)
        self.ev(p, "cutover", "watching %s for %d ms (budget %d us per op); %s on standby"
                % (to, watch_ms, budget, frm))
        self.drv[path] = (drv, to, npid)
        self.extra[path] = [(frm, opid, "standby")]
        self.publish()
        if mode == "slow":
            time.sleep(0.3)
            with self.lock:
                pole.misses += 1
            self.ev(p, "budget", "budget miss: an op on %s took 2071 us (budget 500 us)" % path)
            self.ev(p, "rollback", "rolling back to %s: over budget" % frm)
            self.ev(p, "rollback", "rolled back: %s is serving %s again; %s retired" % (frm, path, to))
            self.drv[path] = (drv, frm, opid)
            self.extra[path] = []
            self.publish()
            self.incident(p, path, frm, to, "rolled back",
                          "over budget: an op on %s took 2071 us (budget 500 us)" % path,
                          ops=2000, worst_us=2071, wait_new_us=2000, wait_live_us=0)
            return "rolled back"
        if mode == "crash":
            time.sleep(1.5)
            why = "%s killed by signal 11 during the watch window" % to
            self.ev(p, "rollback", why)
            self.ev(p, "rollback", "rolled back: %s resumed %s from its cutover state" % (frm, path))
            self.drv[path] = (drv, frm, opid)
            self.extra[path] = []
            self.publish()
            self.incident(p, path, frm, to, "rolled back", why, recording=0, replay="",
                          budget_us=5000)
            return "rolled back"
        time.sleep(watch_ms / 1000.0)
        self.ev(p, "commit", "committed: %s is live on %s (0 budget misses in %d ms watch)" % (to, path, watch_ms))
        self.extra[path] = [(frm, opid, "relay")]
        self.publish()
        return "committed"

    # -- scenarios, by name
    def s_good(self):
        cur = self.drv["/dev/motor0"][1]
        self.push("/dev/motor0", "2.0.0" if cur != "2.0.0" else "1.0.0")

    def s_bad(self):
        self.push("/dev/motor0", "2.0.1-bad", "bad")

    def s_slow(self):
        self.push("/dev/motor0", "2.0.2-slow", "slow")

    def s_crash(self):
        self.push("/dev/motor0", "2.0.3-crash", "crash", watch_ms=15000)

    def s_coverage(self):
        self.push("/dev/motor0", "2.0.0", "coverage", shadow_s=3.0)

    def s_rollout(self):
        on_two = all(self.drv[m][1] == "2.0.0" for m in self.MOTORS)
        return self.rollout("1.0.0" if on_two else "2.0.0")

    def s_rollout_bad(self):
        return self.rollout("2.1.0", bad=True)

    def rollout(self, to, bad=False):
        paths = self.MOTORS
        self.note("rollout plan %s: %s (canary), %s" % (to, paths[0], ", ".join(paths[1:])))
        time.sleep(0.6)
        done = []
        for i, path in enumerate(paths):
            canary = i == 0
            watch = 6000 if canary else 3000
            self.note("rollout push %s %s: %swatch %d ms" % (path, to, "canary, " if canary else "", watch))
            prev = self.drv[path][1]
            out = self.push(path, to, "limit" if bad and path == "/dev/motor1" else "good", watch)
            if out == "committed":
                self.note("rollout ok %s %s: committed" % (path, to))
                done.append((path, prev))
                time.sleep(0.6)
                continue
            n = len(done)
            self.note("rollout fail %s %s: %s; reverting %d path%s"
                      % (path, to, out if out in ("refused", "rolled back") else "failed",
                         n, "" if n == 1 else "s"))
            time.sleep(0.8)
            for rp, rv in reversed(done):
                self.note("rollout revert %s %s: from %s" % (rp, rv, to))
                self.push(rp, rv, "good", 2000, shadow_s=1.5)
                self.note("rollout reverted %s %s" % (rp, rv))
            untouched = len(paths) - n
            if n:
                self.note("rollout done %s: stopped; %d path%s reverted, %d untouched"
                          % (to, n, "" if n == 1 else "s", untouched))
            else:
                self.note("rollout done %s: stopped; nothing changed" % to)
            return 1
        self.note("rollout done %s: committed on %d paths" % (to, len(paths)))
        return 0

    def s_replay(self):
        if not self.last_divergence:
            run_line("replay", "no incident with a divergence yet: run 'bad' first")
            return 1
        i, ver, seq = self.last_divergence
        for line in ("replaying incident %d (%d ops) with motor-%s" % (i, seq, ver),
                     "diverged at write #%d, same as the live shadow" % seq,
                     "", "the same recording, replayed with 2.0.0:",
                     "replaying incident %d (%d ops) with motor-2.0.0" % (i, seq),
                     "%d ops replayed, 0 diverged" % seq):
            run_line("replay", line)
            time.sleep(0.4)
        return 0

    def s_soak(self, n=10):
        t = time.time()
        for k in range(1, n + 1):
            v = "1.0.0" if self.drv["/dev/motor0"][1] == "2.0.0" else "2.0.0"
            run_line("soak", "=== upgrade %d of %d: -> %s" % (k, n, v))
            self.push("/dev/motor0", v, "good", 500, shadow_s=0.6)
        run_line("soak", "soak: %d of %d upgrades committed in %d s" % (n, n, time.time() - t))
        return 0

    SCEN = {"good": s_good, "bad": s_bad, "slow": s_slow, "crash": s_crash,
            "rollout": s_rollout, "rollout-bad": s_rollout_bad, "coverage": s_coverage,
            "replay": s_replay, "soak": s_soak}

    def runner(self):
        n = 0
        time.sleep(3)
        while True:
            self.wake.wait(None if self.manual else 4)
            self.wake.clear()
            with self.rlock:
                name, manual, self.pending = self.pending, True, None
                if name is None:
                    if self.manual:
                        continue
                    name, manual = self.AUTO[n % len(self.AUTO)], False
                    n += 1
                self.current, self.current_manual = name, manual
            run_line(name, "demo: simulating '%s'%s" % (
                name, "" if manual else " (auto story; press a scenario key to take over)"))
            try:
                rc = self.SCEN[name](self) or 0
            except Exception as e:      # keep the demo alive
                run_line(name, "demo error: %r" % (e,))
                rc = 1
            with self.rlock:
                self.current = None
            run_done(name, rc)

    def start(self):
        self.publish()
        threading.Thread(target=self.physics, daemon=True).start()
        threading.Thread(target=self.runner, daemon=True).start()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--http", type=int, default=8080)
    ap.add_argument("--udp", type=int, default=7777)
    ap.add_argument("--plant", default="127.0.0.1:7778", help="where nudge/reset go")
    ap.add_argument("--demo", action="store_true", help="simulated data (UI preview only)")
    ap.add_argument("--run", metavar="TEMPLATE",
                    help="shell command that runs a scenario on the target; {} becomes its name")
    ap.add_argument("--run-cwd", default=os.path.dirname(os.path.dirname(HERE)),
                    help="working directory for --run (default: the repo root)")
    a = ap.parse_args()

    host, port = a.plant.rsplit(":", 1)
    Handler.plant_addr = (host, int(port))
    if a.run:
        if "{}" not in a.run:
            ap.error("--run TEMPLATE needs a {} where the scenario name goes")
        Runner.template, Runner.cwd = a.run, a.run_cwd
    if a.demo:
        Handler.demo = Demo()
        Handler.demo.start()
    else:
        threading.Thread(target=udp_listener, args=(a.udp,), daemon=True).start()

    srv = ThreadingHTTPServer(("127.0.0.1", a.http), Handler)
    print("baton dashboard on http://localhost:%d%s" % (a.http, "  (DEMO DATA)" if a.demo else ""))
    if a.run and not a.demo:
        print("scenario buttons run: %s  (in %s)" % (a.run, a.run_cwd))
    srv.serve_forever()


if __name__ == "__main__":
    main()
