# Building and running Baton

| | |
|---|---|
| QNX version | QNX SDP 8.0 via QNX Everywhere (free, non-commercial licence) |
| Toolchain | `qcc` from SDP 8.0, GNU make |
| Targets | QEMU x86_64 (from `mkqnximage`), Raspberry Pi 5 (aarch64le) |
| Host tools | Python 3 (dashboard), any C compiler (host tests) |

## 1. Get QNX SDP 8.0

1. Get a QNX 8.0 licence at [qnx.com/getqnx](https://www.qnx.com/getqnx) and deploy it to yourself.
2. Install QNX Software Center, log in with your myQNX account, activate the
   licence, and install **QNX Software Development Platform 8.0** to `~/qnx800`.

SDP 8.0 runs on Ubuntu 22.04/24.04, RHEL 9 or Windows hosts. It does not run
natively on macOS or ARM hosts.

### On macOS (Apple Silicon or Intel)

Use QNX's Docker build environment
([gitlab.com/qnx/projects/docker-mac](https://gitlab.com/qnx/projects/docker-mac),
described in the QNX blog post *How to Use macOS to Develop for QNX 8.0*):

1. In QNX Software Center for macOS, install SDP 8.0 to `~/qnx800`, then add
   **QNX SDP Host Tools (Linux 64-bit)** from *Manage Installation → Available*.
2. Clone the docker-mac repo and run `docker-build-qnx-image.sh`, then
   `docker-create-container.sh`. This gives a running `qnx-build` container
   with your home directory mounted.
3. Build Baton inside it:

```sh
docker exec -it qnx-build bash -lc \
  'source $HOME/qnx800/qnxsdp-env.sh && cd <path-to>/baton && make qnx ARCH=aarch64le'
```

## 2. Build

```sh
source ~/qnx800/qnxsdp-env.sh
make qnx                    # build/x86_64/   for QEMU x86_64
make qnx ARCH=aarch64le     # build/aarch64le/ for Raspberry Pi 5
make test                   # host unit tests, no SDP needed
```

Outputs: `motor-1.0.0`, `motor-2.0.0`, `motor-2.0.1-bad`, `motor-2.0.2-slow`,
`motor-2.0.3-crash`, `imu`, `batond`, `baton`, `plant`, `balance`.

## 3. Get a target

### QEMU on an Apple Silicon Mac (what we use)

Install the extra SDP packages with QNX Software Center's command-line tool
(it reuses your signed-in session):

```sh
CLT="/Applications/QNX Software Center.app/Contents/Eclipse/qnxsoftwarecenter_clt"
"$CLT" -destination ~/qnx800 -installPackage \
  "com.qnx.qnx800.host.linux.x86_64/0.0.1.00135T202311191043L,com.qnx.qnx800.host.mkqnximage/0.0.1.00135T202311191043L"
"$CLT" -destination ~/qnx800 -installPackage \
  "com.qnx.qnx800.target.qemuvirt/0.2.1.00087T202507241124L,com.qnx.qnx800.target.driver.virtio/0.1.0.02005T202411230033L"
brew install qemu
```

Then `make demo` does the rest in one step (build if needed, boot, deploy,
start the demo and the dashboard, open it). By hand:

```sh
docker/qnx.sh make qnx ARCH=aarch64le   # build with qcc in the Linux container
scripts/build-image.sh                  # mkqnximage -> vm/ (adds a VM-only ssh key)
scripts/run-qemu-mac.sh --headless &    # boot; console in vm/qemu.log
scripts/vm.sh deploy                    # copy binaries to /data/baton
scripts/vm.sh ssh 'cd /data/baton; RATE=200 sh ./demo.sh 10.0.2.2'
```

Notes from getting this running:

- Apple's hypervisor (`-accel hvf`) stops in QNX's startup code
  (`hvf_handle_exception: isv`: device registers accessed with instructions
  it can't decode), so the VM runs on QEMU's multi-threaded emulator. That is
  fast enough for a 200 Hz control loop but not 1 kHz, hence `RATE=200`.
  On KVM or real hardware use the default 1000.
- QEMU 11 has no `virt-4.2` machine; `virt-8.2` works.
- OpenSSH in current SDP splits `sshd` into `sshd-session`/`sshd-auth`; the
  image template predates that, so `target/mkqnximage/*.custom` adds them.


### Raspberry Pi 5 (recommended from a Mac)

Flash the QNX Everywhere Raspberry Pi 5 image (see the
[QNX Everywhere documentation](https://www.qnx.com/developers/docs/qnxeverywhere/index.html)),
boot it on your network, and note its IP address.

### QEMU x86_64 (from an Ubuntu host)

```sh
mkdir -p ~/qnx-vm && cd ~/qnx-vm
mkqnximage --type=qemu --arch=x86_64 --build --run
mkqnximage --getip          # the target's address
```

See `mkqnximage --help=brief` for the image options and login details.

## 4. Deploy and run

```sh
make deploy ARCH=aarch64le TARGET=root@<target-ip> TARGET_DIR=/data/baton
```

On the host, start the dashboard. `--plant` is where the Nudge button sends
its command:

```sh
python3 host/dashboard/server.py --plant <target-ip>:7778
```

On the target, as root, start the demo with your host's address as the
dashboard destination:

```sh
/data/baton/demo.sh <host-ip>
/data/baton/scenario.sh good      # committed
/data/baton/scenario.sh bad       # refused in shadow
/data/baton/scenario.sh slow      # rolled back on a budget miss
/data/baton/scenario.sh crash     # standby resumes after a crash
/data/baton/scenario.sh soak 20   # twenty upgrades in a row
/data/baton/scenario.sh replay    # replay the newest incident offline
/data/baton/scenario.sh coverage  # refused: shadow never saw +-25 N
/data/baton/scenario.sh rollout   # both motors, canary first: committed
/data/baton/scenario.sh rollout-bad  # canary commits, motor1 refused, canary reverted
```

The dashboard's scenario buttons need `--run`, a command template with `{}`
for the scenario name (only names from a fixed list are accepted):

```sh
python3 host/dashboard/server.py --plant 127.0.0.1:7778 \
    --run "scripts/vm.sh ssh 'cd /data/baton; sh ./scenario.sh {}'"
```

Refused and rolled-back pushes leave incidents: `baton incidents` lists them,
`baton replay ID [--with BINARY]` replays one. To replay on the Mac, copy the
incident directory over and run `build/host/baton replay DIR [--with VERSION]`
(`make host-tools` builds it with host builds of the demo drivers).

`baton ls` shows who owns each path. `baton log` follows every event.
`slog2info -b batond` shows the audit trail.

### Trust setup

`target/setup.sh` (run once as root) adds group `baton` (may push), user
`batondrv` (drivers drop root to it), `/etc/baton/policy.conf`,
`/etc/baton/trusted/` and `/var/baton` (audit log). Sign builds with a key
only you hold:

```sh
make host-tools                                   # build/host/baton on the Mac or Linux host
build/host/baton keygen build/keys baton-release  # once; keep the .key private
build/host/baton sign build/keys/baton-release.key build/aarch64le/motor-* build/aarch64le/imu
```

Copy each `BINARY.sig` next to its binary and `baton-release.pub` into
`/etc/baton/trusted/`. `scripts/vm.sh deploy` does all of this for the VM.
On the target: `baton verify BINARY`, `baton policy check`,
`baton audit verify`.

### Chaos tests

Fault injection is off unless batond runs with `-F`:

```sh
CHAOS=1 /data/baton/demo.sh <host-ip>
/data/baton/chaos.sh               # 17 cells; writes chaos-matrix.md next to it
```

Each cell is `baton push ... --fault in.<step>:<kill|stall=MS>` (or `out.`),
see the table at the top of `target/chaos.sh`. Results also appear live on
the dashboard.

### Full regression (from the Mac)

With the demo running on the VM (without `CHAOS=1`):

```sh
scripts/regress.sh            # every scenario, then soak 100 (about 7 min)
SOAK=20 scripts/regress.sh    # a shorter soak
```

It prints one row per scenario (expected result, actual result, tries) and
checks that both control loops kept their process with 0 motor and sensor
errors and no falls. `good` and `rollout` get up to 3 tries (`TRIES`),
because a host stall on the emulated VM can make an op miss its budget; the
table shows how many they needed. Exit 0 only if everything passed. Full
output goes to `build/regress.log`.

### Codelab

`make qnx` also builds the codelab's program, `build/<arch>/counter`.
Copy it to the target and follow section 6 of
[codelab/live-upgrade-a-resource-manager.md](codelab/live-upgrade-a-resource-manager.md).

## Troubleshooting

- **`resmgr_attach(/dev/motor0): Operation not permitted`**: run as root.
- **Dashboard shows nothing**: check that UDP 7777 reaches the host from the
  target (firewall). `demo.sh` takes the host IP as its first argument.
- **`batond is not running`**: drivers still work without batond, but
  `baton push` needs it. `demo.sh` starts it first.
