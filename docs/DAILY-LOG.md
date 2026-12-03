# Daily log

## Dec 4, 2026: Day 1, prove it can't be broken

All numbers are from QNX 8.0 (aarch64) in QEMU on the Mac, fully emulated
(TCG), control loop at 200 Hz. They describe Baton and the demo's software
only.

### Built

- **Fault injection.** Every protocol step has a named fault point
  (`in.boot`, `in.shadow`, `in.pull`, `in.state`, `in.attached`, `in.adopt`,
  `in.cutover`, `in.watch`, `out.shadow`, `out.quiesce`, `out.state`,
  `out.adopt`, `out.standby`). `baton push --fault SPEC` arms one; batond
  passes it to the new build (`BATON_FAULT`) or the running one (`BM_FAULT`)
  and refuses faults unless started with `-F`.
- **`target/chaos.sh`**: 17 cells, each a live upgrade with one fault, then
  checks one owner, right build, nothing left behind, no stray process, same
  client process cycling, client errors, pendulum up. Writes
  `chaos-matrix.md` and streams results to the dashboard.
- **Hot-standby promotion.** If the running build dies during shadow or the
  handoff, the incoming build promotes itself from the state it rebuilt by
  replay (`baton_shadow_export`, host-tested: it equals the live state).
  Relayed clients re-bind by connection id with no error.
- **Hang and death handling in batond.** Notices any driver dying
  (`_PULSE_CODE_DISCONNECT`, not just its own children); kills a build that
  does not finish the handoff within 500 ms or stops reporting for 2 s;
  after an incoming build dies before cutover it asks the old build to
  resume until it answers (it may already have handed over); `TimerTimeout`
  on every call to a driver.
- **Handoff can no longer deadlock.** Found by the chaos run: killing the new
  build while it handled `BM_STATE` wedged both builds (each reply-blocked on
  the other, and a REPLY-blocked thread cannot die). `BM_QUIESCE` is now
  accepted at once and the result comes back as `BM_DONE`.
- **Clients wait instead of failing.** A relay with no owner yet waits up to
  1 s (1 ms steps) for one, instead of returning an error after 64 tries.
- **Clients-held breakdown.** Every cutover reports snapshot, state transfer,
  detach and re-bind times (`baton push` output, audit log, dashboard bar).
- **Late-cycle attribution on the dashboard**: late cycles split into
  "during a handoff", "rest of an upgrade" and "no upgrade running", with a
  2-minute chart, shaded upgrade windows and handoff markers.
- **Chaos matrix panel** on the dashboard.
- `balance` reopens a device whose server died, and writes
  `/dev/shmem/balance.stat`; `plant` writes `/dev/shmem/plant.stat`.
- `scenario.sh soak N` prints hold-time median/p95/worst and the client's
  counters, and shows any upgrade that did not commit in full.
- Host tests: 45 checks (was 37): promotion state equality, fault specs.

### Verification

- `make test`: 45 checks, 0 failed. `make qnx ARCH=aarch64le` with `-Werror`:
  clean.
- Scenarios on QNX: good committed, bad refused in shadow (write #310), slow
  rolled back on a budget miss (clients held 1.2 ms during take-back), crash
  resumed by the standby. Pendulum up throughout.
- **Chaos matrix: 17 of 17 cells pass, 0 client errors**, 82 s
  ([chaos-matrix.md](chaos-matrix.md)). The first full run found two bugs
  (the deadlock above, and a SIGKILL that let the faulting thread run on and
  reply); both fixed, then all 17 re-run.
- **Soak: 100 of 100 upgrades committed** in 231 s; the balance loop kept the
  same process and fds: 45,810 cycles, 66 late, 0 motor errors, 0 IMU errors.
  An earlier 100-upgrade run committed 98; the output of the two failures was
  not kept (the soak now prints any failed upgrade in full). Not reproduced
  in the rerun.

### Clients held per handoff (same VM, same load, 20 upgrades each)

| | median | p95 | worst |
|---|---|---|---|
| before (commit 327ed21) | 1,472 us | 2,600 us | 2,658 us |
| after | 378 us | 982 us | 1,200 us |
| after, 100-upgrade soak | 450 us | 1,590 us | 4,636 us |

Mean parts after (100-upgrade soak): snapshot 41 us, state transfer 582 us,
detach 9 us, re-bind 41 us. What moved the number:

1. The first message a fresh build received made its thread pool grow
   (milliseconds under emulation), and that message was `BM_STATE`, inside
   the hold. The incoming build now pings itself before asking for the
   handoff.
2. Unmapping the 5 MB shadow ring happened inside the hold; now after it.
3. The outgoing build connects to the incoming one and pre-opens its staging
   path before taking its lock, so re-binding a client is one devctl.
4. Both path detaches (outgoing's registration, incoming's staging path)
   moved after the hold: the newest registration already wins every open.
5. The handoff runs at priority 55, above the client, through message-passing
   priority inheritance.

Tried and reverted: `mlockall(MCL_FUTURE)` (made the hold slower: new pool
threads got fully committed stacks).

### Known issues

- Hold times on this emulated VM have a long tail (p95 about 3-4x the
  median). Real hardware or KVM should be checked.
- The late-cycle attribution uses arrival times at the dashboard; history
  replayed on page load all lands at the load time.
- The emulator baseline (late cycles with no upgrade running) is not zero.

### Needs Rohit

- Nothing blocking. Daily commits are not enabled in ROADMAP.md, so today's
  work is uncommitted.

### Tomorrow (Day 2)

Signed builds, tamper-evident audit log, least privilege and secpol, upgrade
policy file.
