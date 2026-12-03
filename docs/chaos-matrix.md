# Chaos matrix

Run on QNX baton 8.0.0 at 2026-12-03 21:42 UTC, 82 s.
Each row is one live upgrade of `/dev/motor0` with one fault injected; the balance
loop ran throughout on its original file descriptors.

| fault | what happens | result | owner after | client errors | late cycles | verdict |
|---|---|---|---|---|---|---|
| `in.boot:kill` | new build dies before it says hello | failed | 2.0.0 (old) | 0 | 0 | PASS |
| `in.shadow:kill` | new build dies while replaying | failed | 2.0.0 (old) | 0 | 1 | PASS |
| `in.shadow:stall=3000` | new build hangs while replaying | failed | 2.0.0 (old) | 0 | 1 | PASS |
| `in.pull:kill` | new build dies after GO, before handoff | failed | 2.0.0 (old) | 0 | 3 | PASS |
| `in.state:kill` | new build dies receiving the state | failed | 2.0.0 (old) | 0 | 7 | PASS |
| `in.state:stall=2000` | new build hangs receiving the state | failed | 2.0.0 (old) | 0 | 1 | PASS |
| `in.attached:kill` | new build dies right after taking the path | failed | 2.0.0 (old) | 0 | 0 | PASS |
| `in.adopt:kill` | new build dies re-binding a client | rolled-back | 2.0.0 (old) | 0 | 0 | PASS |
| `in.cutover:kill` | new build dies after the handoff | rolled-back | 2.0.0 (old) | 0 | 0 | PASS |
| `in.watch:kill` | new build crashes in the watch window | rolled-back | 2.0.0 (old) | 0 | 0 | PASS |
| `in.watch:stall=300` | new build stalls in the watch window | rolled-back | 2.0.0 (old) | 0 | 0 | PASS |
| `out.shadow:kill` | running build dies while being shadowed | committed | 1.0.0 (new) | 0 | 0 | PASS |
| `out.quiesce:kill` | running build dies at the start of the handoff | committed | 2.0.0 (new) | 0 | 0 | PASS |
| `out.quiesce:stall=600` | running build hangs in the handoff | failed | 2.0.0 (old) | 0 | 1 | PASS |
| `out.state:kill` | running build dies after sending its state | committed | 1.0.0 (new) | 0 | 0 | PASS |
| `out.adopt:kill` | running build dies re-binding its clients | committed | 2.0.0 (new) | 0 | 0 | PASS |
| `out.standby:kill` | standby dies during the watch window | committed | 1.0.0 (new) | 0 | 0 | PASS |

**17 of 17 cells pass.**

## How to read it

`in.*` faults hit the incoming (new) build, `out.*` faults the running one.
`kill` is SIGKILL at that step; `stall=MS` blocks the build there. The result
column is what `baton push` returned: `failed` means the push did not happen
and the old build kept serving, `rolled-back` means the new build had taken
over and the old one took everything back, `committed` means the new build
owns the device.

Every cell also checks: one owner of `/dev/motor0` and it is the expected
build; no incoming or standby left behind; no stray driver process; the same
balance process still cycling; the pendulum never fell. Client errors are
allowed only where the fault killed the process a client's connection lived
in (then the client reopens); in this run there were none.

What makes the `out.*` kills pass: the incoming build has replayed every op
the running build served, so when the running build dies before handing over,
batond tells the incoming build to **promote** itself from that replayed
state. Relayed clients re-bind to it by connection id and never see an error.

## How to run it

```sh
CHAOS=1 /data/baton/demo.sh <host-ip>    # batond -F: fault injection allowed
/data/baton/chaos.sh                     # all cells, about 90 s on QEMU
/data/baton/chaos.sh in.watch:kill       # one cell
```

Without `-F`, batond refuses any push that carries a fault.
