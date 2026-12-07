# Chaos matrix

Run on QNX baton 8.0.0 at 2026-12-07 08:46 UTC, 88 s.
Each row is one live upgrade of `/dev/motor0` with one fault injected; the balance
loop ran throughout on its original file descriptors.

| fault | what happens | result | owner after | client errors | late cycles | verdict |
|---|---|---|---|---|---|---|
| `in.boot:kill` | new build dies before it says hello | failed | 1.0.0 (old) | 0 | 9 | PASS |
| `in.shadow:kill` | new build dies while replaying | failed | 1.0.0 (old) | 0 | 5 | PASS |
| `in.shadow:stall=3000` | new build hangs while replaying | failed | 1.0.0 (old) | 0 | 13 | PASS |
| `in.pull:kill` | new build dies after GO, before handoff | failed | 1.0.0 (old) | 0 | 16 | PASS |
| `in.state:kill` | new build dies receiving the state | failed | 1.0.0 (old) | 0 | 14 | PASS |
| `in.state:stall=2000` | new build hangs receiving the state | failed | 1.0.0 (old) | 0 | 14 | PASS |
| `in.attached:kill` | new build dies right after taking the path | failed | 1.0.0 (old) | 0 | 0 | PASS |
| `in.adopt:kill` | new build dies re-binding a client | rolled-back | 1.0.0 (old) | 0 | 0 | PASS |
| `in.cutover:kill` | new build dies after the handoff | rolled-back | 1.0.0 (old) | 0 | 0 | PASS |
| `in.watch:kill` | new build crashes in the watch window | rolled-back | 1.0.0 (old) | 0 | 0 | PASS |
| `in.watch:stall=300` | new build stalls in the watch window | rolled-back | 1.0.0 (old) | 0 | 2 | PASS |
| `out.shadow:kill` | running build dies while being shadowed | committed | 2.0.0 (new) | 11 | 0 | PASS |
| `out.quiesce:kill` | running build dies at the start of the handoff | committed | 1.0.0 (new) | 6 | 0 | PASS |
| `out.quiesce:stall=600` | running build hangs in the handoff | failed | 1.0.0 (old) | 0 | 1 | PASS (pole fell: 600 ms actuator freeze) |
| `out.state:kill` | running build dies after sending its state | committed | 2.0.0 (new) | 1 | 0 | PASS |
| `out.adopt:kill` | running build dies re-binding its clients | committed | 1.0.0 (new) | 1 | 0 | PASS |
| `out.standby:kill` | standby dies during the watch window | committed | 2.0.0 (new) | 1 | 0 | PASS |

**17 of 17 cells pass.**
