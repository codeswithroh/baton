#!/bin/sh
# Talk to the local QNX QEMU VM started by scripts/run-qemu-mac.sh.
#
#   scripts/vm.sh ssh [command...]     run a command as root (or a shell)
#   scripts/vm.sh deploy [ARCH]        copy binaries + target scripts to /data/baton
#
# Uses the VM-only key generated into vm/vm_key (see docs/BUILD.md).
#
# SPDX-License-Identifier: Apache-2.0
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
KEY="$REPO/vm/vm_key"
PORT=${VM_PORT:-2222}
OPTS="-i $KEY -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o BatchMode=yes -o LogLevel=ERROR"

cmd=$1
[ $# -gt 0 ] && shift
case "$cmd" in
ssh)
    # shellcheck disable=SC2086
    exec ssh $OPTS -p "$PORT" root@127.0.0.1 "$@"
    ;;
deploy)
    arch=${1:-aarch64le}
    b="$REPO/build/$arch"
    # shellcheck disable=SC2086
    ssh $OPTS -p "$PORT" root@127.0.0.1 "mkdir -p /data/baton; \
        slay -f -Q balance batond plant imu motor-1.0.0 motor-2.0.0 motor-2.0.1-bad \
        motor-2.0.2-slow motor-2.0.3-crash 2>/dev/null; sleep 1; true"
    # shellcheck disable=SC2086
    scp $OPTS -P "$PORT" "$b/motor-1.0.0" "$b/motor-2.0.0" "$b/motor-2.0.1-bad" \
        "$b/motor-2.0.2-slow" "$b/motor-2.0.3-crash" "$b/imu" "$b/batond" "$b/baton" \
        "$b/plant" "$b/balance" "$REPO/target/demo.sh" "$REPO/target/scenario.sh" "$REPO/target/chaos.sh" \
        root@127.0.0.1:/data/baton/
    echo "deployed to /data/baton"
    ;;
*)
    echo "usage: $0 ssh [command...] | deploy [ARCH]"
    exit 1
    ;;
esac
