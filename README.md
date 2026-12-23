# GiantVM with Shared Memory

GiantVM is a many-to-one virtualization framework built on QEMU/KVM.
The branch extends QEMU 11.2.0 to support GiantVM based on shared memory.

## Host requirements

Run both nodes on the same x86-64 Linux host. Build and boot
[GVM-kernel shared-memory/v7.3](https://github.com/GiantVM/GVM-kernel/tree/shared-memory/v7.3)
with KVM and `CONFIG_KVM_DSM_IRQ_FORWARD=y`. Use the QEMU 11.2.0 branch
below instead of the QEMU version in the kernel README.

We tested on Intel VT-x with `kvm_intel.enable_apicv=0`. If the host is
a VM, enable nested virtualization.

Ensure you have read/write access to `/dev/kvm`, enough space in
`/dev/shm` for guest RAM, and TCP ports `40000` and `40001` available
on loopback.

## Build QEMU

Build with KVM support and `x86_64-softmmu` as the only target.

```sh
git clone --single-branch --branch shared-memory/v11.2.0 https://github.com/GiantVM/GVM-qemu.git
cd GVM-qemu
mkdir -p build
cd build
../configure --target-list=x86_64-softmmu --without-default-features \
    --enable-kvm --enable-gvm --enable-hmp --disable-docs
make -j4 qemu-system-x86_64
cd ..
```

## Prepare the guest

Download the [guest kernel](https://drive.google.com/file/d/1ZOkVbzW284IKsSD8yItNrlUh8x2J4rMG/view?usp=sharing)
and [Debian 12 disk archive](https://drive.google.com/file/d/12Mi35QuTl2cFg9WtFr-_4NFUG0Qf36F2/view?usp=sharing)
to `~/Downloads`. Extracting the disk requires 20 GiB of free space
on the filesystem containing `build/`.

```sh
download_dir="$HOME/Downloads"
cp "$download_dir/bzImage" build/bzImage
tar -xzf "$download_dir/debian-12.tar.gz" -C build --keep-old-files
```

Use the guest only in an isolated environment. Its credentials are public.
Both nodes write to the same disk with locking disabled. Do not attach
it to another VM.

## Start the guest

Save the following script as `build/start-node.sh`. Both nodes use
`kernel-irqchip=split` and the same `-shm-path`. The `-local-cpu` option
sets the number of vCPUs per node (`cpus`) and the first vCPU index
(`start`). Here, node0 runs vCPUs 0–1 and node1 runs vCPUs 2–3. Both
share 512 MiB of RAM.

```bash
#!/usr/bin/env bash
set -eu

vcpus=4
memory=512M

if (( vcpus < 2 || vcpus % 2 != 0 )); then
    echo "Choose a positive even vCPU count." >&2
    exit 1
fi
local_cpus=$((vcpus / 2))

case "${1:-}" in
    1) start=$local_cpus; console=(-serial none) ;;
    0) start=0; console=(-chardev stdio,id=serial0,signal=off -serial chardev:serial0) ;;
    *) echo "Usage: $0 {0|1}" >&2; exit 1 ;;
esac

exec ./build/qemu-system-x86_64 \
    -L pc-bios -display none -monitor none "${console[@]}" \
    -machine pc,kernel-irqchip=split -accel kvm -smp "$vcpus" -m "$memory" \
    -shm-path "/dev/shm/gvm-$UID/guest.ram" \
    -local-cpu "cpus=$local_cpus,start=$start,iplist=127.0.0.1 127.0.0.1" \
    -drive file=build/debian-12.raw,format=raw,id=rootfs,if=none,file.locking=off \
    -device ide-hd,drive=rootfs,id=rootfs \
    -netdev hubport,id=net0,hubid=0 \
    -device e1000,netdev=net0,mac=52:54:00:12:34:56 \
    -kernel build/bzImage \
    -append "nokaslr console=ttyS0,115200n8 root=/dev/sda1 rw systemd.unit=multi-user.target"
```

From the repository root, start node0:

```bash
mkdir -m 700 "/dev/shm/gvm-$UID" && bash build/start-node.sh 0
```

Once node0 is listening on port `40000`, start node1 in another terminal
from the same directory:

```bash
bash build/start-node.sh 1
```

The unconnected hub warning is expected. The guest has no external network
access.

## Verify and shut down

Log in on node0's console as `lab` with password `p`. Check that vCPUs
`0-3` are online and run a command on each node (vCPUs `0` and `2`):

```sh
cat /sys/devices/system/cpu/online
taskset -c 0 sh -c 'grep Cpus_allowed_list /proc/self/status'
taskset -c 2 sh -c 'grep Cpus_allowed_list /proc/self/status'
```

Run `sudo poweroff` in the guest. After both QEMU processes exit, remove
the shared RAM file on the host:

```bash
if [ -d "/dev/shm/gvm-$UID" ]; then
    rm -f "/dev/shm/gvm-$UID/guest.ram"
    rmdir "/dev/shm/gvm-$UID"
fi
```
