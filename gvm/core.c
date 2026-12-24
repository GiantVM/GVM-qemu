/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "gvm/topology.h"
#include "qemu/error-report.h"
#include "hw/boards.h"
#include "sysemu/kvm.h"
#include "gvm/router.h"
#include "gvm/transport/transport.h"

bool kvm_gvm_supported(bool shm, bool tcp)
{
    unsigned int required = shm ? KVM_GVM_CAP_SHM :
                            tcp ? KVM_GVM_CAP_TCP : KVM_GVM_CAP_RDMA;
    int caps = kvm_check_extension(kvm_state, KVM_CAP_GVM_TRANSPORTS);

    if (caps) {
        return (caps & required) != 0;
    }
#if defined(TARGET_AARCH64) || defined(TARGET_RISCV)
    return false;
#else
    /* Older LTS modules report only DSM. The per-VM ioctl still has to
     * succeed before the VM can start, including for shared memory. */
    return kvm_check_extension(kvm_state, KVM_CAP_X86_DSM) > 0;
#endif
}

unsigned int kvm_gvm_start(MachineState *machine)
{
    unsigned int node = gvm_node_id(machine);
    struct kvm_dsm_params params = { 0 };

    if (machine->shm_path) {
        struct kvm_gvm_shm shared = {
            .flags = machine->gvm_irq_links ? KVM_GVM_SHM_IRQ : 0,
            .fd = gvm_shm_session_fd(),
            .node = node,
            .nodes = machine->qemu_nums,
        };
        int ret = kvm_vm_ioctl(kvm_state, KVM_GVM_SHM_ENABLE, &shared);
        if (ret < 0) {
            error_report("Enable shared-memory CPU coordination: %s",
                         strerror(-ret));
            exit(EXIT_FAILURE);
        }
        return node;
    }

    params.dsm_index = node;
    params.cluster_iplist = (void *) get_cluster_iplist(&params.cluster_iplist_len);
    uint32_t method = gvm_transport_tcp ? KVM_DSM_TRANSPORT_TCP :
                                        KVM_DSM_TRANSPORT_RDMA;
    int ret = kvm_vm_ioctl(kvm_state, KVM_DSM_SET_TRANSPORT, &method);
    if (ret < 0) {
        error_report("Select KVM DSM method=%s failed: %s; load KVM "
                     "with runtime transport support",
                     gvm_transport_method(), strerror(-ret));
        exit(EXIT_FAILURE);
    }
    if (method == KVM_DSM_TRANSPORT_RDMA &&
        (!machine->gvm_irq_links ||
         kvm_check_extension(kvm_state, KVM_CAP_GVM_IRQ_RDMA) <= 0)) {
        error_report("RDMA interrupts require KVM_CAP_GVM_IRQ_RDMA");
        exit(EXIT_FAILURE);
    }
    ret = kvm_vm_ioctl(kvm_state, KVM_DSM_ENABLE, &params);
    if (ret < 0) {
        error_report("Enable kernel DSM failed: %s", strerror(-ret));
        exit(EXIT_FAILURE);
    }
    machine->gvm_dma = machine->gvm_irq_links &&
        kvm_check_extension(kvm_state, KVM_CAP_GVM_DMA) > 0;
    return node;
}
