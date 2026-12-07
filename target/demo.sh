#!/bin/sh
# Start the Baton demo on a QNX 8.0 target (run as root: the drivers attach
# under /dev). Telemetry goes to the host dashboard over UDP.
#
#   ./demo.sh [HOST_IP]      default 10.0.2.2, the host as seen from QEMU
#   RATE=200 ./demo.sh       control rate in Hz (default 1000); use a lower
#                            rate on an emulated (TCG) target
#   CHAOS=1 ./demo.sh        allow fault injection, for ./chaos.sh
#   POLES=1 ./demo.sh        one pendulum only (default 2: the second one,
#                            on /dev/imu1 + /dev/motor1 with a 12 N limit, is
#                            the fleet for ./scenario.sh rollout)
#
# SPDX-License-Identifier: Apache-2.0

D=$(cd "$(dirname "$0")" && pwd)
HOST=${1:-10.0.2.2}
T="$HOST:7777"
RATE=${RATE:-1000}
GUST=${GUST:-3}            # seconds between wind gusts; 0 = calm
POLES=${POLES:-2}

if ! grep -q '^batondrv:' /etc/passwd || [ ! -f /etc/baton/policy.conf ]; then
    echo "run $D/setup.sh first (users, policy, trusted keys)"; exit 1
fi

slay -f batond plant imu balance motor-1.0.0 motor-2.0.0 motor-2.0.1-bad \
     motor-2.0.2-slow motor-2.0.3-crash motor-2.1.0 2>/dev/null

if [ "${CHAOS:-0}" = 1 ]; then F=-F; else F=; fi
rm -f /dev/shmem/balance.stat /dev/shmem/plant.stat /dev/shmem/balance1.stat /dev/shmem/plant1.stat
"$D/batond" -t "$T" $F &
sleep 1
"$D/plant" -t "$T" -l 7778 -r "$RATE" -g "$GUST" -n "$POLES" &
sleep 1
# the drivers map the device as root, then drop to batondrv (policy run-as)
"$D/imu"         --path /dev/imu0   --shm /baton_plant --offset 0x00 --size 0x30 --user batondrv &
"$D/motor-1.0.0" --path /dev/motor0 --shm /baton_plant --offset 0x40 --size 0x10 --user batondrv &
if [ "$POLES" = 2 ]; then
    # the second pendulum: its own sensor and a smaller motor (the same builds)
    "$D/imu"         --path /dev/imu1   --shm /baton_plant --offset 0x80 --size 0x30 --user batondrv &
    "$D/motor-1.0.0" --path /dev/motor1 --shm /baton_plant --offset 0xc0 --size 0x10 --user batondrv &
fi
sleep 1
"$D/balance" -t "$T" -r "$RATE" &
# its loop sets the 12 N limit when it opens the motor; that limit is driver
# state, and the rollout demo's 2.1.0 loses it in migration
[ "$POLES" = 2 ] && "$D/balance" -t "$T" -r "$RATE" -i /dev/imu1 -m /dev/motor1 -k 1 -L 12000 &
sleep 1
"$D/baton" ls
echo
echo "pendulum is balancing. try:  $D/scenario.sh good | bad | slow | crash | soak"
echo "trust:                       $D/scenario.sh unsigned | tampered | noshadow | intruder | audit"
echo "incidents:                   $D/scenario.sh replay | coverage;  $D/baton incidents"
[ "$POLES" = 2 ] && echo "fleet:                       $D/scenario.sh rollout | rollout-bad"
[ -n "$F" ] && echo "fault injection is on: $D/chaos.sh"
