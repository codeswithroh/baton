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
# Trust (policy in /etc/baton/policy.conf, keys in /etc/baton/trusted):
#   unsigned  a build with no signature                          refused, never started
#   tampered  a signed build with one byte added afterwards      refused, never started
#   noshadow  skip shadow on /dev/imu0, which the policy forbids refused
#   intruder  qnxuser (not in group baton) pushes                refused
#   audit     verify the audit chain; then show that an edited
#             copy and a shortened copy are both caught
#
# A fleet (demo.sh starts two pendulums: /dev/motor0 20 N, /dev/motor1 12 N):
#   rollout      2.0.0 (or back to 1.0.0) on both motors: canary
#                /dev/motor0 first, watched 5 s, then /dev/motor1   committed on 2 paths
#   rollout-bad  2.1.0, whose state migration drops a non-default force
#                limit: the canary (20 N, the default) commits,
#                /dev/motor1 (12 N) is refused in shadow, and the
#                canary is pushed back to the build it ran before   stopped; 1 reverted
#
# Failures explain themselves:
#   replay    replay the newest divergence incident with the build that was pushed
#             (same divergence, offline), then with 2.0.0 (clean)
#   coverage  push 2.0.0 asking shadow to see forces of +-25 N; the motor's
#             limit is 20 N, so it never does                   refused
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
replay)
    # the newest incident with a divergence (a refusal in shadow)
    id=$(for i in $(ls /var/baton/incidents 2>/dev/null | sort -rn); do
        grep -q '^op: ' /var/baton/incidents/$i/incident.txt 2>/dev/null && { echo $i; break; }
    done)
    [ -n "$id" ] || { echo "no incident with a divergence yet: run 'bad' first"; exit 1; }
    "$B" replay "$id"
    echo
    echo "the same recording, replayed with 2.0.0:"
    "$B" replay "$id" --with "$D/motor-2.0.0"
    ;;
coverage)
    "$B" push $P "$D/motor-2.0.0" --cover FORCE=-25..25 --shadow-ops 300 --shadow-ms 4000
    ;;
rollout|rollout-bad)
    # 2000 us per op, not the policy's 500: the emulated (TCG) VM has single
    # ops of 0.5-1 ms with no driver cause (see docs/DAILY-LOG.md, Dec 6), and
    # a canary watched for 5 s would trip on them. Within the policy's 5000.
    if [ "$1" = rollout-bad ]; then
        v=2.1.0
    elif [ "$("$B" ls | awk '$1 == "/dev/motor0" && $5 == "owner" { print $3 }')" = 2.0.0 ]; then
        v=1.0.0
    else
        v=2.0.0
    fi
    "$B" rollout "$D/motor-$v" /dev/motor0 /dev/motor1 --canary 1 --bake-ms 5000 \
        --budget-us 2000 --health "$D/health.sh"
    ;;
unsigned)
    t=/tmp/baton-unsigned; rm -rf $t; mkdir -p $t
    cp "$D/motor-2.0.0" $t/motor-2.0.0            # the binary without its .sig
    "$B" push $P $t/motor-2.0.0
    ;;
tampered)
    t=/tmp/baton-tampered; rm -rf $t; mkdir -p $t
    cp "$D/motor-2.0.0" "$D/motor-2.0.0.sig" $t/
    printf 'x' >>$t/motor-2.0.0                      # one byte after signing
    "$B" push $P $t/motor-2.0.0
    ;;
noshadow)
    "$B" push /dev/imu0 "$D/imu" --no-shadow
    ;;
intruder)
    echo "as qnxuser (uid $(id -u qnxuser), not in group baton):"
    on -u qnxuser "$B" push $P "$D/motor-2.0.0"
    ;;
audit)
    "$B" audit verify || exit $?
    log=/var/baton/audit.log; t=/tmp/baton-audit; rm -rf $t; mkdir -p $t
    n=$(wc -l <$log | tr -d ' ')
    m=$((n / 2))
    echo
    echo "an edited copy: line $m, one word changed"
    sed "${m}s/ [a-z]/ X/" $log >$t/edited.log
    "$B" audit verify $t/edited.log
    echo
    echo "a shortened copy: the last 3 records removed"
    head -n $((n - 3)) $log >$t/short.log
    "$B" audit verify $t/short.log
    [ $? = 2 ]
    ;;
*)
    echo "usage: $0 good | bad | slow | crash | soak [N] | unsigned | tampered | noshadow | intruder | audit"
    echo "          | replay | coverage | rollout | rollout-bad"
    exit 1
    ;;
esac
