#!/bin/sh
# Boot the QNX 8.0 aarch64 QEMU image (built by mkqnximage into vm) on
# an Apple Silicon Mac with Apple's hypervisor (near-native speed).
#
#   scripts/run-qemu-mac.sh            # serial console in this terminal
#   scripts/run-qemu-mac.sh --headless # serial console to vm/qemu.log
#
# Networking is QEMU user mode:
#   ssh -p 2222 root@localhost          -> target sshd
#   UDP localhost:7778                  -> target plant (dashboard Nudge)
#   target -> 10.0.2.2:7777             -> host dashboard (UDP telemetry)
#
# Same machine, disk and boot image as mkqnximage's own runimage script; only
# the accelerator (hvf instead of kvm) and the network (user instead of
# bridge) differ.
#
# SPDX-License-Identifier: Apache-2.0
set -e
VM=$(cd "$(dirname "$0")/.." && pwd)/vm
cd "$VM"
[ -f output/ifs.bin ] || { echo "no image: build it first (see docs/BUILD.md)"; exit 1; }

serial="-serial mon:stdio"
[ "$1" = "--headless" ] && serial="-serial file:$VM/qemu.log -monitor none"

exec qemu-system-aarch64 \
    -machine virt-8.2 -accel tcg,thread=multi -cpu cortex-a57 -smp 2 -m 1G \
    -drive file=output/disk-qemu.vmdk,if=none,id=drv0 -device virtio-blk-device,drive=drv0 \
    -netdev user,id=net0,hostfwd=tcp:127.0.0.1:2222-:22,hostfwd=udp:127.0.0.1:7778-:7778 \
    -device virtio-net-device,netdev=net0,mac=52:54:00:b4:48:37 \
    -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-device,rng=rng0 \
    -kernel output/ifs.bin \
    -nographic $serial
