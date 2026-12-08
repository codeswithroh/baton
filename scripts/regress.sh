#!/bin/sh
# Full regression on the QNX VM, run from the Mac. The demo must be running
# (make demo, or scripts/vm.sh ssh 'cd /data/baton; RATE=200 sh ./demo.sh').
#
#   scripts/regress.sh                 every scenario once, then soak 100
#   SOAK=20 scripts/regress.sh         a shorter soak (0 = none)
#   TRIES=3 scripts/regress.sh         retries for the timing-sensitive cases
#
# Each scenario must end with the result it was built to show. `good` and
# `rollout` commit only if the watch window sees no op over budget; on the
# emulated VM a host stall can still cause a miss, so those two get TRIES
# attempts and the table says how many they needed. Everything else must
# pass first time.
#
# After the scenarios it checks the balance loops: same process as at the
# start, 0 motor errors, 0 sensor errors, pendulums never fell.
# The chaos matrix needs the demo started with CHAOS=1; run target/chaos.sh
# separately (see docs/BUILD.md).
#
# Exit 0 when every check passed. SPDX-License-Identifier: Apache-2.0

R=$(cd "$(dirname "$0")/.." && pwd)
VM="$R/scripts/vm.sh"
TRIES=${TRIES:-3}
SOAK=${SOAK:-100}
LOG=${LOG:-$R/build/regress.log}
mkdir -p "$(dirname "$LOG")"
: >"$LOG"

stat() { "$VM" ssh 'cat /dev/shmem/balance.stat /dev/shmem/plant.stat /dev/shmem/balance1.stat /dev/shmem/plant1.stat 2>/dev/null' | tr '\n' ' '; }

fail=0
rows=""
row() { rows="$rows$(printf '%-12s %-12s %-13s %-6s %s' "$1" "$2" "$3" "$4" "$5")
"; }

# scenario  expected-result  tries
run() {
    s=$1; want=$2; n=$3; i=1
    while :; do
        printf '##### %s (try %d)\n' "$s" "$i" >>"$LOG"
        out=$("$VM" ssh "cd /data/baton; sh ./scenario.sh $s" 2>&1)
        rc=$?
        echo "$out" >>"$LOG"
        got=$(echo "$out" | grep '^result: ' | tail -1 | sed 's/^result: //')
        [ -n "$got" ] || got="exit $rc"
        ok=0
        case "$got" in "$want"*) ok=1 ;; esac      # "committed on 2 paths" etc.
        if [ $ok = 1 ]; then
            row "$s" "$want" "$got" PASS "$i of $n"; return 0
        fi
        if [ "$i" -ge "$n" ]; then
            row "$s" "$want" "$got" FAIL "$i of $n"; fail=1; return 1
        fi
        i=$((i + 1))
    done
}

t0=$(date +%s)
s0=$(stat)
run good        committed   "$TRIES"
run bad         refused     1
run slow        "rolled back" 1
run crash       "rolled back" 1
run unsigned    refused     1
run tampered    refused     1
run noshadow    refused     1
run intruder    refused     1
run audit       "exit 0"    1   # the live chain verifies; both edited copies are caught
run replay      clean       1
run coverage    refused     1
run rollout     "committed on 2" "$TRIES"
run rollout-bad "stopped; 1 path reverted" 1
if [ "$SOAK" -gt 0 ]; then
    printf '##### soak %s\n' "$SOAK" >>"$LOG"
    out=$("$VM" ssh "cd /data/baton; sh ./scenario.sh soak $SOAK" 2>&1)
    echo "$out" >>"$LOG"
    line=$(echo "$out" | grep '^soak: ')
    if echo "$line" | grep -q "soak: $SOAK of $SOAK "; then
        row "soak $SOAK" "all commit" "$(echo "$line" | awk '{ print $2, $3, $4 }')" PASS ""
    else
        row "soak $SOAK" "all commit" "$(echo "$line" | awk '{ print $2, $3, $4 }')" FAIL ""; fail=1
    fi
    soakline="$(echo "$out" | grep -E '^(soak:|clients held per|mean parts:|balance loop:)')"
fi
s1=$(stat)

# balance.stat: pid cycles late x imu_err motor_err x; plant.stat: fallen th x worst falls
loops=$(echo "$s0 | $s1" | awk -F'|' '{
    split($1, a, " "); split($2, b, " ");
    for (k = 0; k < 2; k++) {
        o = k * 12;
        printf "pendulum %d: pid %s, %d cycles, %d late, %d motor errors, %d imu errors, falls %d\n",
            k, (a[1+o] == b[1+o]) ? "unchanged" : "CHANGED", b[2+o] - a[2+o], b[3+o] - a[3+o],
            b[6+o] - a[6+o], b[5+o] - a[5+o], b[12+o] - a[12+o];
    } }')

echo
echo "scenario     expected     got           result tries"
printf '%s' "$rows"
echo
[ -n "$soakline" ] && echo "$soakline" && echo
echo "$loops"
echo "$loops" | grep -qE 'CHANGED|[1-9][0-9]* motor errors|[1-9][0-9]* imu errors|falls [1-9]' && fail=1
echo
echo "regression: $([ $fail = 0 ] && echo PASS || echo FAIL) in $(( $(date +%s) - t0 )) s; full output in $LOG"
exit $fail
