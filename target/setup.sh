#!/bin/sh
# One-time target setup for Baton's trust features (run as root; safe to run
# again). scripts/vm.sh deploy runs it.
#
#   group baton       may push upgrades (root always may)
#   user batondrv     drivers drop root to this user after mapping the device
#   /etc/baton/policy.conf, /etc/baton/trusted/*.pub   (from this directory)
#   /var/baton        audit log and verified builds, root only
#
# SPDX-License-Identifier: Apache-2.0
set -e
D=$(cd "$(dirname "$0")" && pwd)

grep -q '^baton:' /etc/group || echo 'baton::900:root' >>/etc/group
grep -q '^batondrv:' /etc/group || echo 'batondrv::901:' >>/etc/group
grep -q '^batondrv:' /etc/passwd ||
    echo 'batondrv:x:901:901:Baton drivers:/:/bin/false' >>/etc/passwd

mkdir -p /etc/baton/trusted /var/baton
chmod 755 /etc/baton /etc/baton/trusted
chmod 700 /var/baton
if [ -f "$D/policy.conf" ]; then
    cp "$D/policy.conf" /etc/baton/policy.conf
    chmod 644 /etc/baton/policy.conf
fi
for k in "$D"/*.pub; do
    [ -f "$k" ] || continue
    cp "$k" /etc/baton/trusted/
    chmod 644 "/etc/baton/trusted/$(basename "$k")"
done
chown -R root /etc/baton
echo "setup: users baton/batondrv, /etc/baton ($(ls /etc/baton/trusted | wc -l | tr -d ' ') trusted key(s)), /var/baton"
