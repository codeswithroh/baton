#!/bin/sh
# The demo scenarios. Each one pushes a motor driver build onto /dev/motor0
# while the balance loop keeps running on the same file descriptors.
#
#   good    1.0.0 -> 2.0.0 (new feature, new state layout)       committed
#   bad     -> 2.0.1-bad (units bug, would drop the pendulum)    refused in shadow
#   slow    -> 2.0.2-slow (2 ms settle delay per command)        rolled back in watch
#   crash   -> 2.0.3-crash, operator skips shadow                rolled back on crash
#   soak N  N upgrades in a row, alternating 1.0.0 and 2.0.0     all committed
#
# SPDX-License-Identifier: Apache-2.0

D=$(cd "$(dirname "$0")" && pwd)
B="$D/baton"
P=/dev/motor0

case "$1" in
good)  "$B" push $P "$D/motor-2.0.0" ;;
bad)   "$B" push $P "$D/motor-2.0.1-bad" --shadow-ops 5000 --shadow-ms 20000 ;;
slow)  "$B" push $P "$D/motor-2.0.2-slow" --budget-us 500 ;;
crash) "$B" push $P "$D/motor-2.0.3-crash" --no-shadow --watch-ms 15000 ;;   # crashes after 1500 commands
soak)
    n=${2:-20}; i=1; ok=0
    while [ $i -le "$n" ]; do
        if [ $((i % 2)) -eq 1 ]; then v=2.0.0; else v=1.0.0; fi
        echo "=== upgrade $i of $n: -> $v"
        "$B" push $P "$D/motor-$v" --shadow-ops 500 --watch-ms 500 && ok=$((ok + 1))
        i=$((i + 1))
    done
    echo "soak: $ok of $n upgrades committed"
    ;;
*)
    echo "usage: $0 good | bad | slow | crash | soak [N]"
    exit 1
    ;;
esac
