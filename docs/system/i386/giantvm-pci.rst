GiantVM PCI device aggregation
==============================

A distributed x86 VM with two to four owners discovers selected PCI
endpoints at startup. Use matching builds and the same machine, processor
layout and PCI bus topology on each owner. Each owner opens its own
drives and network backends. Other owners create PCI proxies. A Linux
guest sees individual devices with their normal drivers.

By default, cold-plugged root-bus devices specified with ``-device``
participate for the following models:

* ``virtio-blk-pci``, ``virtio-scsi-pci`` and ``virtio-net-pci``
* Emulated ``nvme`` and ``e1000e``

SCSI disks belong on their local controller. Keep platform devices and
PCI bridges consistent. VFIO, vhost, hotplug and live migration are
outside the scope of this procedure. Ordinary single-instance VMs keep
their usual PCI allocation.

A two-owner example
-------------------

Start with a direct kernel boot and a disposable initramfs. Add these
options to owner 0, adjusting the two back-end addresses to the isolated
network between your hosts::

  -drive if=none,id=data,file=zero.raw,format=raw \
  -device virtio-blk-pci,drive=data \
  -netdev socket,id=wire,localaddr=192.0.2.10:6000,udp=192.0.2.11:6001 \
  -device virtio-net-pci,netdev=wire,romfile=

Add these options to owner 1::

  -drive if=none,id=data,file=one.raw,format=raw \
  -device virtio-blk-pci,drive=data \
  -netdev socket,id=wire,localaddr=192.0.2.11:6001,udp=192.0.2.10:6000 \
  -device virtio-net-pci,netdev=wire,romfile=

The UDP pair provides a test Ethernet link. Aggregation by itself does
not connect host network backends. Use isolated TAP networks or other
QEMU backends as appropriate.

Unspecified slots are partitioned by slot number modulo owner count.
Explicit addresses must be globally unique on each shared bus. A
conflict stops startup. The default NIC address derives from the PCI
device/function number. Specify unique MAC addresses for deployments
with multiple VMs on one network. Use disk serial numbers or filesystem
IDs for persistent names, as Linux enumeration order can vary.

The directory logs the owner and NUMA hint for each device. QEMU exposes
the proximity domain through ACPI when a corresponding guest NUMA node
exists. Linux may inherit locality from the root bus and report -1 for
individual devices on a shared bus.

Two-node Q35 placement
----------------------

Linux on x86 normally inherits PCI locality from the root bus. To expose
the owning node in sysfs, load the same topology on both owners before
their local endpoints. This example assumes two guest NUMA nodes numbered
0 and 1. It reserves slots 1a and 1b on pcie.0 and creates two PCIe
expander buses with separate storage and network root ports.

On owner 0 set N=0 and on owner 1 set N=1. Keep the local drive and
netdev definitions from the example above. Replace the two endpoint
options with the following arguments, using the path to the source tree::

  -readconfig docs/config/gvm-q35-numa.cfg \
  -device virtio-scsi-pci,id=scsi,bus=ep${N},ddev-aggregate=on \
  -device scsi-hd,drive=data,bus=scsi.0 \
  -device virtio-net-pci,netdev=wire,bus=net${N},ddev-aggregate=on,mac=52:54:00:01:00:0${N},romfile=

Endpoints behind root ports require explicit aggregation. Assign unique
MAC addresses because each port can have a device at slot zero.
For virtio-blk replace both SCSI options with a single
``-device virtio-blk-pci,drive=data,bus=ep${N},ddev-aggregate=on``.
The original shared-bus layout remains available without this file.

With the supplied topology, check the four endpoints from the guest::

  for bus in 41 42 81 82; do
      cat /sys/bus/pci/devices/0000:$bus:00.0/numa_node
  done

The expected nodes in bus order are 0, 0, 1 and 1. Disk enumeration
order can differ between boots.

Compatibility and interrupts
----------------------------

Set ``ddev-aggregate=off`` to exclude one device. For existing profiles
set ``GVM_DDEV_DEVICE_AGGREGATION=0`` on every owner to disable discovery,
or set it to ``1`` everywhere to select only explicitly marked devices
with ``ddev-aggregate=on``. Avoid repeating a formerly replicated endpoint
on every owner unless you intend to create multiple guest devices.

With KVM IRQ links, KVM routes MSI and MSI-X messages to local or remote
vCPUs. Each owner maintains its own GSI routes for local irqfds. With
KVM_CAP_GVM_IRQ_APIC_BASE, KVM replicates guest APIC base changes over
the same ordered link as LAPIC routing updates. Use matching kernel
capabilities and QEMU versions on every owner.

On x86, SHM uses kernel queues in the shared session when KVM advertises
``KVM_GVM_CAP_SHM_IRQ``. Both owners must use the same irqchip mode and
vCPU topology. Older kernels use the userspace MSI fallback and a split
irqchip. INTx uses the primary IOAPIC.

Aggregated virtio-scsi uses the same irqfd and MSI-X selection as other
virtio-pci devices. Keep the native queue count and ioeventfd settings.

Cross-owner queue notifications
------------------------------------

When all owners advertise KVM_CAP_GVM_IOEVENTFD and aggregate PCI devices,
QEMU bootstraps a second kernel link on TCP port 47854. With the RDMA
transport the socket is only used to establish a separate reliable queue
pair. The kernel IRQ links continue to use their own queues. Use matching
QEMU builds on every owner. No new command line option is required.

QEMU tags host notifiers of aggregated virtio-pci devices. After the usual
KVM_IOEVENTFD registration, KVM_GVM_IOEVENTFD exports a matching rule.
Only an address, matching criteria and a versioned slot cross the network.
Each VM can export up to 4096 rules, including aliases. Other nodes install
the rule on their KVM MMIO or PIO bus. Zero-length MMIO rules also use
the fast MMIO bus. Local writes still use the native eventfd registration.

On a remote match KVM queues a kick and resumes the vCPU without waiting
for an RPC reply. Repeated kicks pending for a slot are counted together.
The owner signals the original eventfd. Removing the remote rule waits for
in-flight bus writers and a FIFO acknowledgement before releasing the
eventfd reference. A failed link or an unconfirmed registration stops the
VM. No outstanding write is retried. Shared memory, missing kernel support
and devices with ioeventfd disabled retain userspace forwarding.

For aggregated NVMe, the standard QEMU property ``ioeventfd=on`` enables
the same mechanism once the guest configures the Doorbell Buffer (DBBUF).
For example, use ``-device nvme,drive=data,serial=NVME0,ioeventfd=on``.
Only I/O submission and completion queues with shadow doorbells can use
these notifications. The controller reads the queue position from guest
memory. Admin doorbells and ordinary MMIO doorbells still pass their
values to QEMU. The default remains ``ioeventfd=off``. Queue notifications
do not transfer DMA data or change guest memory coherence.

For a four-vCPU guest with the Q35 placement above, include
``tests/gvm/ioeventfd-rebind.sh`` in the disposable initramfs and run it
before the smoke test. It needs taskset, dd and two unmounted virtio-blk
scratch disks. It unbinds and rebinds each PCI driver twice and issues
direct reads on a CPU of the opposite node. Check for four REBOUND lines.
After a clean guest shutdown compare each kernel's ``kvm-gvm: notify``
summary. Sent and received kick counts should match across peers. Packets
may be fewer than kicks. The counters exclude local eventfd signals.

DMA payloads
------------

On TCP and RDMA clusters with kernel interrupt links, QEMU checks
``KVM_CAP_GVM_DMA`` at startup. Peers must agree on support. There is no
guest driver or command-line option to install. Single-host VMs, SHM
and hosts without the capability retain the original mapping path.

For transient virtio-net, virtio-blk, virtio-scsi and block DMA buffers,
KVM can pin locally owned, modified pages directly. For eligible remote
buffers it can instead copy up to 64 KiB per request over the existing
DSM connection. The owner checks the entire range before copying. Shared,
pinned or mixed-ownership ranges can fall back to normal DSM. A failed
transfer with uncertain completion stops the VM to avoid replaying writes.

Network receive buffers commit only the initialized prefix before queue
completion. Disk reads keep direct mappings to preserve unwritten bytes
and allow buffer reuse. Persistent mappings and queue rings keep their
existing semantics. Remote transfers still involve CPU copies and do not
require one-sided RDMA or registration of guest RAM.

Known limitations
-----------------

Four-vCPU nested SHM tests of NVMe and e1000e showed intermittent
stalls. Use disposable disks for validation. Treat missing packets or
timeouts as failures even if the guest eventually boots.

Guest smoke test
----------------

Create new, disposable 8 MiB raw images with ``gvm-scratch-00`` and
``gvm-scratch-01`` respectively at offset zero. Include
``tests/gvm/pci-guest.sh`` in the initramfs. Run it as root in a fresh
test guest with eth0 and eth1 and no network manager. It needs network
namespaces, ip, unshare, nsenter, ping and dd with direct I/O support.

The test checks both labels before writing a marker at byte 4096 on
each disk. It reads the markers back, moves eth1 into a separate network
namespace and pings in both directions. Pass the two disk paths as
arguments for SCSI or NVMe. After shutdown each backend should contain
``readback-`` followed by its own original label at byte 4096.
