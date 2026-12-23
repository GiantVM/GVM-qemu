#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Disposable two-owner guest only. Verify both scratch labels before writing.
set -eu
left=${1:-/dev/vda}
right=${2:-/dev/vdb}
test -b "$left" && test -b "$right" || exit 1
a=$(head -c 14 "$left")
b=$(head -c 14 "$right")
case "$a:$b" in
    gvm-scratch-00:gvm-scratch-01|gvm-scratch-01:gvm-scratch-00) ;;
    *) echo "Expected two distinct GiantVM scratch disks" >&2; exit 1 ;;
esac

for dev in "$left" "$right"; do
    label=$(head -c 14 "$dev")
    printf 'readback-%s' "$label" |
        dd of="$dev" bs=512 seek=8 conv=notrunc,fsync
    got=$(dd if="$dev" bs=512 skip=8 count=1 iflag=direct | head -c 23)
    test "$got" = "readback-$label"
    echo "DISK_OK $dev $label"
done

# Separate network namespaces force the packets through the emulated NICs.
mac=$(cat /sys/class/net/eth0/address)
test "$mac" != "$(cat /sys/class/net/eth1/address)"
unshare -n sleep 60 &
peer=$!
trap 'kill "$peer" 2>/dev/null || true; wait "$peer" || true' EXIT
local_ns=$(readlink /proc/self/ns/net)
for i in 1 2 3 4 5; do
    if test "$local_ns" != "$(readlink /proc/$peer/ns/net)"; then
        break
    fi
    sleep 1
done
test -e "/proc/$peer/ns/net"
test "$local_ns" != "$(readlink /proc/$peer/ns/net)"
ip link set eth1 netns "$peer"
ip addr add 192.0.2.1/24 dev eth0
ip link set eth0 up
nsenter -t "$peer" -n ip addr add 192.0.2.2/24 dev eth1
nsenter -t "$peer" -n ip link set eth1 up
ping -I eth0 -c 3 -W 3 -w 12 192.0.2.2
nsenter -t "$peer" -n ping -I eth1 -c 3 -W 3 -w 12 192.0.2.1
echo PCI_NETWORK_OK
