GiantVM virtual time on x86
===========================

Build QEMU with ``--target-list=x86_64-softmmu --enable-kvm`` on Linux.
Use the same QEMU and KVM versions on every owner.
A network DSM machine with a stable, nonstop host TSC, hardware
TSC scaling and matching nominal TSC frequencies calibrates automatically.
Plain KVM and same-host SHM do not start this service. Hosts without
KVM_CAP_GVM_TSC or with a custom, mismatched guest TSC frequency retain
legacy kvmclock synchronization. Do not mix calibrated and legacy owners.

Allow TCP port 47852 on the first address in ``-local-cpu iplist`` from
the other owners. Use an isolated, trusted cluster network. This port is
reserved for the clock service, including when DSM uses RDMA. Each peer
uses an independent connection. A rate estimate needs at least ten bursts
100 ms apart. The service first tries InfiniBand UD on port 1 of the
adapter for that address, preferring hardware completion timestamps.
It can use software timestamps with UD or fall back to TCP. The memory
transport is independent. No host clock is set. No guest changes or reserved
guest pages are required.

The primary defines the virtual TSC epoch. Other owners fit frequency
and phase using the minimum-delay exchange of each burst and up to 32
recent points. The first model sets the initial TSC. Subsequent changes
preserve the model value at the update instant and slew phase at up to
50 ppm. KVM applies the model to local vCPUs and derives pvclock time
from the same timeline. If the control connection closes, the last
rate remains in effect and synchronization can degrade. Restart the
cluster to re-establish the channel.

With ``-cpu host`` Linux may prefer kvm-clock. On hosts supporting invariant
TSC, ``-cpu host,+invtsc`` allows stock Linux to select tsc. This restricts
migration. Do not assume live migration, save/restore or suspend preserves
a distributed epoch. Network DSM masks kvm-pv-tlb-flush and exposes
kvm-pv-ipi only with KVM IRQ links.

Check the peer log for ``GVM TSC:`` and the guest's
``/sys/devices/system/clocksource/clocksource0/current_clocksource``.
RDTSC reads do not require DSM or a network round trip. Linux timekeeping
metadata, including VVAR, still uses normal guest memory. Calibration
cannot guarantee strict ordering of arbitrarily close cross-host reads.

Upgrading existing deployments
------------------------------

Remove the private guest time-page reservation, guest jiffies module
settings and custom time publication environment settings from old
launch profiles. The guest-specific hypercalls and extended HPET
registers have been retired. Standard HPET accesses use the normal MMIO path.
Remove the old HPET settings on all owners before restarting the VM.
Native Linux pvclock and automatic TSC calibration are independent of HPET.
