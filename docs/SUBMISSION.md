# Devpost submission draft

**Name:** Baton

**Tagline:** Hand a running QNX driver to its new version without missing a deadline.

**Links:** site https://baton-three-zeta.vercel.app · code https://github.com/codeswithroh/baton · codelab PR https://github.com/qnx/codelabs/pull/126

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

The demo is two pendulums, each balanced by its own control loop (1 kHz on
hardware, 200 Hz on our emulated VM). We upgrade a motor driver mid-balance
(committed), push a build with a units bug that would drop the pendulum
(refused in shadow), push a build that's correct but slow (rolled back
live), push a crashing build with shadow skipped (standby resumes), roll a
build out to both motors with a canary (stopped and reverted when the second
motor's shadow fails), and finish with a hundred upgrades in a row. The loops
are never restarted and open their devices only once.

Around that core:

- **Trust.** Builds are signed with Ed25519; batond refuses an unsigned or
  modified build before it starts. A per-path policy sets the minimum shadow,
  watch window, budget and who may push. Every event goes into a hash-chained
  audit log that `baton audit verify` checks.
- **Failures explain themselves.** Every refusal or rollback saves an
  incident with the shadow recording; `baton replay` reproduces the exact
  divergence offline, on a Mac too. Shadow coverage refuses a push when the
  live traffic never reached the values a build changes.
- **Proven against faults.** A chaos matrix kills or stalls either build at
  every protocol step (17 cells); each must end with one owner, the right
  build, nothing left behind and the client still running.

## Numbers (Baton only, QNX 8.0 in QEMU, Dec 12 regression)

| what | result |
|---|---|
| Scenarios | 13 of 13 ended as designed, each on the first try (`scripts/regress.sh`), including unsigned, tampered, no-shadow and intruder pushes refused, audit chain verified, replay clean, coverage refusal, rollout and bad rollout |
| Soak | 100 of 100 upgrades committed in 301 s |
| Clients held per handoff (soak 100) | median 459 us, p95 1,930 us, worst 10,229 us (an emulator stall) |
| Where the hold goes (mean) | snapshot 49, state 630, detach 10, re-bind 115 us |
| Control loops across the whole regression | same processes, 0 motor errors, 0 sensor errors, 0 falls (79,530 and 79,520 cycles) |
| Chaos matrix | 17 of 17 cells pass (Dec 8 run; needs the demo started with `CHAOS=1`) |
| Host tests | 235 checks, 0 failed |

These measure Baton and the demo's own software only.

## The console and the landing page

The live console (`host/dashboard/`) shows both pendulums, the driver fleet,
the upgrade pipeline, the incident report and the audit chain from real target
telemetry. The whole console takes one colour for the state of the system:
ember when steady, blue while a push is in flight, green on commit, red on a
refusal or rollback, and every handoff sends a ring across the panels from the
pipeline outward. The landing page (`/site`) has a playable in-browser model
of the demo: drag the pendulum, push any of the four builds, and watch the
shadow build drawn as a ghost pole that falls on its own while the real one
stays up.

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
- `lib/rollout.c`, `lib/trust.c`, `lib/flight.c`, `lib/cover.c`: rollout
  planner, signatures and policy, flight recorder, coverage (portable,
  host-tested: 205 checks).
- `docs/codelab/`: the codelab, built and run on QNX 8.0.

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

An export hook for interrupt-driven state, a secpol policy for the image,
rollouts driven by batond instead of the CLI, SLM integration, and a VS Code
command for pushing a build.

## Built with

C, QNX SDP 8.0, resource managers, native message passing, pulses, slog2,
QEMU, Python (console server), HTML canvas, GSAP (landing page).

---

# Video

The shot list, with every command, key and line, is in
[VIDEO.md](VIDEO.md).
