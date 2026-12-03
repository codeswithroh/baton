#!/bin/sh
# Build the QNX 8.0 aarch64 QEMU image for the Baton demo into vm/.
# Runs mkqnximage inside the Docker build container (docker/qnx.sh), so it
# works from macOS. Needs these SDP packages besides the baseline:
#   com.qnx.qnx800.host.linux.x86_64, com.qnx.qnx800.host.mkqnximage,
#   com.qnx.qnx800.target.qemuvirt, com.qnx.qnx800.target.driver.virtio
#
# SPDX-License-Identifier: Apache-2.0
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
VM="$REPO/vm"
mkdir -p "$VM"

# a key that only opens this local test VM
[ -f "$VM/vm_key" ] || ssh-keygen -q -t ed25519 -N "" -C "baton-qemu-test-vm" -f "$VM/vm_key"

OPTS="--type=qemu --arch=aarch64le --cpu=2 --ram=1G --root=yes --secpol=no \
      --graphics=no --hostname=baton --ssh-ident=vm_key.pub --noprompt"

# first pass creates vm/local; then add our snippets and build
"$REPO/docker/qnx.sh" "cd '$VM' && mkqnximage $OPTS >/dev/null 2>&1 || true"
cp "$REPO"/target/mkqnximage/*.custom "$VM/local/snippets/"
"$REPO/docker/qnx.sh" "cd '$VM' && mkqnximage $OPTS --build 2>&1 | grep -iE 'not available|error|fail|DONE'"
ls -la "$VM/output/ifs.bin" "$VM/output/disk-qemu"
