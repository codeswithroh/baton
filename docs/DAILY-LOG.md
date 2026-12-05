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

## Dec 5, 2026: Day 2, enterprise trust

Numbers are from QNX 8.0 (aarch64) in QEMU on the Mac, fully emulated (TCG),
control loop at 200 Hz. They describe Baton and the demo's software only.

### Built

- **Item 0, the stray client error.** The error was an IMU read failing with
  EAGAIN, not the motor, and it also happened with no upgrade running (two
  of the four I caught landed between scenarios). The IMU driver's seqlock
  reader gave up after 16 tries when the simulated device was stopped in the
  middle of an update (the emulator can pause a vCPU for that long). Fix: the
  device now double-buffers its sample (two slots and a CUR register, like
  latched IMU registers), so a stalled writer never blocks a reader. Driver
  `imu` 1.1.0, register block now 0x30 bytes. Host test
  `imu read while the device is stalled mid-update`.
- **Signed builds.** `baton keygen`, `baton sign`, `baton verify` (on the
  target and, as `build/host/baton`, on the Mac). Ed25519 via the SDP's
  libcrypto. `BINARY.sig` is a short text file over the binary's SHA-256 and
  size. batond checks it against `/etc/baton/trusted/*.pub` (files and
  directory must not be writable by others) before the binary is started.
  If anyone but root could change the binary after the check, batond starts
  a private copy of the exact bytes it checked (`/var/baton/builds/<push>/`).
  `scripts/vm.sh deploy` signs every driver build with a demo key kept in
  `build/keys/` (gitignored).
- **Tamper-evident audit log.** Every batond event, refusals included, goes
  to `/var/baton/audit.log` as a record holding the SHA-256 of the one
  before. batond continues a verified log after a restart; a log that fails
  is kept aside and the new chain's first record says why. slog2 lines carry
  each record's hash. `baton audit verify` walks the chain and compares its
  end with the head batond holds (`BM_AUDIT`), so a cut-off end is caught.
- **Least privilege.** `--user NAME` in libbaton: map the device as root,
  keep `PATHSPACE` (and `MEM_PHYS` with `--phys`) for the non-root user via
  `procmgr_ability()`, lock them, deny `SETUID`/`SETGID`/`SPAWN_SETUID`,
  then `setuid`. Demo drivers run as `batondrv` (uid 901). batond reads each
  driver's uid with `ConnectClientInfoExt` and kills an incoming build that
  does not run as the policy's `run-as` user. Drivers accept control
  messages only from root and their own uid. `baton push` and `baton note`
  need root or group `baton`. `target/setup.sh` adds the users and files.
- **Policy file.** `/etc/baton/policy.conf` (`target/policy.conf`): per path
  signature required, push group, run-as user, minimum shadow ops and watch,
  maximum budget, whether shadow or output checks may be skipped, and the
  defaults for pushes that leave them out. Read on every push; a file that
  does not parse refuses every push. `baton policy check` prints the rules.
- New scenarios: `unsigned`, `tampered`, `noshadow`, `intruder`, `audit`.
- Dashboard: a Trust panel (last build and its signature, policy for the
  path, audit head, the last refusals) and the user each driver runs as.
  Screenshot: [dashboard-trust.png](dashboard-trust.png).
- Host tests: 111 checks (was 45): SHA-256 vectors, audit chain edit,
  re-seal, delete, cut-short and truncation, policy parsing and limits,
  sign/verify with tampered binary, impostor key, untrusted key, unsafe
  trust store, and the in-place path check.

### Two things found and fixed on the way

1. **Budget misses stopped reaching batond** once drivers ran as non-root:
   `MsgSendPulse` to batond (root) fails with EPERM, so `slow` committed
   instead of rolling back. Misses now go to a reporter thread that sends a
   `BM_VIOLATION` message; the client's op only records and signals.
2. **The clients-held time tripled** (soak 20 median 1,532 us, p95 25 ms).
   A/B on the same VM: Day 1 binaries 326 us; new drivers with the old
   batond 294 us; new batond 1,102 us; new batond spawning the original
   file 434 us. Cause: starting every push from a fresh copy gives the
   build new code pages, which the emulator has to translate again, some of
   it inside the hold. Not the audit write (deferring it did not help) and
   not page faults (`mlockall` did not help; removed). Fix: start the binary
   in place when only root can change it (file and every directory above it
   owned by root and not writable by others); copy only otherwise.

### Verification

- `make test`: 111 checks, 0 failed. `make qnx ARCH=aarch64le` (`-Werror`):
  clean.
- Scenarios on QNX, drivers as `batondrv`: good committed; bad refused in
  shadow (write #173); slow rolled back on a budget miss (2,012 us op,
  budget 500 us; clients held 1,154 us during take-back); crash resumed by
  the standby; unsigned, tampered, noshadow and intruder refused before
  anything started. Balance loop 0 I/O errors, pendulum up.
- `scenario.sh audit`: 2,061 records intact and equal to batond's head; an
  edited copy reported at line 1030; a copy with the last 3 records removed
  reported as cut off.
- **Soak: 100 of 100 committed** in 220 s; clients held median 382 us, p95
  860 us, worst 1,832 us (Day 1: 450 / 1,590 / 4,636 us); 43,780 cycles,
  141 late, 0 motor errors, 0 IMU errors, same pid.
- **Chaos matrix: 17 of 17 pass** (76 s). The `out.*` kill cells now show
  client errors (11, 7, 1, 1, 1) where the Day 1 matrix showed 0. Not a
  regression: the Day 1 binaries give the same counts (11, 7, 1) for those
  cells when run from a fresh demo. They kill the process that holds the
  client's connection, which the README lists as a limit (the client
  reopens). Day 1's 0 depended on the connection living in an older relay.

### Known issues

- Driver-side control-message checks (`sender_ok`) are exercised by every
  scenario (batond and peer builds are accepted) but no test sends a
  control message from another user yet.
- Audit records written during a handoff are held in memory and flushed
  after it; a batond crash in that window (at most 500 ms) loses them from
  the file. slog2 still has them.
- The policy and the run-as check apply to builds started by batond; the
  first driver on a path is started by the operator, and batond only warns
  if it runs as the wrong user.
- `out.*` kill cells cost the client errors when the killed process holds
  its connection (see above).
- secpol: not done (see ROADMAP).

### Needs Rohit

- Nothing blocking. The demo signing key is in `build/keys/` (not
  committed); for the submission video that is fine.

### Tomorrow (Day 3)

Flight recorder and `baton replay`, shadow coverage, incident report.
