# Baton build plan: Dec 4 – Dec 9, 2026

Daily commits: allowed (local only, never pushed; approved by Rohit on Dec 4)

Deadline: **Tue Dec 15, 2:00 PM ET**. The video is recorded and the form
filled from Dec 10. One day of work per section below; a daily agent takes
the first section not marked `DONE`, finishes it, verifies it on the QNX VM,
marks it `DONE`, and writes what it did to `docs/DAILY-LOG.md`.

All UI follows `.tastemaker/style-lock.md` (graphite instrument look, rebuilt
Dec 4): the console is `host/dashboard/index.html`, the landing page is
`host/site/index.html` (served at `/site`). New panels reuse its tokens.

The bar for every feature: it works on real QNX 8.0 in the VM, it is visible
in the dashboard or the CLI, it has a host test where the logic is portable,
and it would make a judge say "I didn't expect that".

Rule from the hackathon licence: report numbers about Baton only. No
benchmarks or comparisons of QNX itself.

---

## Day 1 (Dec 4): Prove it can't be broken — DONE

Done as planned; see docs/DAILY-LOG.md. Changed from the plan: the hold
time was cut by fixing what actually cost time (pool growth on the first
message, ring unmap inside the hold), not only by moving work out of it.

1. **Chaos matrix.** A fault-injection hook (`BATON_FAULT=<phase>:<action>`,
   compiled into every build, inert unless set) that kills or stalls the
   incoming or outgoing driver at every protocol step: during shadow, after
   SHADOW_REPORT, mid-QUIESCE, after BM_STATE, during relay adopt, during
   watch, during commit. `target/chaos.sh` runs every cell and checks the
   invariant afterwards: exactly one owner of `/dev/motor0`, the balance loop
   still running on its original fds, motor errors stayed at 0 (or the
   bounded number the phase allows), pendulum upright. Output: a matrix with
   a pass mark per cell, saved to `docs/chaos-matrix.md` and shown on the
   dashboard. Fix every cell that fails.
2. **Soak.** `scenario.sh soak 100`: 100 back-to-back upgrades, all
   committed, 0 client errors. Record the result.
3. **Late-cycle attribution.** batond tells the dashboard when each handoff
   window opens and closes; the dashboard splits late cycles into "during an
   upgrade" and "baseline", and shades handoff windows on the timeline.
4. **Shorter hold.** Measure where the clients-held time goes (export, state
   send, detach, adopt) and cut it. Show the breakdown in `baton push` output.

## Day 2 (Dec 5): Enterprise trust — DONE

Done; see docs/DAILY-LOG.md. Cut: the secpol policy for the image (the VM
image is built with `--secpol=no`; switching it on needs a policy for every
system process and an image rebuild, too risky to verify in a day). Drivers
drop root with `procmgr_ability()` instead, which is what secpol builds on.

0. **Investigate first:** during the UI check on Dec 4 the balance loop's I/O
   error count went from 12 to 13 while running good, bad and slow once each
   (same balance process that ran the chaos matrix). Find which step produced
   it and fix it; the claim is 0 client errors.

1. **Signed builds.** `baton sign` (host or target) signs a driver binary
   with Ed25519 (libcrypto from the SDP). batond refuses any push whose
   signature doesn't verify against the keys in `/etc/baton/trusted/`, before
   the binary is ever spawned. Scenario: `scenario.sh unsigned` → refused.
2. **Tamper-evident audit log.** Each batond event carries the SHA-256 of the
   previous one. `baton audit verify` walks the chain; editing any record
   breaks it. Mirror to slog2 as today.
3. **Least privilege.** Drivers run as a non-root user with only the
   `procmgr_ability` abilities they need (pathspace, mem_phys, …); a secpol
   policy for the image. `baton push` is allowed only for clients in group
   `baton` (checked with `ConnectClientInfoExt` credentials).
4. **Upgrade policy file.** `/etc/baton/policy.conf` per path: minimum shadow
   ops, watch window, budget, who may push, whether `--no-shadow` is allowed
   at all (a safety-critical path can forbid it).

## Day 3 (Dec 6): Make failures explain themselves — DONE

Done; see docs/DAILY-LOG.md. Changed from the plan: incidents live in
`/var/baton/incidents/<id>/` (batond's root-only state directory), not
`/data/baton/incidents`, and batond writes them, so drivers need no file
system rights. Coverage is by operation and register value range, not by
code path (Baton cannot see which branch of a build the traffic reached).

1. **Flight recorder.** Every refused or rolled-back push saves the shadow
   ring, snapshot and divergence to `/data/baton/incidents/<id>/`.
   `baton replay <incident>` (runs on the Mac too) re-runs the new build's
   ops against the recording and reproduces the exact divergence offline.
2. **Shadow coverage.** Track which devctls and register offsets the live
   traffic exercised and which value ranges it covered. `baton push` reports
   coverage and refuses below the policy's threshold ("shadow saw forces only
   up to 2 N; this build changes the clamp path, which shadow never
   reached"). This answers the obvious judge question about shadow testing.
3. **Incident report.** The dashboard turns an incident into a one-screen
   report: what diverged, in engineering units, on which write, at what
   pendulum angle, with the decision and the timeline. A Claude-written
   plain-language summary when `ANTHROPIC_API_KEY` is set on the host;
   a template summary otherwise.

## Day 4 (Dec 7): Fleet and the show — DONE

Done; see docs/DAILY-LOG.md. Changed from the plan: two pendulums (each
with its own IMU, motor and loop), not one plant with two actuators, so a
fleet member can differ (12 N vs 20 N). The rollout runs in the CLI, not in
batond (every step is still an audit note); a CLI killed outright can leave
the fleet mixed.

1. **Staged rollout.** Two motors (`/dev/motor0`, `/dev/motor1`, a
   two-actuator plant or two pendulums) plus the IMU. `baton rollout` upgrades
   one canary first, watches it, then the rest; stops and rolls back the lot
   on any failure. Dashboard fleet view.
2. **Dashboard design pass.** Video-ready at 1920×1080, a clear story order
   (plant → drivers → the upgrade stepper → the verdict), smooth animation of
   the handoff, scenario buttons that drive the target, keyboard shortcuts for
   recording.
3. **One-command demo.** `make demo` boots the VM if needed, deploys,
   starts the dashboard and opens it.

## Day 5 (Dec 8): Ship quality — DONE

Done; see docs/DAILY-LOG.md. Nothing cut. The codelab PR is not opened
(needs Rohit's OK). Changed from the plan: the codelab's snippets now come
from one complete program, `docs/codelab/counter/counter.c`, which `make qnx`
builds and `make test` checks the snippets against; the regression is a
script (`scripts/regress.sh`) so Dec 9 can rerun it in one command.

1. Full regression on QNX: every scenario, chaos matrix, soak 100.
2. Codelab: every snippet compiles with qcc and runs in the VM; ready as a PR
   to github.com/qnx/codelabs (opening it needs Rohit's OK).
3. README with a hero image, an architecture diagram and a 60-second
   quickstart; `docs/SUBMISSION.md` updated with the final numbers.
4. Video shot list in `docs/VIDEO.md`: every scene, the command or click, what
   to say, and how long.

## Dec 9: buffer — DONE

Day 5's regression found nothing to fix, so the day went to the three open
items: the quiet-moment handoff rule (policy `quiet`), the incident's pole
angle without the page open, and one chip for relay builds on the fleet
cards. Nothing cut; see docs/DAILY-LOG.md.
