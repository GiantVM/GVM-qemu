GiantVM interrupt routing on x86
================================

Use matching builds on every owner. With network DSM, KVM advertises
``KVM_CAP_GVM_IRQ_LINKS``. QEMU supplies the APIC IDs in CPU index order
and one connected TCP stream per pair of owners. Allow TCP port 47853
between the addresses listed in ``-local-cpu iplist``, including when DSM
uses RDMA. Use an isolated, trusted network. The peer check compares the
source address and configuration and does not authenticate the peer.

KVM selects the target LAPIC using the normal APIC routing logic. Interrupts
for a parked vCPU are queued to its owner. Kernel workers send and receive
the messages independently of DSM faults. Remote delivery uses one record
per target, including for a PV IPI bitmap. A broken stream or a full transmit
queue stops the VM. Reconnection, CPU hotplug and migration of these links
are unsupported.

On a Q35 machine with the new KVM capability, omitting ``kernel-irqchip``
keeps the normal machine default. In ``on`` mode owner zero handles accesses
to the standard PC interrupt controllers. Remote level interrupts and RTC
interrupts return EOI notifications to that owner. In ``split`` mode QEMU
still emulates the IOAPIC, synchronizes GSI routes and handles EOI exits.
Both modes use in-kernel LAPICs. Same-host SHM and legacy KVM use the
split-chip compatibility path. The ``off`` mode lacks an in-kernel LAPIC.

The host may keep APICv enabled. KVM inhibits APICv for a distributed VM
because hardware IPI virtualization can target a parked LAPIC replica.
This does not change the module setting or ordinary VMs. The guest may
use ``kvm-pv-ipi`` with kernel IRQ links. PV remote TLB flush is masked
because steal-time state is separate from interrupt routing.

Checking a Linux guest
----------------------

Compile the guest test from the QEMU tree with
``cc -static -O2 -pthread tests/gvm/irq-guest.c -o irq-guest``.
In the guest, use at least four online CPUs across two owners. Compare the
``CAL`` counters in ``/proc/interrupts`` before and after running the program.
It binds workers to CPUs 1, N/2 and N-1, then runs 50 expedited memory
barriers from CPU 0. Check that the remote counters increase. Repeat
with ``-cpu host,-kvm-pv-ipi`` and with ``nox2apic`` on the guest command line
to exercise ordinary IPI paths. A boot alone does not check these paths.

For device interrupt tests, use a disposable read-only virtio-blk disk.
Use one queue and compare ``vectors=0`` (INTx) with ``vectors=3`` (MSI-X).
Check for repeated completion interrupts on an owner other than the one
emulating the device. Linux manages affinity for some MSI-X vectors.
