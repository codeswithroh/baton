"""Host test for the dashboard server's own logic (run by `make test`).

An incident carries the pole angle at the moment it happened, taken from
the plant samples the server has seen, so the report shows it even when no
page was open at the time.

SPDX-License-Identifier: Apache-2.0
"""
import json
import os
import sys
import time

os.environ.pop("ANTHROPIC_API_KEY", None)     # incidents get the template summary, offline
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import server  # noqa: E402

fails = 0


def check(ok, what):
    global fails
    print("    %s %s" % ("ok  " if ok else "FAIL", what))
    fails += 0 if ok else 1


print("dashboard server: incident angle without a page open")
got = []


class Sink:
    def put_nowait(self, line):
        got.append(json.loads(line))


server.clients.append(Sink())
server.broadcast(json.dumps({"src": "plant", "pole": 1, "th": 0.05}))
t_first = time.monotonic()
time.sleep(0.06)
server.broadcast(json.dumps({"src": "plant", "pole": 1, "th": 0.10}))
# age of the first sample as actually slept (a busy CI runner oversleeps)
back = round((time.monotonic() - t_first) * 1000)
server.broadcast(json.dumps({"type": "incident", "id": 7, "path": "/dev/motor1", "age_ms": back}))
server.broadcast(json.dumps({"type": "incident", "id": 8, "path": "/dev/motor1", "age_ms": 0}))
server.broadcast(json.dumps({"type": "incident", "id": 9, "path": "/dev/motor0", "age_ms": 0}))
server.broadcast(json.dumps({"type": "incident", "id": 10, "path": "/dev/motor1", "age_ms": 5000}))
inc = {g["id"]: g for g in got if g.get("type") == "incident"}
check(abs(inc[7]["ang_deg"] - 2.865) < 0.01 and ("%d ms before save" % back) in inc[7]["ang_note"],
      "60 ms back finds the earlier sample: %r" % inc[7])
check(abs(inc[8]["ang_deg"] - 5.73) < 0.01 and "at save time" in inc[8]["ang_note"],
      "at save time finds the latest: %r" % inc[8])
check(inc[9]["ang_deg"] is None and inc[9]["ang_note"] == "no plant data", "other pole: no data")
check(inc[10]["ang_deg"] is None and "no sample near" in inc[10]["ang_note"], "too long ago")
stored = [json.loads(l) for _, l in server.reports if json.loads(l).get("id") == 7]
check(stored and stored[0].get("ang_deg") is not None, "a page that connects later gets the angle too")
print("dashboard server: %d failed" % fails)
sys.exit(1 if fails else 0)
