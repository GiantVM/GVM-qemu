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

Compatibility and interrupts
----------------------------

Set ``ddev-aggregate=off`` to exclude one device. For existing profiles
set ``GVM_DDEV_DEVICE_AGGREGATION=0`` on every owner to disable discovery,
or set it to ``1`` everywhere to select only explicitly marked devices
with ``ddev-aggregate=on``. Avoid repeating a formerly replicated endpoint
on every owner unless you intend to create multiple guest devices.

With KVM IRQ links, KVM routes MSI and MSI-X messages to local or remote
vCPUs. SHM and legacy hosts retain userspace MSI delivery. INTx uses
the primary IOAPIC. No private I/O or VFIO options are needed here.

Known limitations
-----------------

This is initial functional support. A nested TCP boot with default
virtio-scsi queues stalled during discovery. For a conservative SCSI
test use ``-device virtio-scsi-pci,id=scsi,num_queues=1,ioeventfd=off``
and ``-device scsi-hd,bus=scsi.0,drive=data``. Four-vCPU nested SHM
tests of NVMe and e1000e also showed intermittent stalls. Use disposable
disks for validation. Treat missing packets or timeouts as failures
even if the guest eventually boots.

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
