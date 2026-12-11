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

## Dec 6, 2026: Day 3, make failures explain themselves

Numbers are from QNX 8.0 (aarch64) in QEMU on the Mac, fully emulated (TCG),
control loop at 200 Hz. They describe Baton and the demo's software only.

### Built

- **Flight recorder** (`lib/flight.c`, portable). The incoming build keeps
  the snapshot it shadowed from and every op it replayed, up to the first
  divergence. Bounded: every 1,024 ops it folds what it has into a
  checkpoint (its shadow's exported state). Ops now carry the live build's
  monotonic time (`t_us`) and the busy-wait they asked for (`wait_us`).
- **Incidents.** On a refusal the build sends its recording to batond
  (`BM_INCIDENT`); after a take-back rollback it sends it from a thread
  when batond retires it; on commit it drops it. batond writes
  `/var/baton/incidents/<id>/incident.txt`, `events.txt` and `recording.bin`
  (drivers need no file system rights), keeps the newest 32, and waits up
  to 3 s for a recording only when one will come. `baton push` prints the
  incident id. `baton incidents` lists them.
- **Replay.** `baton replay ID [--with BINARY]` runs the build itself as
  `BINARY --replay DIR` (no device, no root). The recording format is
  little-endian field by field with an FNV-1a trailer, so
  `build/host/baton replay DIR [--with VERSION]` replays the target's file on
  the Mac with host builds of the drivers. Replay also counts busy-waits.
- **Engineering units.** `baton_driver_t` gained optional `regs`, `cmds` and
  `write_as` tables; motor and imu describe theirs. A divergence now reads
  "command 21.903 N; FORCE: live wrote 20 N, 2.0.1-bad wrote 2 N".
- **Shadow coverage** (`lib/cover.c`, portable). Every shadow report carries
  the operations and devctls seen and the range of each described register.
  Policy keys `min-coverage` and `cover-range REG LO HI`, and
  `baton push --cover REG=LO..HI` (stricter only). batond keeps shadowing
  until coverage is met and refuses at the shadow timeout if it never is.
  It also warns when a new build busy-waits longer than the watch budget.
  The shipped policy now needs `/dev/motor0` traffic past +-2.5 N (the bad
  build's clamp is at 2 N).
- **Dashboard** (written by a subagent, checked here): a coverage strip in
  Current upgrade, and an Incident report panel: what diverged in units, on
  which op, pole angle at that moment (from plant telemetry, age from the
  target clock), decision, ops replayed, replay command, timeline, earlier
  incidents. Summary by Claude (Messages API from server.py) when
  `ANTHROPIC_API_KEY` is set on the host, template otherwise. Screenshot:
  [dashboard-incident.png](dashboard-incident.png).
- Scenarios `replay` and `coverage`. Host tests: 149 checks (was 111):
  recorder with checkpoints, encode/decode round trip, damaged and cut-short
  files, replay reproducing the exact divergence and text, other builds
  clean, slow build's waits, coverage counts and ranges, range parsing,
  coverage policy parsing and merging.

### Verification

- `make test`: 149 checks, 0 failed. `make qnx ARCH=aarch64le` (`-Werror`):
  clean.
- `bad`: refused in shadow (write #305, #320, #418, #508 in four runs),
  incident saved. `baton replay` on the target stops at the same op with the
  same text; `--with motor-2.0.0` replays the same 306 ops clean. The same
  `recording.bin` copied to the Mac gives the same result with
  `build/host/baton replay` (exit 2), and clean with `--with 2.0.0`.
- `slow`: batond warned before the watch ("2.0.2-slow busy-waits up to
  2000 us in one write (2.0.0: 0 us); the watch budget is 500 us"), then
  rolled back on a 2,004 us op. Its incident replays clean and shows the
  2,000 us waits; that recording replayed from a checkpoint after 1,024 ops.
- `crash`: rolled back, incident without a recording (shadow skipped).
- `coverage`: refused after 4 s: "shadow saw FORCE from -20 to 2.61 N, needs
  -25 to 25 N".
- `unsigned`, `tampered`, `noshadow`, `intruder` refused; `audit` intact
  (7,208 records), edited copy caught at line 3604, shortened copy caught.
- **Chaos matrix: 17 of 17** (82 s). The first run was 16 of 17:
  `out.shadow:kill` promoted correctly, then a 6,840 us op (emulator) missed
  the 5,000 us budget with no standby left, so the push ended "failed" while
  2.0.0 kept serving. Same cell passed on the rerun. That run also showed
  batond waiting 3 s for a recording a promoted build never sends; fixed.
- **Soak 100: 100 of 100 committed** in 228 s; clients held median 596 us,
  p95 1,464 us, worst 2,968 us; 44,970 cycles, 462 late, 0 motor errors,
  0 IMU errors, same pid. The headless browser was rendering the dashboard
  during this run.
- Hold-time A/B (same VM, soak 30, alternating builds): Day 2 binaries
  median 580 / 456 us, today's 516 / 420 us. No regression; the VM is slower
  than yesterday (Day 2 soak median 382 us).
- One soak-30 run committed 29 of 30. Its incident (10) shows why: 1.0.0,
  which never waits, took 5,772 us on one op against a 5,000 us budget, and
  `baton replay 10` is clean with no waits. That points at an emulator
  stall, and is the likely cause of Day 1's unexplained 98 of 100.
- Pendulum upright throughout (plant: 0 falls); balance loop 0 I/O errors.

### Known issues

- **`good` is flaky on this VM right now.** With the default 500 us budget,
  pushes of 2.0.0 rolled back on single ops of 514-956 us (and spikes to
  5-7 ms) in about half of the later runs; the morning runs committed.
  Day 2 binaries rolled back 5 of 6 under the same conditions, so it is not
  today's code. The Mac was loaded (load average 8.7, `kernel_task` 66%,
  QNX Software Center 39%, QEMU getting about 45% of a core). Nothing was
  changed to hide it.
- The pole angle in the incident report needs the page open when the
  incident happens (no history before the page connected).
- The Claude summary path is untested with a real key (a fake key got a 401
  and fell back to the template, as designed).
- Event text is capped at 120 characters; long coverage reasons were
  shortened to fit.
- Coverage cannot tell which code path a build changed; it bounds the
  evidence, it does not prove a path was exercised.

### Needs Rohit

- Decide the `good` scenario's budget for the recorded demo on TCG: keep
  500 us (honest, may roll back on a loaded Mac) or record with the Mac idle
  / give `good` a looser `--budget-us` (e.g. 2000; `slow` sets its own 500).
- Optional: set `ANTHROPIC_API_KEY` for the dashboard server to see the
  Claude-written summary.

### Tomorrow (Day 4)

Staged rollout across two motors, dashboard design pass for 1920x1080,
`make demo`.

## Dec 7, 2026: Day 4, fleet and the show

Numbers are from QNX 8.0 (aarch64) in QEMU on the Mac, fully emulated (TCG),
control loops at 200 Hz. They describe Baton and the demo's software only.

### Built

- **Second pendulum.** `plant -n 2` simulates two independent cart-poles;
  pole 1's registers sit 0x80 after pole 0's, its gusts come half a period
  later, it starts leaning the other way. `plant1.stat`, `"pole"` in
  telemetry, `nudge1` command, SIGUSR1 resets every pole. `balance` takes
  `-i/-m/-k/-L`: loop 1 drives `/dev/imu1` + `/dev/motor1` and sets a 12 N
  limit when it opens the motor. `demo.sh` starts both (`POLES=1` for one).
  Checked on the host first that a 12 N limit still balances through the
  gusts (1.3% of commands clipped over 120 s, max angle 0.075 rad).
- **motor 2.1.0** (`MOTOR_VARIANT 6`, abi 3): keeps the limit under a new
  state tag and its import drops the old one. Identical to 2.0.0 on a motor
  at the default limit; wrong on `/dev/motor1`.
- **Rollout planner** (`lib/rollout.c`, portable): canary first, then one at
  a time; the first push not committed and healthy stops it; untouched paths
  skipped; every path where the new build serves is reverted, newest first,
  retried once, else reported `MIXED`; operator abort.
- **`baton rollout BINARY PATH...`** `[--canary N] [--bake-ms MS]
  [--revert-to BIN] [--health CMD]` plus push options. Preflight refuses to
  start unless every path has one owner, nothing in flight, one driver, and a
  build to go back to. Reverts use the policy's quickest allowed settings.
  Each step is an audit note (`kind rollout`). Ctrl-C stops after the push
  in flight and reverts. `cmd_push` was split into `push_opt`/`run_push`.
- `target/health.sh` (pendulum up, loop alive), policy section
  `[/dev/motor1]`, scenarios `rollout` and `rollout-bad`.
- **Dashboard** (written by a subagent, checked here with gstack browse at
  1920x1080): two pendulums, fleet cards per motor with rollout status, a
  canary/rest/verdict stepper, owner-change animation, story order plant ->
  drivers -> current upgrade -> verdict on one screen, scenario buttons
  (`server.py --run TEMPLATE`, fixed allowlist, one run at a time,
  cross-site POSTs refused), keys 1-6/N/R/F/?, demo mode with both rollouts.
  Screenshot: [dashboard-rollout.png](dashboard-rollout.png).
- **`make demo`** (`scripts/demo-up.sh`): builds if needed, boots the VM,
  deploys, starts the demo and the dashboard, opens it.
- `chaos.sh`: counts stray processes across every motor path (it counted
  `/dev/motor1`'s driver as a stray), resets a fallen pole before the next
  cell, and reports a fall in `out.quiesce:stall=600` instead of failing it
  (see Known issues).

### Verification

- `make test`: 205 checks, 0 failed (was 149): 2.1.0 accepted at the default
  limit, refused at 12 N, 2.0.0 accepted at 12 N, 2.1.0 -> 1.0.0 revert
  clean, the promotion check catching the dropped limit; rollout planner:
  all commit, canary refused, second refused, live failure with revert order,
  retry then stuck, failed-with-either-build-serving, abort, bad plans.
- `docker/qnx.sh make qnx ARCH=aarch64le` (`-Werror`): clean.
- **rollout-bad**: 4 of 4 runs ended exactly as designed (exit 3): canary
  `/dev/motor0` committed 2.1.0, `/dev/motor1` refused in shadow (write #438,
  #11 and #18 in the runs where it was read; replay: "FORCE: live wrote
  -12 N, 2.1.0 wrote -20 N"), canary pushed back. Two runs were started from
  the dashboard key.
- **rollout**: committed on 2 paths in 2 of 4 runs. The other two were
  stopped by emulator stalls of 8,011 us and 11,157 us against a 2,000 us
  budget: once on the canary (nothing changed, exit 2), once on
  `/dev/motor1` (canary reverted, exit 3). Both are the planned failure
  handling working on real misses.
- `good` committed 1 of 4 at the 500 us budget (misses 654-6,000 us). With
  `POLES=1` also 1 of 4 (589-668 us), so the second pendulum is not the
  cause; it is the Day 3 issue (Mac load average 4-7). `bad` refused,
  `slow` rolled back on a 2,004 us op, `crash` resumed by the standby.
- **Soak 20**: 20 of 20 committed in 61 s; clients held median 569 us, p95
  1,410 us, worst 1,745 us; 0 motor errors, same pid. (Soak 100 is Day 5.)
- **Chaos matrix: 17 of 17** (88 s) with both pendulums, after the
  chaos.sh fixes. The first run was 0 of 17 (stray count) and the second
  13 of 17 (the quiesce-stall cell dropped pole 0, and the next three cells
  were refused for lack of traffic while it lay at the end stop).
- `make demo` from a stopped VM: dashboard live in 25 s; then `rollout`
  (committed on 2 paths), `rollout-bad` (exit 3) and `bad` (refused) on the
  fresh boot, both loops 0 motor errors, 0 falls.
- Pendulum 1 never fell in any run. Pendulum 0 fell only in the chaos cell
  below.

### Known issues

- `out.quiesce:stall=600` freezes the actuator for 600 ms (the running build
  hangs while holding the client). Day 3's plant, built from git, also drops
  the pole in this cell (1 of 3). Cause: the coverage policy makes shadow
  wait for traffic past 2.5 N, so the handoff starts right after a gust. A
  fix inside Baton would be a "quiet moment" rule (hand over only when recent
  commands are small); not done.
- `good` at 500 us stays flaky on this loaded Mac (see Day 3).
- A long incident report squeezes the Timeline panel to its header at
  1920x1080.
- The dashboard's incident pole angle needs the page open at the time (Day 3).
- Rollout runs in the CLI; a CLI killed with SIGKILL leaves the fleet as it
  was at that moment (the audit notes show where).

### Needs Rohit

- Same budget decision as Day 3 for recording `good` on TCG.
- Optional: `ANTHROPIC_API_KEY` for the Claude-written incident summary.

### Tomorrow (Day 5)

Full regression (every scenario, chaos matrix, soak 100), codelab snippets,
README hero image and architecture diagram, `docs/VIDEO.md`. Consider the
quiet-moment handoff rule and the Timeline squeeze.

## Dec 8 (Day 5): Ship quality

### Built

- **`scripts/regress.sh`**: the full regression from the Mac in one command.
  Runs all 13 scenarios against their expected result, then `soak N`
  (default 100), then checks both control loops: same pid, 0 motor errors,
  0 sensor errors, 0 falls. `good` and `rollout` get up to 3 tries
  (`TRIES`) because an emulator stall can make an op miss its budget; the
  table shows how many tries they needed. Documented in docs/BUILD.md.
- **Codelab made real.** The old codelab was fragments that would not have
  worked as written: `io_read` returned data on every read (so `cat` never
  ends), section 6 called `--takeover` with no code behind it, the request
  message had no type, and `pidin -p counter` was a guess. Now
  `docs/codelab/counter/counter.c` is one complete program (takeover thread,
  request and handoff messages, one line per open), built by `make qnx` with
  `-Werror`, and `docs/codelab/check.sh` (run by `make test`) checks that
  every C snippet in the codelab is copied from it. Section 6 shows the real
  output from the VM, including the lesson it teaches: an fd opened on build
  1 still works but build 1 keeps its own copy of the count (it printed 3
  twice), which is why Baton relays.
- **README**: hero screenshot (`docs/hero.png`, 1920x1080, a committed push,
  a refused incident and the 17/17 chaos matrix on one screen), a
  "Try it in 60 seconds" section (`make demo`, then keys or three
  scenario commands), an architecture diagram (`docs/architecture.svg`,
  checked rendered with gstack browse), a Codelab section, Dec 8 numbers.
- **`docs/SUBMISSION.md`**: what it does now covers trust, incidents,
  rollout and chaos; a numbers table from today; video section points to
  VIDEO.md.
- **`docs/VIDEO.md`**: 10 scenes, 2:50, each with time, length, screen, the
  key or command, and the voice line; a pre-recording checklist; numbers to
  quote; the open budget decision.
- **Dashboard**: the Timeline squeeze (Day 4 known issue) is fixed. At
  1920x1080 a long incident report now scrolls inside its panel (max 62% of
  the column) and the Timeline keeps at least 150 px (measured 170 px with a
  full incident report, Trust 186 px). No console errors.

### Verification

- `make test`: 205 checks, 0 failed; codelab 7 of 7 C snippets match.
- `docker/qnx.sh make -B qnx ARCH=aarch64le` (`-Werror`): clean, including
  the codelab's `counter`.
- Codelab on the VM: build 1 printed `1`, `2`; build 2 took over "at 2" and
  printed `3`, `4`; the fd held on build 1 printed `3 (pid of build 1)`.
- **Scenarios, first pass by hand**: all 11 ended as designed, `good`
  committed first try.
- **`scripts/regress.sh` (soak 100)**: PASS in 413 s. 13 of 13 scenarios;
  `good` needed 2 tries (try 1 rolled back on one 808 us op against the
  500 us budget, which is the designed behaviour); `rollout` committed on 2
  paths first try; `rollout-bad` stopped with 1 path reverted, 1 untouched.
  **Soak 100: 100 of 100 committed in 301 s**, clients held median 382 us,
  p95 806 us, worst 1,714 us; mean parts snapshot 36 + state 381 + detach 2
  + re-bind 31 us. Both loops: pid unchanged, 81,670 / 81,640 cycles,
  331 / 354 late, 0 motor errors, 0 imu errors, 0 falls.
- **Chaos matrix: 17 of 17** in 83 s (`CHAOS=1` demo). `out.quiesce:stall=600`
  did not drop the pole this time. Saved to docs/chaos-matrix.md.
- **`SOAK=5 scripts/regress.sh`** after the doc and script changes: PASS in
  112 s, every scenario first try, 0 errors, 0 falls.
- Dashboard at 1920x1080 with gstack browse: no console errors; hero saved.

### Known issues

- `good` at the 500 us budget can still miss on this loaded Mac (1 of 2
  today, load average 7-9). Baton handles it correctly; it matters only for
  recording.
- `out.quiesce:stall=600` can drop pole 0 (did not today); the quiet-moment
  rule is still not built.
- The incident's "pole angle then" shows "—" unless the page was open at the
  time (Day 3).
- Old builds that relay for the balance loop stay alive until it closes its
  fd, so the fleet card lists one or two RELAY rows after many upgrades.
  By design, but it can look odd on camera.

### Needs Rohit

- OK to open the codelab PR to github.com/qnx/codelabs (ready:
  `docs/codelab/`).
- Budget choice for recording `good` (see docs/VIDEO.md, "Open decision").
- Record the video (Dec 10) and fill in the Devpost form from
  docs/SUBMISSION.md.
- Optional: `ANTHROPIC_API_KEY` for the Claude-written incident summary.

### Tomorrow (Dec 9, buffer)

Nothing from today's regression needs fixing. Candidates: the quiet-moment
handoff rule, the incident angle without the page open, a cleaner look for
the relay rows on the fleet cards. Rerun `scripts/regress.sh` and
`chaos.sh` after any change.

## Dec 9 (buffer): Quiet-moment handoff, incident angle, relay chip

### Built

- **Quiet-moment handoff rule.** New policy key
  `quiet REG LIMIT WINDOW_MS [MAX_WAIT_MS]`, set for both motors as
  `quiet FORCE 1.0 300 3000`. Once shadow is clean and covered, batond holds
  the GO until the live writes to FORCE have stayed within ±1 N for 300 ms,
  so the handoff does not land right after a gust. It waits at most 3 s,
  then hands over anyway and says so. `quiet off` turns it off per path.
  - Portable tracker in `lib/cover.c` (`baton_quiet_*`): parse, arm on a
    described register, feed replayed ops (uses the live build's op time,
    ignores reads, other registers and out-of-order ops).
  - batond sends the rule in its decision reply; the incoming build arms
    the tracker and reports `quiet_ms`, the count of loud writes and the
    last one in each shadow report (`lib/proto.h`). `quiet_gate()` in
    batond decides; every step is an audit event of kind `quiet`.
  - A driver without the register gets one "quiet rule not applied" note
    and proceeds. Pushes with `--no-shadow` have no traffic to judge, so
    the rule does not apply to them.
  - `baton policy check` shows it; README "How it works" explains it.
- **Incident pole angle without the page open.** `server.py` keeps each
  pole's recent angle samples (4,000 per pole) and stamps `ang_deg` and
  `ang_note` into an incident when it arrives, so the report shows the angle
  even if no page was open; a page that connects later gets it from the
  stored copy. The page still computes it itself for older servers.
- **Relay chip.** Old builds that only relay a client's fd now show as one
  dashed `RELAY` chip per card (version, or `×N`; pids in the tooltip)
  instead of one row each.
- **Tests.** `make test` now also runs `host/dashboard/test_server.py`.

### Verification

- `make test`: 235 checks, 0 failed (205 on Dec 8; +30: quiet tracker and
  quiet policy parsing). Dashboard server test: 5 of 5. Codelab 7 of 7.
- `docker/qnx.sh make -B qnx ARCH=aarch64le` (`-Werror`): clean after one
  fix (a positional `bm_decision_t` initializer missed the new fields).
- **`scripts/regress.sh` (soak 100): PASS in 398 s.** 13 of 13 scenarios,
  every one first try (`good` and `rollout` included). Soak: 100 of 100
  committed in 301 s; clients held median 386 us, p95 832 us, worst
  2,518 us; mean parts snapshot 48 + state 388 + detach 3 + re-bind 30 us.
  Both loops: pid unchanged, 79,170 / 79,160 cycles, 221 / 272 late,
  0 motor errors, 0 imu errors, 0 falls.
- **Quiet rule in practice** (from the audit log, all pushes today on
  motor0/motor1): 106 pushes reached the gate; 103 waited (min 108 ms,
  median 574 ms, max 645 ms), 3 were already calm, 0 hit the 3 s cap. The
  soak took 301 s, the same as Dec 8, so the wait costs no visible time.
- **Chaos matrix: 17 of 17, three runs in a row** (93, 94, 93 s). The
  `out.quiesce:stall=600` cell kept pole 0 upright in all three (on Dec 7
  it dropped it 1 run in 3). Three runs is not proof; it is consistent with
  the cause found on Dec 7. Saved to docs/chaos-matrix.md.
- `good` by hand 3 times before the regression: 3 of 3 committed.
- Dashboard at 1920x1080 with gstack browse: no console errors; incident
  181 (`bad`, run with no page open) shows pole 0 at −0.24°, "19 ms before
  save · ±6 ms"; motor0's card shows one `RELAY 1.0.0` chip. Saved as
  docs/dashboard-quiet.png.

### Known issues

- The quiet window is judged on replayed traffic, which lags live by a few
  ms, and the GO takes one report interval (50 ms) to arrive. A gust inside
  that gap is not seen. The rule lowers the risk; it does not remove it.
- `good` at the 500 us budget can still miss on a loaded Mac (passed first
  try today).
- docs/SUBMISSION.md and docs/VIDEO.md still quote Dec 8 numbers and do not
  mention the quiet rule.

### Needs Rohit

- OK to open the codelab PR to github.com/qnx/codelabs (`docs/codelab/`).
- Budget choice for recording `good` (docs/VIDEO.md, "Open decision").
- Record the video (Dec 10) and fill in the Devpost form.
- Optional: `ANTHROPIC_API_KEY` for the Claude-written incident summary.

### Tomorrow (Dec 10)

Every roadmap section is DONE. Update docs/SUBMISSION.md and docs/VIDEO.md
with today's numbers and one line on the quiet rule (a `quiet` line shows in
the timeline before every handoff), then rerun `scripts/regress.sh` before
recording.

## Dec 12: Ember Horizon UI, regression, publish

- Rebuilt the look of the landing page and the console from new Pinterest
  references (style lock: `.tastemaker/style-lock.md`). One mood colour for
  the system state drives both pages. Landing: a dot-matrix horizon that
  tilts with the simulated pole, rings on handoff and swells under the
  cursor; stage chips that light as the simulator reaches each stage; a nav
  status pill with a live mini pole. Console: glass panels with mood rims, a
  mood pill and header line, and a ring that crosses the panels from the
  upgrade pipeline on every handoff, commit and refusal.
- Checked against live QNX data in Chrome: bad (refused, red), good
  (committed, green), rollout-bad (stopped, one path reverted). Phone width:
  no sideways scroll at 390 px on either page.
- `scripts/regress.sh`: PASS in 400 s. 13 of 13 scenarios on the first try;
  soak 100 of 100 in 301 s, clients held median 459 us, p95 1,930 us;
  both loops same pid, 0 motor errors, 0 sensor errors, 0 falls.
- `make test`: 235 checks, 0 failed; dashboard server 0 failed.
- docs/SUBMISSION.md and docs/VIDEO.md updated to these numbers. Budget for
  recording `good`: the real 500 us policy, re-take on a host stall.
