#!/bin/sh
# One command from a cold Mac to the live demo (`make demo`):
#   1. build the QNX binaries if they are missing (Docker build container)
#   2. boot the QNX 8.0 VM if it is not answering (QEMU, headless)
#   3. deploy, sign and set up /data/baton on it
#   4. start the demo on the target (two pendulums, RATE=200 for the
#      emulated VM; set RATE=1000 on KVM or real hardware)
#   5. start the dashboard with its scenario buttons wired to the VM
#   6. open http://localhost:8080
#
# Stop it with: scripts/vm.sh ssh 'slay -f balance plant batond'; and kill the
# dashboard (its pid is printed). SPDX-License-Identifier: Apache-2.0
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
cd "$REPO"
ARCH=aarch64le
RATE=${RATE:-200}
PORT=${DASH_PORT:-8080}

say() { printf '== %s\n' "$*"; }

if [ ! -x "build/$ARCH/baton" ] || [ ! -x "build/$ARCH/motor-2.1.0" ]; then
    say "building QNX binaries (docker/qnx.sh make qnx ARCH=$ARCH)"
    docker info >/dev/null 2>&1 || { open -a Docker; sleep 20; }
    docker/qnx.sh make qnx ARCH=$ARCH
fi

if ! scripts/vm.sh ssh true 2>/dev/null; then
    say "booting the QNX VM (console in vm/qemu.log; about a minute)"
    nohup scripts/run-qemu-mac.sh --headless >/dev/null 2>&1 &
    i=0
    until scripts/vm.sh ssh true 2>/dev/null; do
        i=$((i + 5))
        [ $i -le 240 ] || { echo "the VM did not answer ssh in 240 s; see vm/qemu.log"; exit 1; }
        sleep 5
    done
fi
say "VM is up"

say "deploying to /data/baton"
scripts/vm.sh deploy $ARCH

say "starting the demo on the target (RATE=$RATE)"
scripts/vm.sh ssh "cd /data/baton; RATE=$RATE sh ./demo.sh 10.0.2.2 >/tmp/demo.out 2>&1 &
    sleep 8; ./baton ls"

# replace a dashboard of ours already on the port; refuse to touch anything else
old=$(lsof -tiTCP:"$PORT" -sTCP:LISTEN 2>/dev/null || true)
if [ -n "$old" ]; then
    if ps -o command= -p "$old" | grep -q 'host/dashboard/server.py'; then
        kill "$old"; sleep 1
    else
        echo "port $PORT is used by another program (pid $old); set DASH_PORT"; exit 1
    fi
fi
say "starting the dashboard on http://localhost:$PORT"
nohup python3 host/dashboard/server.py --http "$PORT" --plant 127.0.0.1:7778 \
    --run "scripts/vm.sh ssh 'cd /data/baton; sh ./scenario.sh {}'" \
    >"$REPO/build/dashboard.log" 2>&1 &
echo "dashboard pid $! (log build/dashboard.log)"
sleep 2
curl -sf "http://localhost:$PORT/run" >/dev/null || { echo "dashboard did not start; see build/dashboard.log"; exit 1; }
open "http://localhost:$PORT" 2>/dev/null || true
say "ready: keys 1-6 run scenarios, N nudges, ? lists the rest"
