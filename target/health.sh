#!/bin/sh
# Health check for `baton rollout --health`: after a path's new build is
# committed, is the machine it drives still fine? Here: the pendulum that
# motor moves is upright and its control loop is still running.
#
#   BATON_PATH=/dev/motor1 ./health.sh       (baton rollout sets BATON_PATH)
#
# Exit 0 healthy, 1 not. SPDX-License-Identifier: Apache-2.0

p=${BATON_PATH:-$1}
case "$p" in
/dev/motor0) plant=/dev/shmem/plant.stat;  loop=/dev/shmem/balance.stat ;;
/dev/motor1) plant=/dev/shmem/plant1.stat; loop=/dev/shmem/balance1.stat ;;
*) echo "health: no check for $p"; exit 0 ;;
esac
read fallen th x worst falls <"$plant" || { echo "health: $plant unreadable"; exit 1; }
read pid rest <"$loop" || { echo "health: $loop unreadable"; exit 1; }
if [ "$fallen" != 0 ]; then
    echo "health: $p: the pendulum is down (angle $th rad)"; exit 1
fi
if ! kill -0 "$pid" 2>/dev/null; then
    echo "health: $p: its control loop (pid $pid) is gone"; exit 1
fi
echo "health: $p ok (angle $th rad, loop pid $pid)"
