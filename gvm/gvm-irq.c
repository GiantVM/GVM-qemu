/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Hand one independent, ordered control stream per peer to KVM. */
#include "qemu/osdep.h"
#include "gvm/topology.h"
#include "qemu/error-report.h"
#include "sysemu/kvm.h"
#include "hw/boards.h"
#include "gvm/router.h"
#include "gvm/transport/transport.h"
#include <linux/kvm.h>

#define IRQ_PORT 47853
#define NOTIFY_PORT 47854

bool gvm_notify_capable;
bool gvm_notify_active;
typedef struct IrqHello {
    uint32_t version, node, nodes, cpus, split;
} IrqHello;

static void link_error(int port, const char *why)
{
    error_report("GiantVM link setup failed on port %d: %s", port, why);
    exit(EXIT_FAILURE);
}

static void start_links(unsigned node, bool notify)
{
    int port = notify ? NOTIFY_PORT : IRQ_PORT;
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
#ifdef TARGET_AARCH64
    hello.version ^= 0x780000;
#elif defined(TARGET_RISCV)
    hello.version ^= 0x720000;
#endif
    /* Both kernels must agree on the ordered APIC-base message. */
    if (kvm_check_extension(kvm_state, KVM_CAP_GVM_IRQ_APIC_BASE) > 0) {
        hello.version ^= 0x20000;
    }
    if (ms->gvm_dma) {
        hello.version ^= 0x40000;
    }
    if (notify) {
        hello.version ^= 0x10000;
    }
    int listener = gvm_tcp_listen(ips[node], port);

    if (listener < 0) {
        link_error(port, strerror(-listener));
    }
    for (unsigned i = 0; i < n; i++) {
        fds[i] = -1;
    }
    gvm_cpu_ids(ms, ids);
    for (unsigned i = 0; i < n; i++) {
        IrqHello peer;
        struct sockaddr_in addr;
        socklen_t len = sizeof(addr);
        int fd;

        if (i == node) {
            continue;
        }
        fd = i < node ? gvm_tcp_connect_from(ips[node], ips[i], port) :
                        gvm_tcp_accept(listener);
        if (fd < 0) {
            link_error(port, strerror(-fd));
        }
        if (gvm_tcp_send_frame(fd, &hello, sizeof(hello), 5000) ||
            gvm_tcp_recv_frame(fd, &peer, sizeof(peer), 5000) != sizeof(peer) ||
            peer.version != hello.version || peer.nodes != n ||
            peer.cpus != hello.cpus || peer.split != hello.split ||
            peer.node >= n || peer.node == node || fds[peer.node] != -1 ||
            (i < node ? peer.node != i : peer.node < node) ||
            getpeername(fd, (struct sockaddr *)&addr, &len) ||
            addr.sin_addr.s_addr != inet_addr(ips[peer.node])) {
            link_error(port, "inconsistent peer, topology or irqchip mode");
        }
        size_t bytes = sizeof(*ids) * ms->smp.cpus;

        if (gvm_tcp_send_frame(fd, ids, bytes, 5000) ||
            gvm_tcp_recv_frame(fd, other, bytes, 5000) != bytes ||
            memcmp(ids, other, bytes)) {
            link_error(port, "owners have different vCPU IDs");
        }
        fds[peer.node] = fd;
    }
    close(listener);
#if defined(TARGET_AARCH64) || defined(TARGET_RISCV)
    if (!notify) {
#ifdef TARGET_RISCV
        int rc = gvm_riscv_counter_init(node);
#else
        int rc = gvm_arm_counter_init(node);
#endif

        if (rc < 0) {
            link_error(port, strerror(-rc));
        }
    }
#endif
    unsigned long cmd = rdma ? KVM_GVM_IRQ_RDMA_LINKS : KVM_GVM_IRQ_LINKS;
    int ret = kvm_vm_ioctl(kvm_state, notify ? KVM_GVM_NOTIFY_LINKS : cmd,
                           &cfg);
    if (ret < 0) {
        link_error(port, strerror(-ret));
    }
    for (unsigned i = 0; i < n; i++) {
        if (i != node) {
            close(fds[i]);
        }
    }
    if (notify) {
        gvm_notify_active = true;
        info_report("GiantVM remote ioeventfd in KVM, transport=%s",
                    rdma ? "rdma" : "tcp");
        return;
    }
    info_report("GiantVM IRQ routing in KVM, transport=%s, irqchip=%s",
                rdma ? "rdma" : "tcp",
                !kvm_irqchip_in_kernel() ? "userspace" :
                kvm_irqchip_is_split() ? "split" : "on");
}


void gvm_irq_start(unsigned node)
{
    if (gvm_transport_shm) {
        MachineState *ms = MACHINE(qdev_get_machine());
        g_autofree uint32_t *ids = g_new(uint32_t, ms->smp.cpus);
        struct kvm_gvm_irq_links cfg = {
            .nodes = ms->qemu_nums, .cpus = ms->smp.cpus,
            .apic_ids = (uintptr_t)ids,
        };
        int ret;

        gvm_cpu_ids(ms, ids);
        ret = kvm_vm_ioctl(kvm_state, KVM_GVM_IRQ_LINKS, &cfg);
        if (ret < 0) {
            error_report("GiantVM SHM IRQ setup failed: %s", strerror(-ret));
            exit(EXIT_FAILURE);
        }
        info_report("GiantVM IRQ routing in KVM, transport=shm, irqchip=%s",
                    !kvm_irqchip_in_kernel() ? "userspace" :
                    kvm_irqchip_is_split() ? "split" : "on");
        return;
    }
    start_links(node, false);
    gvm_notify_capable =
        kvm_check_extension(kvm_state, KVM_CAP_GVM_IOEVENTFD) > 0;
}

void gvm_notify_start(unsigned node)
{
    start_links(node, true);
}
