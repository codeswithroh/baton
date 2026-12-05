# Devpost submission draft

**Name:** Baton

**Tagline:** Hand a running QNX driver to its new version without missing a deadline.

**Category:** Low-level Software
**Bonus:** Best use of QNX-specific Technologies (Best Codelab entered via a
PR to github.com/qnx/codelabs)

## Inspiration

Software-defined vehicles ship OTA updates, but a driver update still means a
reboot, so the car is parked first. Infusion pumps and surgical robots can't
reboot mid-procedure, and factory lines stop for every driver fix. On QNX a
driver is just a process behind a pathname. We wanted to show that this one
architectural fact makes live driver upgrades possible, and that it can be
made safe.

## What it does

`baton push /dev/motor0 ./motor-2.0.0` replaces a running driver while its
clients keep running:

1. **Shadow.** The new build replays the old build's live traffic, including
   every register read and write, and any difference vetoes the upgrade.
2. **Handoff.** State, every open connection and the pathname move to the new
   build within a single message handler.
3. **Relay.** Clients keep their file descriptors; the old build forwards for
   them, so client code doesn't change.
4. **Watch.** The new build is held to a time budget per op. A miss or a crash
   puts the old build back in charge, state included.
5. **Commit.** The old build retires.

The demo is a pendulum balanced by a 1 kHz control loop. We upgrade its motor
driver mid-balance (committed), push a build with a units bug that would drop
the pendulum (refused in shadow), push a build that's correct but slow (rolled
back live), push a crashing build with shadow skipped (standby resumes), and
finish with twenty upgrades in a row. The loop is never restarted and opens
its devices only once.

## How we built it

All C on QNX SDP 8.0. Where to look:

- `lib/qnx_resmgr.c`: the driver runtime. A second `resmgr_attach()` of the live
  path for the takeover (`path_attach`), custom OCBs and I/O handlers, handoff over
  `MsgSend`/`MsgSendv`/`MsgRead` with `name_attach`/`message_attach` on the
  resource manager's own dispatch (`on_quiesce`, `on_state`, `pull_from`), connection
  adoption and relaying (`adopt_locked`, `relay_*`), budget checks with
  `ClockCycles` budget checks reported by a separate thread (`watch_check`), `mmap_device_memory`.
- `batond/batond.c`: the orchestrator. One `MsgReceive` loop, deferred
  replies, timer and child-exit pulses, `posix_spawn`, and a slog2 audit log.
- `lib/core.c`: portable record/replay engine and TLV state format, with host
  tests in `test/`.
- `drivers/`: two Baton drivers; `apps/`: the plant and the control loop.

## Challenges

- Making the handoff atomic with respect to clients. The old build does the
  whole handoff inside one message handler holding its state lock, and the new
  build registers the path *before* the old one detaches it, so no
  `open()` ever fails.
- Avoiding deadlocks between two processes that message each other. Only the
  outgoing build ever blocks on the incoming one, never the other way round.
- Keeping relay chains at depth one. A relay that gets `ESTALE` re-resolves
  the path and re-binds to the newest owner.

## What we're proud of

The shadow catches a real class of bug that tests miss: a units mistake that
only shows under load. It reports the exact register and both values, and the
running driver never stops.

## What's next

An export hook for interrupt-driven state, a secpol type for staged builds,
SLM integration, and a VS Code command for pushing a build.

## Built with

C, QNX SDP 8.0, resource managers, native message passing, pulses, slog2,
QEMU, Raspberry Pi 5, Python (dashboard).

---

# Video script (under 3:00)

| time | screen | voice |
|---|---|---|
| 0:00 | dashboard: pendulum balancing, `0 late of N cycles` | "This pendulum is balanced by a 1 kHz control loop on QNX 8.0. Its motor driver has an update waiting. Normally that means stopping everything." |
| 0:15 | terminal: `scenario.sh good` | "With Baton we push the new build while it runs." |
| 0:20 | stepper: SPAWN → SHADOW | "The new build replays the live traffic first, every register access included." |
| 0:35 | CUTOVER → WATCH → COMMITTED; late count stays 0 | "State, connections and the device path move across. The loop keeps the same file descriptor and doesn't miss a cycle." |
| 0:55 | `scenario.sh bad` → REFUSED, register diff on screen | "This build has a units bug. It would drop the pendulum. Shadow mode catches it at the first wrong register write, and the running driver never stops." |
| 1:20 | `scenario.sh slow` → budget miss → ROLLED BACK | "This one is correct but slow. It passes shadow, misses its time budget once, and the old build takes everything back live." |
| 1:45 | `scenario.sh crash` → standby resumes | "Even if an operator skips the shadow, a crash during the watch window hands control back to the standby." |
| 2:05 | `scenario.sh soak 20` sped up; upgrades counter climbs | "Twenty upgrades in a row, while it balances." |
| 2:25 | code view: `path_attach()`, `MsgSend` handoff | "This only works because QNX drivers are processes behind names, reached by message passing. Baton turns that into over-the-air updates for drivers." |
| 2:45 | title card | "Baton. Over-the-air updates for drivers, with the car still moving." |

Keep every number on screen about our own software (late cycles of our loop,
ops replayed, hold time of our driver). Use no copyrighted music.
