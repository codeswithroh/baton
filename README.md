# Baton

**Hand a running QNX driver to its new version without missing a deadline.**

Baton is live upgrade for QNX 8.0 resource-manager drivers. A new build of a
driver starts next to the running one, proves itself against the live
traffic, takes over the driver's state, its open connections and its
pathname, and is watched until it has earned its place. If it misbehaves,
the old build takes everything back. The applications using the driver keep
their file descriptors the whole time and never notice.

What a push looks like (the timings here are only illustrative):

```
$ baton push /dev/motor0 ./motor-2.0.0
     4.120  push 1.0.0 -> /dev/motor0: started /baton/motor-2.0.0 (pid 286753)
     4.131  2.0.0 (abi 2) is up; replaying live traffic from 1.0.0
     6.140  shadow clean: 2000 ops replayed, 0 diverged; handing over
     6.141  cutover: 2.0.0 owns /dev/motor0; 1 connection(s) moved; clients held ... us
     6.141  watching 2.0.0 for 5000 ms (budget 500 us per op); 1.0.0 on standby
    11.150  committed: 2.0.0 is live on /dev/motor0 (0 budget misses in 5000 ms watch)
result: committed
```

## Why this matters

Software-defined vehicles get over-the-air updates, but a driver update still
means a reboot, so the car has to be parked first. An infusion pump or a
surgical robot can't reboot mid-procedure, so known driver bugs wait for a
maintenance window. A factory line stops for every driver fix.

On a monolithic kernel there is no clean way around this: the driver lives in
the kernel, and kernel live-patching swaps individual functions without moving
any driver state. On QNX a driver is an ordinary process behind a pathname,
reached by message passing. Baton turns that architecture into a product
feature: **planned replacement of a driver with its state intact and no gap in
service.** QNX's existing high-availability tools (HAM, client recovery)
restart a driver after it dies and lose its state. Baton covers the other
case, and the two fit together.

## How it works

```
 balance (1 kHz)          motor 1.0.0                     motor 2.0.0            batond
 ---------------          -----------                     -----------            ------
 fd = open(/dev/motor0) ─▶ PRIMARY
                                                                                  baton push
                                                         spawned --takeover ◀───  posix_spawn
                           BM_SHADOW_BEGIN ◀──────────── snapshot + shm ring
 write(fd) ──────────────▶ serve + record op,             replay every op on a
                           every register read/write ──▶  shadow copy; compare  ─▶ SHADOW_REPORT
                                                                                   GO / ABORT
                           BM_QUIESCE ◀───────────────── (GO)
                           hold clients, export state
                           BM_STATE ─────────────────────▶ import, resmgr_attach()
                                                            same path (newest wins)
                           open(/dev/motor0)+ADOPT(id) ──▶ (resolves to 2.0.0)
                           STANDBY: relay ◀──────────────  reply
 write(fd) ──────────────▶ relay ─────────────────────────▶ serve, time vs budget ─▶ BP_VIOLATION
                                                                                   (pulse)
                           BM_TAKEBACK / BM_RESUME ◀───────────────────────────────  rollback
                           BM_RETIRE ◀─────────────────────────────────────────────  or commit
```

1. **Shadow.** The running build records every op it serves, including every
   register access, into a lock-free ring in shared memory. The new build
   replays them on a private copy of the state: register reads come from the
   record, and register writes and replies are compared. One difference vetoes
   the upgrade, and the first one is reported down to the register and value.
2. **Handoff.** Inside a single message handler the old build stops serving,
   exports its state as tag-length-value records (so a newer build can read
   an older layout), and sends it to the new build. The new build registers
   the same pathname. Plain registrations of one path resolve newest first, so
   from then on every `open()` reaches the new build. `_RESMGR_FLAG_BEFORE`
   would be the wrong tool: those registrations resolve oldest first. Clients
   block in the old build for that window and are then served.
3. **Relay.** Clients that opened the old build keep their fd. The old build
   opens the path again (now resolving to the new build), re-binds each
   connection with `DCMD_BATON_ADOPT`, and forwards messages from then on.
   Priority inheritance carries through both hops. Chains never grow: a relay
   whose target hands off again gets `ESTALE` and re-binds to the newest owner.
4. **Watch.** The new build times each op against a budget and sends a pulse to
   batond on a miss. The old build stays on standby. A budget miss triggers a
   live take-back that moves state, connections and pathname back. A crash
   triggers a resume from the state saved at cutover.
5. **Commit.** After the watch window the old build retires. It unmaps the
   hardware and relays until its last client closes, then exits.

If the *running* build dies while it is being shadowed or during the handoff,
the incoming build already holds an exact copy of its state, rebuilt by
replaying every op it served. batond tells it to **promote** itself from that
copy, and relayed clients re-bind to it without an error. A build that hangs
during the handoff is killed after 500 ms, which releases the other side.

## Demo scenarios

The demo has a simulated cart-pole: `plant` exposes its sensors and its force
actuator as device registers in shared memory, exactly where a board exposes
MMIO. `imu` and `motor` are Baton drivers for those registers. `balance` is a
plain 1 kHz control loop that keeps the pendulum upright and counts its own
late cycles.

| scenario | build | what happens |
|---|---|---|
| `good` | 2.0.0: adds a slew limiter and a new state field (abi 1 → 2) | shadow clean, cutover, committed |
| `bad` | 2.0.1-bad: clamps in centinewtons, which would drop the pendulum | **refused in shadow** at the first wrong register write; 1.0.0 never stops |
| `slow` | 2.0.2-slow: 2 ms "settle" wait per command (same behaviour, wrong timing) | passes shadow, misses the budget in watch, **rolled back live** |
| `crash` | 2.0.3-crash, pushed with `--no-shadow` | crashes during watch, **standby resumes** |
| `soak N` | alternating 1.0.0 and 2.0.0, N times | every upgrade committed while the loop runs; prints hold-time statistics |
| `unsigned` | 2.0.0 copied without its signature | **refused** before it is started |
| `tampered` | signed 2.0.0 with one byte appended | **refused**: sha256 no longer matches the signature |
| `noshadow` | `--no-shadow` on `/dev/imu0` | **refused** by the policy for that path |
| `intruder` | a push by `qnxuser`, not in group `baton` | **refused** |
| `audit` | walks the audit chain, then an edited and a shortened copy | intact; both copies reported broken |
| `replay` | the newest incident, replayed with the build that was pushed, then with 2.0.0 | same divergence, offline; 2.0.0 clean |
| `coverage` | 2.0.0 with `--cover FORCE=-25..25` (the motor's limit is 20 N) | **refused**: shadow never saw forces that large |

## Trust

A build has to pass four checks before it gets near the device.

1. **Signed builds.** `baton sign KEY BINARY` writes `BINARY.sig` (Ed25519,
   libcrypto from the SDP). batond checks it against the keys in
   `/etc/baton/trusted/` before the binary is started. If anyone but root
   could change the file after the check, batond starts a private copy of
   the exact bytes it checked.
2. **Policy.** `/etc/baton/policy.conf` sets, per path: who may push, whether
   a signature is required, the minimum shadow ops and watch time, the
   loosest budget, whether shadow may be skipped, and which user the driver
   must run as. A policy file batond cannot parse refuses every push.
   `baton policy check` prints the effective rules.
3. **Least privilege.** Drivers map the device as root, then drop to
   `batondrv` and keep only `PATHSPACE` (and `MEM_PHYS` for `--phys`) via
   `procmgr_ability()`, locked. batond kills an incoming build that does not
   run as the policy's user. Drivers accept control messages only from root
   (batond) and their own user. `baton push` and `baton note` are allowed
   only for root and group `baton` (`ConnectClientInfoExt` credentials).
4. **Tamper-evident audit log.** Every batond event, refusals included, is a
   record in `/var/baton/audit.log` that carries the SHA-256 of the previous
   one. `baton audit verify` walks the chain and compares its end with the
   head batond holds in memory, so an edit, an insert, a deletion or a cut
   end is reported with the line. slog2 keeps each record's hash too.

## When an upgrade fails

A refused or rolled-back push explains itself.

1. **Flight recorder.** While a new build shadows, it keeps the snapshot it
   started from and every op it replayed (bounded: every 1,024 ops it folds
   what it has into a checkpoint of its own state). When batond refuses or
   rolls it back, the build sends the recording to batond, which saves an
   incident in `/var/baton/incidents/<id>/`: `incident.txt`, the push's
   timeline and `recording.bin`. Drivers need no file system rights for it.
2. **Replay.** `baton replay 12` runs the pushed build against the recording
   (`BINARY --replay DIR`: no device, no root) and stops at the same op with
   the same divergence. `--with motor-2.0.0` replays a fix against the same
   traffic. The recording is the same bytes on every host, so
   `build/host/baton replay DIR` does it on a Mac with host builds of the
   driver. Replay also counts busy-waits, so it shows why 2.0.2-slow missed
   its budget: 2,000 us of waiting in every write.
3. **Engineering units.** A driver can describe its registers and devctls
   (`regs`, `cmds`, `write_as` in `baton_driver_t`). Divergences then read
   "command 21.903 N; FORCE: live wrote 20 N, 2.0.1-bad wrote 2 N", not
   "reg 0x04: live 0x4e20, new 0x7d0".
4. **Shadow coverage.** Shadow is only as good as the traffic it sees. Each
   report says which operations and devctls the traffic exercised and the
   range each described register was written with or read as. The policy
   (`cover-range FORCE -2 2`, `min-coverage 50`) or a push
   (`--cover FORCE=-25..25`) can require more: batond keeps shadowing until
   the traffic gets there, and refuses the build if it never does ("shadow
   saw FORCE from -20 to 2.64 N, needs -25 to 25 N"). It also warns when a
   new build busy-waits longer than the watch budget, before the watch.
5. **Incident report.** The dashboard turns the newest incident into one
   screen: what diverged in engineering units, on which op, the pendulum's
   angle at that moment, the decision, the timeline and a short summary.
   With `ANTHROPIC_API_KEY` set on the host, Claude writes the summary from
   the incident's fields; otherwise a template does. `baton incidents` lists
   them on the target.

![Incident report](docs/dashboard-incident.png)

## Proven against faults

`target/chaos.sh` breaks a live upgrade at every protocol step: it kills or
stalls the new build or the running build during shadow, at the handoff,
while state is in flight, while clients are re-bound, after cutover and in
the watch window. Each of the 17 cells must end with exactly one owner, the
right build serving, nothing left behind, the same client process still
running and the pendulum up. Latest run on QNX 8.0: **17 of 17 pass**. Every
`in.*` cell costs the client nothing; an `out.*` kill costs a few errors when
the killed process held the client's connection
([docs/chaos-matrix.md](docs/chaos-matrix.md)).

![Late-cycle attribution and the chaos matrix on the dashboard](docs/dashboard-chaos.png)

## Build and run

**QNX version:** QNX SDP 8.0 (QNX Everywhere, non-commercial)
**Targets:** QEMU x86_64 or aarch64le; Raspberry Pi 5 (aarch64le)
**Toolchain:** `qcc` from SDP 8.0 (`-Vgcc_ntox86_64` / `-Vgcc_ntoaarch64le`), GNU make

```sh
source ~/qnx800/qnxsdp-env.sh
make qnx                       # x86_64 QEMU target
make qnx ARCH=aarch64le        # Raspberry Pi 5 / aarch64 QEMU
make deploy TARGET=root@<target-ip> TARGET_DIR=/data/baton
```

On the target, as root (the drivers attach under `/dev`):

```sh
/data/baton/demo.sh <host-ip>        # 10.0.2.2 from QEMU user networking
/data/baton/scenario.sh good
/data/baton/scenario.sh bad
/data/baton/scenario.sh slow
/data/baton/scenario.sh crash
/data/baton/scenario.sh soak 20
/data/baton/scenario.sh unsigned     # and tampered, noshadow, intruder, audit
```

First run `/data/baton/setup.sh` once (users `batondrv` and group `baton`,
`/etc/baton/policy.conf`, trusted keys). `scripts/vm.sh deploy` signs the
builds and does this for the QEMU VM.

On the host:

```sh
python3 host/dashboard/server.py     # http://localhost:8080
```

Host tests for the portable half (state encoding, shadow ring, record and
replay, the control loop) need no QNX SDP:

```sh
make test
```

See [docs/BUILD.md](docs/BUILD.md) for setting up SDP 8.0 on macOS (Docker)
or Linux, and for QEMU and Raspberry Pi 5 targets.

## Where QNX is used

| file | QNX mechanism |
|---|---|
| `lib/qnx_resmgr.c` `path_attach()` | `resmgr_attach()` of an already-served path: the newest plain registration resolves first, so the new build takes every new `open()` |
| `lib/qnx_resmgr.c` `ocb_calloc()`, `io_read/write/devctl()` | custom OCBs via `iofunc_mount_t`, `iofunc_*_verify`, `resmgr_msgread`, `MsgReply(v)` |
| `lib/qnx_resmgr.c` `on_quiesce()`, `on_state()`, `pull_from()` | handoff over native `MsgSend`/`MsgSendv`/`MsgRead`, `name_attach`/`name_open`, `message_attach` on the resmgr's dispatch |
| `lib/qnx_resmgr.c` `relay_*()`, `adopt_locked()` | relaying through the pathname space, connection adoption with a private `devctl` |
| `lib/qnx_resmgr.c` `watch_check()` | `ClockCycles()` budget checks, handed to a reporter thread that tells batond (the client's op never waits) |
| `lib/qnx_resmgr.c` `drop_privileges()`, `sender_ok()` | `procmgr_ability()` (keep `PATHSPACE`, lock the rest), `setuid`; `ConnectClientInfoExt` on control messages |
| `lib/trust_ossl.c` | Ed25519 with the SDP's `libcrypto` |
| `lib/qnx_resmgr.c` `dev_map()` | `mmap_device_memory()` for real registers, `shm_open` for the simulated board |
| `batond/batond.c` | single-threaded `MsgReceive` loop, deferred replies, timer and child-exit pulses, `_PULSE_CODE_DISCONNECT` to notice any driver dying, `ConnectClientInfoExt` (push group, driver uid), `TimerTimeout`, `posix_spawn`, hash-chained audit log mirrored to **slog2** |
| `lib/qnx_resmgr.c` `pull_from()`, `on_done()` | handoff requested asynchronously (accept, then `BM_DONE`) so neither build is ever reply-blocked on the other while the other is reply-blocked on it: either can be killed at any step |
| `apps/balance/balance.c` | `SCHED_FIFO` loop driven by a timer pulse, `ClockCycles` deadlines |

## What the numbers mean

Every count Baton shows is about Baton or the demo's own software: ops
replayed by the shadow, divergences, the time *our* driver held its clients
during a handoff, budget misses of *our* driver, and late cycles of *our*
control loop. None of it measures QNX itself or compares it with another OS.

## Limits

- Driver ops must be deterministic in their state, input and register reads.
  Interrupt-driven state needs an export hook. That is planned and not done.
- Clients keep the old build's credentials when relayed, and a relay costs one
  extra message hop until the client reopens the path.
- One upgrade per path at a time; thread pools assume a handful of concurrent
  clients per driver.
- No secpol policy ships yet: drivers drop root with `procmgr_ability()`,
  but the image is built with `--secpol=no`. `plant`, `balance` and batond
  run as root.
- The private signing key for the demo lives in `build/keys/` on the build
  host. A real deployment keeps it off the build machine.
- Coverage counts operations and register value ranges, not code paths:
  it cannot tell which branch of a new build the traffic reached.
- An incident is written only for a build that started. Pushes refused
  before that (signature, policy) are in the audit log instead. A build
  pushed with `--no-shadow` leaves an incident without a recording.
- Incidents live in `/var/baton/incidents` (root only); the newest 32 are kept.
- If the process a client's connection lives in is killed outright (not
  upgraded), that client must reopen the device, as after any driver crash.

## License

Apache-2.0. See [LICENSE](LICENSE).
