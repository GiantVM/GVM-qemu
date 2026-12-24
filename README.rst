==================
GiantVM QEMU | LTS
==================

GiantVM runs one guest across multiple physical hosts. This repository
contains the userspace half of GiantVM, based on QEMU 9.0.90. Each host
runs a QEMU process with a local KVM VM. Together they present one CPU
topology, one guest physical address space and a common view of devices
to an unmodified guest OS.

* `Project and demos <https://giantvm.github.io/>`_
* `Matching GiantVM host kernel <https://github.com/GiantVM/GVM-kernel/tree/LTS>`_
* `Build guide <https://giantvm.github.io/build.html>`_ ·
  `Guest images and custom kernels <https://giantvm.github.io/prepare.html>`_ ·
  `Launch script generator <https://giantvm.github.io/#launch-x86-ubuntu>`_

Use the LTS branches together. Keep the kernel and QEMU revisions,
architecture, CPU features and guest machine configuration consistent
across the hosts of a VM. An x86-64 host runs an x86-64 guest, an Arm64
host runs an AArch64 guest, and a RISC-V host runs a riscv64 guest.


Build on each host
==================

Install the normal QEMU build dependencies, including a C toolchain,
Python, Ninja, pkg-config, GLib and Pixman development files.

TCP and SHM work without RDMA development packages. Configure detects
**librdmacm** and **libibverbs** when both libraries and their headers
are available. Use ``--enable-rdma`` to require RDMA support or
``--disable-rdma`` to build without those dependencies.

GiantVM is included automatically for a single supported native Linux
system target with KVM. Build on each host as follows::

    git clone --branch LTS --single-branch https://github.com/GiantVM/GVM-qemu.git
    cd GVM-qemu
    mkdir -p build
    cd build
    target=$(uname -m)
    ../configure --target-list="${target}-softmmu" \
        --enable-kvm
    ninja -j4
    ./qemu-system-"$target" -accel help
    ./qemu-system-"$target" -help | grep -E 'local-cpu|gvm-transport|shm-path'

The supported native target names are ``x86_64``, ``aarch64`` and
``riscv64``. Check the configure summary for **GiantVM support** and
**RDMA support**. Builds that include multiple system targets omit
GiantVM. Use a separate build directory for each native target.

**Ordinary single-host VM.** Use your usual QEMU command without
``-local-cpu``, ``-gvm-transport`` or ``-shm-path``. This works with
``kvm-gvm`` loaded or unloaded. QEMU skips the GiantVM capability check
and peer setup. KVM leaves the VM unbound to the provider.

**Distributed VM.** Boot the matching host kernel, load ``kvm-gvm`` and
check that the account running QEMU can access ``/dev/kvm``. Use
``-local-cpu`` to assign each process its share of the guest CPUs.


First VM on two hosts
=====================

For a first boot use the script generator above, or try the following
x86-64 TCP example. It uses four vCPUs, 4 GiB of total guest RAM and a
BIOS-bootable Linux disk with a serial console. Prepare a standalone
``guest.qcow2`` in the build directory on host 0. Start both commands
from their respective build directories. Replace the example IPv4
addresses with reachable host addresses, in the same order on both.

**Host 0** owns the boot disk and runs vCPUs 0 and 1. Start it first::

    ./qemu-system-x86_64 -machine q35,kernel-irqchip=split -vga none \
        -accel kvm -cpu host -smp 4 -m 4096 \
        -nodefaults -display none -monitor none -serial stdio -no-reboot \
        -drive if=none,id=d,file=guest.qcow2,format=qcow2,snapshot=on \
        -device virtio-blk-pci,drive=d \
        -gvm-transport tcp \
        -local-cpu "cpus=2,start=0,iplist=192.0.2.1 192.0.2.2"

**Host 1** runs vCPUs 2 and 3. Start it promptly in a second terminal::

    ./qemu-system-x86_64 -machine q35,kernel-irqchip=split -vga none \
        -accel kvm -cpu host -smp 4 -m 4096 \
        -nodefaults -display none -monitor none -serial stdio -no-reboot \
        -gvm-transport tcp \
        -local-cpu "cpus=2,start=2,iplist=192.0.2.1 192.0.2.2"

Log in through host 0's serial console using the account prepared in
the image. Run ``lscpu`` and ``cat /sys/devices/system/cpu/online`` in
the guest. Expect CPUs ``0-3``. Power off from the guest and check that
both QEMU processes exit. The example discards disk changes on exit
because it uses ``snapshot=on``.

Architecture-specific launch choices
------------------------------------

* **x86-64** requires an in-kernel LAPIC. The example uses split irqchip
  mode. With KVM IRQ links a full in-kernel irqchip is also possible.
  See the `x86-64 example <https://giantvm.github.io/#launch-x86-ubuntu>`_.
* **Arm64** uses ``qemu-system-aarch64``, 4 KiB host pages and
  ``-machine virt,gic-version=3,its=off``. Use ``console=ttyAMA0``
  for the `Arm64 direct boot <https://giantvm.github.io/#launch-arm64-ubuntu>`_.
* **RISC-V** uses ``qemu-system-riscv64``, ``-machine virt,aia=none``
  and KVM IRQ links. The `RISC-V example <https://giantvm.github.io/#launch-riscv-ubuntu>`_
  uses direct boot, ``console=ttyS0`` and ``virtio-blk-device``.

For direct boot, use the same kernel, matching initramfs if needed and
kernel command line on every host. Check the root device against the
disk. Only the owner attaches the disk. A custom kernel still needs a
root filesystem.


How the VM is assembled
=======================

CPU placement and NUMA
----------------------

``-smp`` is the global vCPU count and ``-m`` is the global guest RAM size.
``-local-cpu`` selects an equal, contiguous group on each host. For
``cpus=N,start=S`` the local indices are S through S+N-1. The node
index is S/N. S must be aligned to N and N must divide the total.
Supply one IPv4 address per group in node order. Placement uses logical
indices. QEMU passes the corresponding KVM vCPU IDs to the IRQ router.

With no explicit NUMA layout, the automatic topology code associates
each group with a guest NUMA node and splits RAM with the alignment
remainder on the last node. A bare ``-smp N`` can also infer sockets.
Explicit topology takes precedence. Guest NUMA describes locality to
the guest OS. It does not pin host threads or fix DSM page ownership.

The network boot path waits for the remote CPU setup to finish before
releasing the boot CPU. This lets firmware and the guest send startup
events to peers that are ready to receive them.

Transport and guest RAM
-----------------------

``-gvm-transport`` selects the mode for this VM. Use the same mode on
every peer. Without an explicit mode, ``-shm-path`` selects SHM and
other distributed launches default to RDMA if compiled in, or TCP
otherwise. Set the transport explicitly when hosts have different builds.

* **TCP** and **RDMA** use kernel distributed shared memory (DSM).
  QEMU queries ``KVM_CAP_GVM_TRANSPORTS``, selects a backend with
  ``KVM_DSM_SET_TRANSPORT`` and starts DSM with ``KVM_DSM_ENABLE``.
  The kernel fetches pages and invalidates stale copies as needed.
  QEMU uses separate RPC channels for control and emulated I/O.
* **RDMA** requires the host RDMA stack and ``KVM_CAP_GVM_IRQ_RDMA``.
  Change both commands to ``-gvm-transport rdma`` and use the addresses
  of the RDMA interfaces. Peer handshakes still use TCP.
* **SHM** is for two QEMU processes on one machine. A POSIX shared
  memory object backs guest RAM directly and shared queues carry
  messages. ``KVM_GVM_SHM_ENABLE`` pairs the two local VMs. There is
  no network DSM page transfer in this mode.

To try SHM, run the two x86-64 commands on the same machine under the
same user. Replace their final two options with the corresponding pair
below. The ordered loopback addresses identify the two groups. Use a
fresh session name for each pair and ensure sufficient space in
``/dev/shm``.

Process 0::

    -gvm-transport shm -shm-path /gvm-demo \
    -local-cpu "cpus=2,start=0,iplist=127.0.0.1 127.0.0.2"

Process 1::

    -gvm-transport shm -shm-path /gvm-demo \
    -local-cpu "cpus=2,start=2,iplist=127.0.0.1 127.0.0.2"

Interrupts and clocks
---------------------

QEMU exchanges the guest CPU map and peer configuration, then attaches
IRQ links to KVM. KVM handles remote delivery with architecture-specific
events for x86 APICs, Arm GICs and RISC-V harts. The legacy x86 userspace
path is isolated under ``target/i386/gvm/``.

Node 0 provides the clock reference. Peers exchange counter samples
and fit a relationship between local and guest ticks. Guest counter
reads stay local. On x86, QEMU passes TSC samples and rate corrections
to KVM when hardware scaling is available. Arm and RISC-V use bounded
offset corrections with local vCPUs stopped. The clock calibration
protocol is separate from DSM page transfers.

Device ownership and DMA
------------------------

A device backend runs on its owner. Peers exchange PCI descriptions
and expose proxies for remote endpoints. An access to a remote BAR
is routed to the owner. The completion interrupt can target a vCPU
on a different host.

Automatic PCI discovery covers user-created, cold-plugged endpoints
on a root bus. The default list includes ``virtio-blk-pci``,
``virtio-net-pci``, ``virtio-scsi-pci``, ``nvme`` and ``e1000e``.
The current automatic PCI directory supports two to four nodes.
This bound applies to device discovery. It does not define the size
of every CPU or memory configuration. Each device keeps its own
identity in the guest.

A virtqueue kick, the payload and an interrupt take different paths:

1. For an eligible queue, QEMU registers an ioeventfd route. KVM can
   forward a matching doorbell write to the owner's eventfd.
2. The device accesses guest buffers. With DSM active, QEMU uses a
   coherent copy or a pinned mapping. A short-lived scatter/gather
   buffer may use a staged transfer if a direct pin is unavailable.
   A staged device write is copied back on unmap. Persistent ring
   mappings must keep their direct semantics.
3. Completion is delivered through the interrupt route to the target
   vCPU. A queue notification alone never transfers the data buffer.


Source map
==========

Start with ``system/vl.c`` for launch options and ``gvm/core.c`` for
the KVM handshake. These directories contain the GiantVM-specific
implementation::

    gvm/
      topology.c, cpu.c        CPU groups, NUMA and KVM ID mapping
      core.c, gvm-irq.c        Capability checks, VM setup and link attachment
      router.c, messages.h     Peer setup, readiness and message dispatch
      control/lifecycle.c      Shutdown and reset propagation
      transport/
        rpc.c                  Framing, request matching and peer workers
        tcp.c, rdma.c, shm.c   Userspace transport backends
      clock/
        sync.c, fit.h          Sampling and clock model
        counter.c              Arm and RISC-V counter corrections
      device/
        pci.c, rpc.c, io.c     Device directory, proxies and I/O requests
        dma.c                  DSM-aware copies, maps and unmaps
    target/
      i386/gvm/                TSC calibration and legacy x86 routing
      arm/gvm/timer.c          Arm counter access
      riscv/gvm/timer.c        RISC-V timebase and offset

For changes to the QEMU/KVM interface, compare ``linux-headers/linux/kvm.h``
with ``include/uapi/linux/kvm.h`` in GVM-kernel. Regular QEMU integration
points include ``accel/kvm/kvm-all.c``, ``system/physmem.c`` and the
machine initialization code under ``hw/``.


Troubleshooting
===============

* **Unknown GiantVM options:** check the path to the binary, the target
  list and the GiantVM setting in the configure summary.
* **Transport unavailable:** check the running host kernel, provider
  module, KVM access and selected transport on every peer.
* **Waiting for a peer:** compare the ordered address list, CPU groups,
  machine options, transport and revisions. Check both terminals for
  the first error. For SHM, verify the two processes use the same name.
* **Guest cannot mount root:** check disk ownership, image format,
  ``root=``, the VirtIO bus and storage drivers in the guest kernel
  or initramfs.

Report GiantVM issues in the `project tracker <https://github.com/GiantVM/GVM-qemu/issues>`_
with both Git revisions and per-host commands. The original QEMU
documentation follows.


===========
QEMU README
===========

QEMU is a generic and open source machine & userspace emulator and
virtualizer.

QEMU is capable of emulating a complete machine in software without any
need for hardware virtualization support. By using dynamic translation,
it achieves very good performance. QEMU can also integrate with the Xen
and KVM hypervisors to provide emulated hardware while allowing the
hypervisor to manage the CPU. With hypervisor support, QEMU can achieve
near native performance for CPUs. When QEMU emulates CPUs directly it is
capable of running operating systems made for one machine (e.g. an ARMv7
board) on a different machine (e.g. an x86_64 PC board).

QEMU is also capable of providing userspace API virtualization for Linux
and BSD kernel interfaces. This allows binaries compiled against one
architecture ABI (e.g. the Linux PPC64 ABI) to be run on a host using a
different architecture ABI (e.g. the Linux x86_64 ABI). This does not
involve any hardware emulation, simply CPU and syscall emulation.

QEMU aims to fit into a variety of use cases. It can be invoked directly
by users wishing to have full control over its behaviour and settings.
It also aims to facilitate integration into higher level management
layers, by providing a stable command line interface and monitor API.
It is commonly invoked indirectly via the libvirt library when using
open source applications such as oVirt, OpenStack and virt-manager.

QEMU as a whole is released under the GNU General Public License,
version 2. For full licensing details, consult the LICENSE file.


Documentation
=============

Documentation can be found hosted online at
`<https://www.qemu.org/documentation/>`_. The documentation for the
current development version that is available at
`<https://www.qemu.org/docs/master/>`_ is generated from the ``docs/``
folder in the source tree, and is built by `Sphinx
<https://www.sphinx-doc.org/en/master/>`_.


Building
========

QEMU is multi-platform software intended to be buildable on all modern
Linux platforms, OS-X, Win32 (via the Mingw64 toolchain) and a variety
of other UNIX targets. The simple steps to build QEMU are:


.. code-block:: shell

  mkdir build
  cd build
  ../configure
  make

Additional information can also be found online via the QEMU website:

* `<https://wiki.qemu.org/Hosts/Linux>`_
* `<https://wiki.qemu.org/Hosts/Mac>`_
* `<https://wiki.qemu.org/Hosts/W32>`_


Submitting patches
==================

The QEMU source code is maintained under the GIT version control system.

.. code-block:: shell

   git clone https://gitlab.com/qemu-project/qemu.git

When submitting patches, one common approach is to use 'git
format-patch' and/or 'git send-email' to format & send the mail to the
qemu-devel@nongnu.org mailing list. All patches submitted must contain
a 'Signed-off-by' line from the author. Patches should follow the
guidelines set out in the `style section
<https://www.qemu.org/docs/master/devel/style.html>`_ of
the Developers Guide.

Additional information on submitting patches can be found online via
the QEMU website:

* `<https://wiki.qemu.org/Contribute/SubmitAPatch>`_
* `<https://wiki.qemu.org/Contribute/TrivialPatches>`_

The QEMU website is also maintained under source control.

.. code-block:: shell

  git clone https://gitlab.com/qemu-project/qemu-web.git

* `<https://www.qemu.org/2017/02/04/the-new-qemu-website-is-up/>`_

A 'git-publish' utility was created to make above process less
cumbersome, and is highly recommended for making regular contributions,
or even just for sending consecutive patch series revisions. It also
requires a working 'git send-email' setup, and by default doesn't
automate everything, so you may want to go through the above steps
manually for once.

For installation instructions, please go to:

*  `<https://github.com/stefanha/git-publish>`_

The workflow with 'git-publish' is:

.. code-block:: shell

  $ git checkout master -b my-feature
  $ # work on new commits, add your 'Signed-off-by' lines to each
  $ git publish

Your patch series will be sent and tagged as my-feature-v1 if you need to refer
back to it in the future.

Sending v2:

.. code-block:: shell

  $ git checkout my-feature # same topic branch
  $ # making changes to the commits (using 'git rebase', for example)
  $ git publish

Your patch series will be sent with 'v2' tag in the subject and the git tip
will be tagged as my-feature-v2.

Bug reporting
=============

The QEMU project uses GitLab issues to track bugs. Bugs
found when running code built from QEMU git or upstream released sources
should be reported via:

* `<https://gitlab.com/qemu-project/qemu/-/issues>`_

If using QEMU via an operating system vendor pre-built binary package, it
is preferable to report bugs to the vendor's own bug tracker first. If
the bug is also known to affect latest upstream code, it can also be
reported via GitLab.

For additional information on bug reporting consult:

* `<https://wiki.qemu.org/Contribute/ReportABug>`_


ChangeLog
=========

For version history and release notes, please visit
`<https://wiki.qemu.org/ChangeLog/>`_ or look at the git history for
more detailed information.


Contact
=======

The QEMU community can be contacted in a number of ways, with the two
main methods being email and IRC:

* `<mailto:qemu-devel@nongnu.org>`_
* `<https://lists.nongnu.org/mailman/listinfo/qemu-devel>`_
* #qemu on irc.oftc.net

Information on additional methods of contacting the community can be
found online via the QEMU website:

* `<https://wiki.qemu.org/Contribute/StartHere>`_
