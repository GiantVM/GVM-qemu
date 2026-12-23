/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Hand one independent, ordered control stream per peer to KVM. */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "sysemu/kvm.h"
#include "hw/i386/x86.h"
#include "interrupt-router.h"
#include "gvm-transport.h"
#include <linux/kvm.h>

#define IRQ_PORT 47853
typedef struct IrqHello {
    uint32_t version, node, nodes, cpus, split;
} IrqHello;

static void irq_error(const char *why)
{
    error_report("GiantVM IRQ setup failed on port %d: %s", IRQ_PORT, why);
    exit(EXIT_FAILURE);
}

void gvm_irq_start(unsigned node)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    uint32_t n;
    char **ips = get_cluster_iplist(&n);
    g_autofree int *fds = g_new(int, n);
    g_autofree uint32_t *other = g_new(uint32_t, ms->smp.cpus);
    g_autofree uint32_t *ids = g_new(uint32_t, ms->smp.cpus);
    struct kvm_gvm_irq_links cfg = {
        .nodes = n, .cpus = ms->smp.cpus,
        .fds = (uintptr_t)fds, .apic_ids = (uintptr_t)ids,
    };
    bool rdma = !gvm_transport_tcp;
    IrqHello hello = {
        rdma ? 0x49525103 : 0x49525102, node, n, ms->smp.cpus,
        kvm_irqchip_is_split(),
    };
    int listener = gvm_tcp_listen(ips[node], IRQ_PORT);

    if (listener < 0) {
        irq_error(strerror(-listener));
    }
    for (unsigned i = 0; i < n; i++) {
        fds[i] = -1;
    }
    for (unsigned i = 0; i < ms->smp.cpus; i++) {
        ids[i] = x86_cpu_apic_id_from_index(X86_MACHINE(ms), i);
    }
    for (unsigned i = 0; i < n; i++) {
        IrqHello peer;
        struct sockaddr_in addr;
        socklen_t len = sizeof(addr);
        int fd;

        if (i == node) {
            continue;
        }
        fd = i < node ? gvm_tcp_connect_from(ips[node], ips[i], IRQ_PORT) :
                        gvm_tcp_accept(listener);
        if (fd < 0) {
            irq_error(strerror(-fd));
        }
        if (gvm_tcp_send_frame(fd, &hello, sizeof(hello), 5000) ||
            gvm_tcp_recv_frame(fd, &peer, sizeof(peer), 5000) != sizeof(peer) ||
            peer.version != hello.version || peer.nodes != n ||
            peer.cpus != hello.cpus || peer.split != hello.split ||
            peer.node >= n || peer.node == node || fds[peer.node] != -1 ||
            (i < node ? peer.node != i : peer.node < node) ||
            getpeername(fd, (struct sockaddr *)&addr, &len) ||
            addr.sin_addr.s_addr != inet_addr(ips[peer.node])) {
            irq_error("inconsistent peer, topology or irqchip mode");
        }
        size_t bytes = sizeof(*ids) * ms->smp.cpus;

        if (gvm_tcp_send_frame(fd, ids, bytes, 5000) ||
            gvm_tcp_recv_frame(fd, other, bytes, 5000) != bytes ||
            memcmp(ids, other, bytes)) {
            irq_error("owners have different APIC IDs");
        }
        fds[peer.node] = fd;
    }
    close(listener);
    int ret = kvm_vm_ioctl(kvm_state, rdma ? KVM_GVM_IRQ_RDMA_LINKS :
                           KVM_GVM_IRQ_LINKS, &cfg);
    if (ret < 0) {
        irq_error(strerror(-ret));
    }
    for (unsigned i = 0; i < n; i++) {
        if (i != node) {
            close(fds[i]);
        }
    }
    info_report("GiantVM IRQ routing in KVM, transport=%s, irqchip=%s",
                rdma ? "rdma" : "tcp",
                kvm_irqchip_is_split() ? "split" : "on");
}
