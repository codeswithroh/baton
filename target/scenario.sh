#!/bin/sh
# The demo scenarios. Each one pushes a motor driver build onto /dev/motor0
# while the balance loop keeps running on the same file descriptors.
#
#   good    1.0.0 -> 2.0.0 (new feature, new state layout)       committed
#   bad     -> 2.0.1-bad (units bug, would drop the pendulum)    refused in shadow
#   slow    -> 2.0.2-slow (2 ms settle delay per command)        rolled back in watch
#   crash   -> 2.0.3-crash, operator skips shadow                rolled back on crash
#   soak N  N upgrades in a row, alternating 1.0.0 and 2.0.0     all committed,
#           then hold-time statistics and what the client saw
#
# SPDX-License-Identifier: Apache-2.0

D=$(cd "$(dirname "$0")" && pwd)
B="$D/baton"
P=/dev/motor0

case "$1" in
good)  "$B" push $P "$D/motor-2.0.0" ;;
bad)   "$B" push $P "$D/motor-2.0.1-bad" --shadow-ops 5000 --shadow-ms 20000 ;;
slow)  "$B" push $P "$D/motor-2.0.2-slow" --budget-us 500 ;;
crash) # crashes after 1500 commands; a loose budget so the crash, not an
       # emulator timing spike, is what ends the watch window
       "$B" push $P "$D/motor-2.0.3-crash" --no-shadow --watch-ms 15000 --budget-us 5000 ;;
soak)
    # N upgrades back to back; then the clients-held time per handoff
    # (median, 95th percentile, worst) and what the balance loop saw.
    n=${2:-20}; i=1; ok=0
    log=/tmp/soak.$$
    : >"$log"
    b0=$(cat /dev/shmem/balance.stat 2>/dev/null)
    t0=$(date +%s)
    while [ $i -le "$n" ]; do
        if [ "$("$B" ls | awk -v p=$P '$1 == p && $5 == "owner" { print $3 }')" = 2.0.0 ]; then
            v=1.0.0; else v=2.0.0; fi
        echo "=== upgrade $i of $n: -> $v"
        "$B" push $P "$D/motor-$v" --shadow-ops 300 --watch-ms 500 --budget-us 5000 \
            >"$log.one" 2>&1
        cat "$log.one" >>"$log"
        if tail -1 "$log.one" | grep -q 'result: committed'; then
            ok=$((ok + 1))
            grep -E 'cutover:' "$log.one"
        else
            echo "---- upgrade $i was not committed:"
            cat "$log.one"
            echo "----"
        fi
        i=$((i + 1))
    done
    b1=$(cat /dev/shmem/balance.stat 2>/dev/null)
    echo
    echo "soak: $ok of $n upgrades committed in $(( $(date +%s) - t0 )) s"
    grep 'cutover:' "$log" | grep -o 'clients held [0-9]* us' | awk '{ print $3 }' | sort -n | awk '
        { v[NR] = $1; s += $1 }
        END { if (NR) printf "clients held per handoff: median %d us, p95 %d us, worst %d us (%d handoffs)\n",
              v[int((NR + 1) / 2)], v[int(NR * 0.95 + 0.999)], v[NR], NR }'
    grep -o 'snapshot [0-9]* + state [0-9]* + detach [0-9]* + re-bind [0-9]*' "$log" | awk '
        { a += $2; b += $5; c += $8; d += $11; n++ }
        END { if (n) printf "mean parts: snapshot %d, state %d, detach %d, re-bind %d us\n",
              a / n, b / n, c / n, d / n }'
    if [ -n "$b0" ] && [ -n "$b1" ]; then
        echo "$b0 $b1" | awk '{ printf "balance loop: %d cycles, %d late, %d motor errors, %d imu errors, same pid: %s\n",
            $9 - $2, $10 - $3, $13 - $6, $12 - $5, ($1 == $8) ? "yes" : "NO" }'
    fi
    rm -f "$log" "$log.one"
    [ "$ok" = "$n" ]
    ;;
*)
    echo "usage: $0 good | bad | slow | crash | soak [N]"
    exit 1
    ;;
esac
