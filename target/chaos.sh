#!/bin/sh
# Chaos matrix: break a live upgrade at every protocol step, on both sides,
# and check that the system always ends up consistent.
#
#   CHAOS=1 ./demo.sh          start the demo with batond -F (faults allowed)
#   ./chaos.sh [CELL...]       run every cell, or just the ones named
#
# Each cell pushes the other motor build (1.0.0 <-> 2.0.0) onto /dev/motor0
# with one fault armed: the incoming build (in.*) or the running build
# (out.*) is killed or stalled at one step. After the push the script checks:
#
#   result      the push ends the way it must (committed, rolled back, failed)
#   owner       exactly one build owns /dev/motor0, and it is the right one
#   leftovers   no incoming or standby left behind, no stray driver process
#   client      the balance loop is the same process and still cycling
#   errors      its motor errors: none, unless the fault killed the process
#               its connection lived in (then it reopens, a few errors)
#   pendulum    never fell (a fallen pole is reset before the next cell)
#
# One cell may drop the pole without failing: out.quiesce:stall=600 freezes
# the running build for 600 ms while it holds the client, so the actuator
# keeps its last command that long. Baton cannot shorten a hang inside the
# running build. Because the policy makes shadow wait for traffic past
# 2.5 N, the handoff, and so the freeze, tends to start just after a gust:
# the pole sometimes falls. The cell still checks owner, leftovers and
# errors, and the table says when the pole fell.
#
# Results go to stdout, to chaos-matrix.md next to this script, and to the
# dashboard (as "chaos" events through batond).
#
# SPDX-License-Identifier: Apache-2.0

D=$(cd "$(dirname "$0")" && pwd)
B="$D/baton"
P=/dev/motor0
OUT="$D/chaos-matrix.md"
CRASH_ERRORS=${CRASH_ERRORS:-25}   # errors allowed when the client's server died

# cell  expected-result  owner-after(old|new)  errors-allowed(+f: a fall is
# reported, not failed)  what it proves
CELLS='
in.boot:kill           failed      old 0  new build dies before it says hello
in.shadow:kill         failed      old 0  new build dies while replaying
in.shadow:stall=3000   failed      old 0  new build hangs while replaying
in.pull:kill           failed      old 0  new build dies after GO, before handoff
in.state:kill          failed      old 0  new build dies receiving the state
in.state:stall=2000    failed      old 0  new build hangs receiving the state
in.attached:kill       failed      old 0  new build dies right after taking the path
in.adopt:kill          rolled-back old 0  new build dies re-binding a client
in.cutover:kill        rolled-back old 0  new build dies after the handoff
in.watch:kill          rolled-back old 0  new build crashes in the watch window
in.watch:stall=300     rolled-back old 0  new build stalls in the watch window
out.shadow:kill        committed   new E  running build dies while being shadowed
out.quiesce:kill       committed   new E  running build dies at the start of the handoff
out.quiesce:stall=600  failed      old 0f running build hangs in the handoff
out.state:kill         committed   new E  running build dies after sending its state
out.adopt:kill         committed   new E  running build dies re-binding its clients
out.standby:kill       committed   new E  standby dies during the watch window
'

bal() { cat /dev/shmem/balance.stat 2>/dev/null; }
plant() { cat /dev/shmem/plant.stat 2>/dev/null; }
field() { echo "$1" | awk -v n="$2" '{ print $n }'; }
owner_version() { "$B" ls | awk -v p="$P" '$1 == p && $5 == "owner" { print $3 }'; }
count_role() { "$B" ls | awk -v p="$P" -v r="$1" '$1 == p && $5 == r { n++ } END { print n + 0 }'; }

if ! "$B" ls >/dev/null 2>&1; then
    echo "chaos: batond is not running (start the demo with CHAOS=1 ./demo.sh)"
    exit 1
fi
if [ -z "$(bal)" ] || [ -z "$(plant)" ]; then
    echo "chaos: balance or plant is not running (start the demo first)"
    exit 1
fi

want_cells=$*
start=$(date +%s)

run_cell() {
    cell=$1 expect=$2 who=$3 allow=$4
    shift 4
    what=$*
    fall_ok=0
    case $allow in *f) fall_ok=1; allow=${allow%f} ;; esac
    [ "$allow" = E ] && allow=$CRASH_ERRORS

    old=$(owner_version)
    if [ "$old" = "1.0.0" ]; then new=2.0.0; else new=1.0.0; fi
    b0=$(bal); p0=$(plant)
    bpid=$(field "$b0" 1)

    "$B" push "$P" "$D/motor-$new" --shadow-ops 300 --shadow-ms 8000 --watch-ms 1500 \
        --budget-us 5000 --fault "$cell" >/tmp/chaos.$$.log 2>&1
    rc=$?
    case $rc in
    0) got=committed ;; 2) got=refused ;; 3) got=rolled-back ;; *) got=failed ;;
    esac
    sleep 2

    b1=$(bal); p1=$(plant)
    now=$(owner_version)
    owners=$(count_role owner)
    left=$(( $(count_role incoming) + $(count_role standby) ))
    # every motor process must be a registered driver of some motor path
    # (with two pendulums /dev/motor1 has its own)
    procs=$(pidin -f n 2>/dev/null | grep -c 'motor-')
    rows_reg=$("$B" ls | grep -c "^/dev/motor[0-9]* ")
    errs=$(( $(field "$b1" 6) - $(field "$b0" 6) ))
    late=$(( $(field "$b1" 3) - $(field "$b0" 3) ))
    cyc=$(( $(field "$b1" 2) - $(field "$b0" 2) ))
    falls=$(( $(field "$p1" 5) - $(field "$p0" 5) ))
    if [ "$who" = new ]; then want=$new; else want=$old; fi

    why=""
    [ "$got" = "$expect" ] || why="$why result=$got"
    [ "$owners" = 1 ] || why="$why owners=$owners"
    [ "$now" = "$want" ] || why="$why owner=$now"
    [ "$left" = 0 ] || why="$why leftovers=$left"
    [ "$procs" -le "$rows_reg" ] || why="$why stray-processes=$((procs - rows_reg))"
    [ "$(field "$b1" 1)" = "$bpid" ] && kill -0 "$bpid" 2>/dev/null || why="$why client-restarted"
    [ "$cyc" -gt 100 ] || why="$why client-stuck"
    [ "$errs" -le "$allow" ] || why="$why errors=$errs"
    note=""
    if [ "$falls" != 0 ]; then
        if [ "$fall_ok" = 1 ]; then note=" (pole fell: 600 ms actuator freeze)"; else why="$why pendulum-fell"; fi
    fi
    if [ -z "$why" ]; then verdict="PASS$note"; else verdict="FAIL:$why"; fi
    # a fallen pole would starve the next cells of traffic: stand it up again
    if [ "$(field "$(plant)" 1)" = 1 ]; then
        slay -s SIGUSR1 -f plant >/dev/null 2>&1
        sleep 3
    fi

    printf '| `%s` | %s | %s | %s %s | %d | %d | %s |\n' "$cell" "$what" "$got" "$now" \
        "$([ "$who" = new ] && echo '(new)' || echo '(old)')" "$errs" "$late" "$verdict" >>"$OUT.rows"
    printf '%-22s %-12s owner %-6s errors %-3d late %-4d %s\n' "$cell" "$got" "$now" "$errs" "$late" "$verdict"
    "$B" note chaos "cell=$cell expect=$expect got=$got owner=$now errors=$errs late=$late verdict=$verdict" 2>/dev/null
    if [ "$verdict" != PASS ]; then
        echo "---- push output for $cell"
        cat /tmp/chaos.$$.log
        echo "----"
    fi
    rm -f /tmp/chaos.$$.log
}

rm -f "$OUT.rows"
"$B" note chaos "matrix start" 2>/dev/null
echo "$CELLS" | while read -r cell expect who allow what; do
    [ -z "$cell" ] && continue
    if [ -n "$want_cells" ]; then
        case " $want_cells " in *" $cell "*) ;; *) continue ;; esac
    fi
    run_cell "$cell" "$expect" "$who" "$allow" "$what" </dev/null
done

total=$(grep -c '^|' "$OUT.rows")
passed=$(grep -c '| PASS[^|]*|$' "$OUT.rows")
secs=$(( $(date +%s) - start ))
{
    echo "# Chaos matrix"
    echo
    echo "Run on $(uname -a | cut -d' ' -f1-3) at $(date -u '+%Y-%m-%d %H:%M UTC'), $secs s."
    echo "Each row is one live upgrade of \`$P\` with one fault injected; the balance"
    echo "loop ran throughout on its original file descriptors."
    echo
    echo "| fault | what happens | result | owner after | client errors | late cycles | verdict |"
    echo "|---|---|---|---|---|---|---|"
    cat "$OUT.rows"
    echo
    echo "**$passed of $total cells pass.**"
} >"$OUT"
rm -f "$OUT.rows"
echo
echo "chaos: $passed of $total cells pass ($secs s); table in $OUT"
"$B" note chaos "matrix done: $passed of $total cells pass" 2>/dev/null
[ "$passed" = "$total" ]
