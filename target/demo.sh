#!/bin/sh
# Start the Baton demo on a QNX 8.0 target (run as root: the drivers attach
# under /dev). Telemetry goes to the host dashboard over UDP.
#
#   ./demo.sh [HOST_IP]      default 10.0.2.2, the host as seen from QEMU
#   RATE=200 ./demo.sh       control rate in Hz (default 1000); use a lower
#                            rate on an emulated (TCG) target
#   CHAOS=1 ./demo.sh        allow fault injection, for ./chaos.sh
#
# SPDX-License-Identifier: Apache-2.0

D=$(cd "$(dirname "$0")" && pwd)
HOST=${1:-10.0.2.2}
T="$HOST:7777"
RATE=${RATE:-1000}
GUST=${GUST:-3}            # seconds between wind gusts; 0 = calm

if ! grep -q '^batondrv:' /etc/passwd || [ ! -f /etc/baton/policy.conf ]; then
    echo "run $D/setup.sh first (users, policy, trusted keys)"; exit 1
fi

slay -f batond plant imu balance motor-1.0.0 motor-2.0.0 motor-2.0.1-bad \
     motor-2.0.2-slow motor-2.0.3-crash 2>/dev/null

if [ "${CHAOS:-0}" = 1 ]; then F=-F; else F=; fi
rm -f /dev/shmem/balance.stat /dev/shmem/plant.stat
"$D/batond" -t "$T" $F &
sleep 1
"$D/plant" -t "$T" -l 7778 -r "$RATE" -g "$GUST" &
sleep 1
# the drivers map the device as root, then drop to batondrv (policy run-as)
"$D/imu"         --path /dev/imu0   --shm /baton_plant --offset 0x00 --size 0x30 --user batondrv &
"$D/motor-1.0.0" --path /dev/motor0 --shm /baton_plant --offset 0x40 --size 0x10 --user batondrv &
sleep 1
"$D/balance" -t "$T" -r "$RATE" &
sleep 1
"$D/baton" ls
echo
echo "pendulum is balancing. try:  $D/scenario.sh good | bad | slow | crash | soak"
echo "trust:                       $D/scenario.sh unsigned | tampered | noshadow | intruder | audit"
echo "incidents:                   $D/scenario.sh replay | coverage;  $D/baton incidents"
[ -n "$F" ] && echo "fault injection is on: $D/chaos.sh"
