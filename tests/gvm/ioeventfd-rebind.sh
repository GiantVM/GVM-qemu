#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Disposable 4-vCPU guest with docs/config/gvm-q35-numa.cfg and virtio-blk.
# Use only unmounted scratch disks. Force kicks from the other owner.
set -eu
driver=/sys/bus/pci/drivers/virtio-pci
for round in 1 2; do
    for bus in 41 81; do
        bdf=0000:$bus:00.0
        case $bus in
            41) mask=4; label=gvm-scratch-00 ;;
            81) mask=1; label=gvm-scratch-01 ;;
        esac
        test "$(cat "$driver/$bdf/device")" = 0x1042
        set -- "$driver/$bdf"/virtio*/block/vd*
        test "$#" = 1
        test "$(head -c 14 "/dev/${1##*/}")" = "$label"
        echo "$bdf" >"$driver/unbind"
        echo "$bdf" >"$driver/bind"
        set -- "$driver/$bdf"/virtio*/block/vd*
        test "$#" = 1
        disk=/dev/${1##*/}
        test -b "$disk"
        taskset "$mask" dd if="$disk" of=/dev/null iflag=direct bs=4096 count=64
        test "$(head -c 14 "$disk")" = "$label"
        echo "REBOUND $round $bdf $disk"
    done
done
