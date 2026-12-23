GiantVM interrupt routing on x86
================================

Use matching builds on every owner. QEMU checks the CPU count, irqchip
mode, APIC IDs and transport with each peer. Allow TCP port 47853 between
the addresses in ``-local-cpu iplist`` for this handshake. Use an isolated,
trusted network. The peer checks do not authenticate the peer.

* With ``-gvm-transport rdma``, KVM requires ``KVM_CAP_GVM_IRQ_RDMA``.
  The lower-numbered owner listens on a dynamically assigned RDMA CM port
  on its cluster address and sends the connection parameters over the
  bootstrap socket. Each pair of owners creates a dedicated reliable
  connected (RC) queue pair, separate from DSM page traffic. KVM sends
  interrupt records using RDMA SEND/RECV. The TCP handshake connection
  closes after setup. Failure to establish the link stops startup.
  The separate clock service on TCP 47852 is unchanged.
* With ``-gvm-transport tcp``, KVM retains the connected stream and uses
  it for interrupt records. This path requires ``KVM_CAP_GVM_IRQ_LINKS``
  for in-kernel forwarding.

Check the QEMU startup log for ``GiantVM IRQ routing in KVM`` and
``transport=rdma``. The kernel reports the RDMA device, port and QP number
at setup. During execution, match that number to the local QP in
``rdma resource show qp`` and the remote QP on the other owner. At teardown
the kernel logs per-peer counts of transmitted and received control
records, including interrupt delivery, EOI and routing state updates.
These counts measure link traffic, not the number of guest interrupts.

KVM selects the target LAPIC using the normal APIC routing logic. Interrupts
for a parked vCPU are queued to its owner. Kernel workers send and receive
the messages independently of DSM faults. Remote delivery uses one record
per target, including for a PV IPI bitmap. A broken link or a full transmit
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
