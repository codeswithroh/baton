# Video shot list

Target length: **2:50** (Devpost limit 3:00). One take per scene; cut
between scenes. Everything on screen runs live on QNX 8.0 in the QEMU VM.

## Before recording

1. `make demo` (boots the VM if needed, deploys, starts the demo and the
   console, opens http://localhost:8080). Wait until both pendulums have
   balanced for 30 s.
2. Browser at 1920x1080, console full screen (key **F**). Close other apps:
   the VM is emulated, and host load is what makes `good` miss its budget.
3. A terminal at 1920x1080 for scenes 2 and 8, font 20 pt, with
   `scripts/vm.sh ssh` already open in `/data/baton`.
4. Run `good` once off camera, so the first take is not the first push of
   the boot.
5. Check before each take: I/O errors 0 on both loops, pendulums up.
6. If `good` rolls back on a budget miss (it can, on a loaded Mac), that is
   Baton working; re-take, or record that and say so. See "Open decision".

Numbers on screen must be about Baton and the demo's own software only (our
loop's late cycles, our driver's hold time, ops replayed). Nothing that
measures or compares QNX itself. No copyrighted music.

## Scenes

| # | time | length | screen | action | voice |
|---|---|---|---|---|---|
| 1 | 0:00 | 15 s | console: both pendulums balancing, Control loops panel | none | "Two pendulums, each balanced by its own control loop on QNX 8.0. The motor driver has an update waiting. On most systems that means stopping the machine." |
| 2 | 0:15 | 10 s | terminal | `baton ls` | "On QNX a driver is a process behind a pathname. Baton uses that to hand a running driver to its new build." |
| 3 | 0:25 | 30 s | console: Current upgrade stepper, Drivers panel | key **1** (good) | "The new build starts next to the old one and replays its live traffic, every register read and write. Clean. State, open connections and the path move across in one message handler. Watch the clients-held bar: that is the whole pause. The loop keeps its file descriptor. Committed." |
| 4 | 0:55 | 25 s | console: Verdict panel, then the register diff | key **2** (bad) | "This build has a units bug: it clamps in centinewtons. Shadow catches it at the first wrong register write, with both values. The running driver never stopped." |
| 5 | 1:20 | 20 s | console: stepper reaches Watch, turns red | key **3** (slow) | "This one is correct but slow. It passes shadow, then misses its time budget once in the watch window. The old build takes everything back, live." |
| 6 | 1:40 | 15 s | console: stepper, Verdict | key **4** (crash) | "Skip the shadow and push a build that crashes. The standby resumes from the state saved at cutover." |
| 7 | 1:55 | 25 s | console: Drivers fleet cards, Staged rollout stepper | key **6** (bad rollout) | "A fleet: one canary, then the rest. This build passes on the canary's 20-newton motor but would break the 12-newton one. Shadow refuses it on the second motor, and the canary is pushed back." |
| 8 | 2:20 | 15 s | terminal: `sh ./scenario.sh soak 20`, sped up 4x; then the summary lines | run it before, show the end | "Twenty upgrades in a row while it balances. Same process, zero I/O errors." |
| 9 | 2:35 | 10 s | editor: `lib/qnx_resmgr.c` `path_attach()` and `on_quiesce()` | scroll | "All of it is plain QNX: resmgr_attach on a live path, name_attach, MsgSend." |
| 10 | 2:45 | 5 s | title card: "Baton. Live driver upgrades for QNX." | none | "Baton." |

Total: 2:50.

## Lines to keep accurate

- Scene 3: say "the whole pause", not a number, unless the number on screen
  is from that take.
- Scene 8: read the counts from the take. Our regression on Dec 8:
  see "Numbers to quote" below. Say "same process, zero I/O errors"; both held in every run today.
- Do not say "zero late cycles": the emulated VM has late cycles with no
  upgrade running too. The console splits them by cause.

## Numbers to quote (Baton only, from docs/DAILY-LOG.md, Dec 8)

- 100 upgrades in a row, all committed, in 301 s; both loops kept their
  process; 0 motor errors, 0 falls.
- Clients held per handoff over those 100: median 382 us, p95 806 us.
- Chaos matrix: 17 of 17 faults handled.
- `bad` refused at the first wrong register write (write #61 on a fresh boot:
  live wrote 20 N, the bad build would have written 2 N).

## Open decision (needs Rohit)

`good` uses the policy's 500 us budget. On the emulated VM a host stall can
exceed it, and the push then rolls back (correctly). Options: record until a
take commits (it did on the first try in today's regression), or record
`good` with `--budget-us 2000` and say the budget on screen.
