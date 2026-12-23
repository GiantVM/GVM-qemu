#include "qemu/osdep.h"
#include "gvm/topology.h"
#include "qemu/error-report.h"
#include "hw/core/cpu.h"
#include "gvm/router.h"
#include "target/i386/gvm/legacy.h"
#include "hw/boards.h"
#include "gvm/messages.h"
#include "hw/intc/ioapic.h"
#include "hw/i386/kvm/clock.h"
#include "sysemu/kvm.h"
#include "qemu/main-loop.h"

/* Legacy split-irqchip and kvmclock wire IDs. */
enum {
    SIPI = 5,
    X2APIC,
    APIC_BASE,
    IOAPIC_INI = 10,
    IOAPIC,
    KVMCLOCK,
    INI_ROUTER,
};

static int kvm_x2apic_handle(int cpu_index, uint64_t data)
{
    int fd;
    struct kvm_x2apic_params x2apic = {
        .vcpu_id = cpu_index,
        .data = data,
    };

    fd = kvm_vm_ioctl(kvm_state, KVM_DSM_X2APIC, &x2apic);

    return fd;
}


static int kvm_dipi_forwarding(int cpu_index, uint32_t val, uint32_t val2, uint32_t dest_id)
{
    int fd;
    struct kvm_dipi_params dipi = {
        .vcpu_id = cpu_index,
        .val = val,
        .val2 = val2,
        .dest_id = dest_id,
    };

    fd = kvm_vm_ioctl(kvm_state, KVM_DSM_IPI, &dipi);

    return fd;
}

static int kvm_apic_base_handle(int cpu_index, int host, uint32_t index, uint64_t data)
{
    int fd;
    struct kvm_apic_base_params x2_base = {
        .vcpu_id = cpu_index,
        .host = (bool)host,
        .index = index,
        .data = data,
    };

    fd = kvm_vm_ioctl(kvm_state, KVM_DSM_APIC_BASE, &x2_base);

    return fd;
}

static int kvm_ioapic_irq_handle(int irq, int level)
{
    int fd;

    fd = kvm_set_irq(kvm_state, irq, level);

    return fd;
}

static int kvm_ioapic_router_handle(struct kvm_irq_routing *routing)
{
    int fd;

    fd = kvm_vm_ioctl(kvm_state, KVM_SET_GSI_ROUTING, routing);

    return fd;
}


int gvm_x86_receive(int peer_id, GvmRpcHeader *hdr,
                       uint8_t *ptr, int cpu_index)
{
    switch (hdr->msg_type) {
    case SIPI: {
        if (hdr->data_len != sizeof(int32_t) + 12) {
            return -EINVAL;
        }
        uint32_t val = *(uint32_t*)ptr;
        ptr += sizeof(uint32_t);
        uint32_t val2 = *(uint32_t*)ptr;
        ptr += sizeof(uint32_t);
        uint32_t dest_id = *(uint32_t*)ptr;

        int ret = kvm_dipi_forwarding(cpu_index, val, val2,dest_id);
        if (ret < 0) {
            error_report("KVM DSM IPI fail");
        }
        break;
    }

    case X2APIC: {
        if (hdr->data_len != sizeof(int32_t) + 8) {
            return -EINVAL;
        }
        __u64 x2data;
        memcpy(&x2data, ptr, sizeof(x2data));
        int ret = kvm_x2apic_handle(cpu_index, x2data);
        if (ret < 0) {
            error_report("KVM DSM x2apic fail");
        }
        break;
    }

    case APIC_BASE: {
        if (hdr->data_len != sizeof(int32_t) + 16) {
            return -EINVAL;
        }
        int host = *(int*)ptr;
        ptr += sizeof(int);
        uint32_t base_index = *(uint32_t*)ptr;
        ptr += sizeof(uint32_t);
        __u64 base_data;
        memcpy(&base_data, ptr, sizeof(base_data));

        int ret = kvm_apic_base_handle(cpu_index, host, base_index, base_data);
        if (ret < 0) {
            error_report("KVM DSM APIC_BASE fail");
        }
        break;
    }

    case IOAPIC_INI: {
        if (hdr->data_len != sizeof(int32_t) + 8) {
            return -EINVAL;
        }
        uint32_t val = *(uint32_t*)ptr;
        ptr += sizeof(uint32_t);
        uint32_t val2 = *(uint32_t*)ptr;

        kvm_ioapic_irq_handle(val, val2);
        break;
    }

    case IOAPIC: {
        if (hdr->data_len != sizeof(int32_t) + 4) {
            return -EINVAL;
        }
        int isrv = *(int*)ptr;
        ioapic_eoi_broadcast(isrv);
        break;
    }

    case KVMCLOCK: {
        if (hdr->data_len != sizeof(int32_t) + 0) {
            return -EINVAL;
        }
        uint64_t kvmclock = kvmclock_getclock();
        gvm_rpc_send_response(peer_id, KVMCLOCK, hdr->sequence,
                                  &kvmclock, sizeof(kvmclock));
        break;
    }

    case INI_ROUTER: {
        if (hdr->data_len < sizeof(int32_t) + 8) {
            return -EINVAL;
        }
        uint32_t nr = *(uint32_t*)ptr;
        ptr += sizeof(uint32_t);
        uint32_t flags = *(uint32_t*)ptr;
        ptr += sizeof(uint32_t);

        size_t remaining = hdr->data_len - 3 * sizeof(uint32_t);
        struct kvm_irq_routing *routing;

        if (nr > remaining / (6 * sizeof(uint32_t))) {
            return -EINVAL;
        }
        routing = g_malloc0(sizeof(*routing) + nr * sizeof(routing->entries[0]));
        routing->nr = nr;
        routing->flags = flags;

        for (uint32_t i = 0; i < nr; i++) {
            struct kvm_irq_routing_entry *entry = &(routing->entries[i]);
            if (remaining < 6 * sizeof(uint32_t)) {
                g_free(routing);
                return -EINVAL;
            }
            remaining -= 6 * sizeof(uint32_t);
            entry->gsi = *(uint32_t*)ptr;
            ptr += sizeof(uint32_t);
            entry->type = *(uint32_t*)ptr;
            ptr += sizeof(uint32_t);
            entry->flags = *(uint32_t*)ptr;
            ptr += sizeof(uint32_t);
            entry->pad = *(uint32_t*)ptr;
            ptr += sizeof(uint32_t);

            switch (entry->type) {
            case KVM_IRQ_ROUTING_IRQCHIP:
                entry->u.irqchip.irqchip = *(uint32_t*)ptr;
                ptr += sizeof(uint32_t);
                entry->u.irqchip.pin = *(uint32_t*)ptr;
                ptr += sizeof(uint32_t);
                break;
            case KVM_IRQ_ROUTING_MSI:
                if (remaining < 2 * sizeof(uint32_t)) {
                    g_free(routing);
                    return -EINVAL;
                }
                remaining -= 2 * sizeof(uint32_t);
                entry->u.msi.address_lo = *(uint32_t*)ptr;
                ptr += sizeof(uint32_t);
                entry->u.msi.address_hi = *(uint32_t*)ptr;
                ptr += sizeof(uint32_t);
                entry->u.msi.data = *(uint32_t*)ptr;
                ptr += sizeof(uint32_t);
                entry->u.msi.pad = *(uint32_t*)ptr;
                ptr += sizeof(uint32_t);
                break;
            default:
                error_report("Unknown router type[%u]", entry->type);
                g_free(routing);
                return -1;
            }
        }

        kvm_ioapic_router_handle(routing);

        g_free(routing);
        break;
    }
    default:
        return -EINVAL;
    }
    return 0;
}

void startup_forwarding(int cpu_index, uint32_t val, uint32_t val2,uint32_t dest_id)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    MachineState *ms = MACHINE(qdev_get_machine());

    size_t data_size = sizeof(int32_t) + sizeof(uint32_t) * 3;
    uint8_t *msg_data = g_malloc(data_size);

    uint8_t *ptr = msg_data;
    *(int32_t*)ptr = cpu_index;
    ptr += sizeof(int32_t);
    *(uint32_t*)ptr = val;
    ptr += sizeof(uint32_t);
    *(uint32_t*)ptr = val2;
    ptr += sizeof(uint32_t);
    *(uint32_t*)ptr = dest_id;
    for (int i = 0; i < ms->qemu_nums; i++) {
        /* The wire ID is an APIC ID and may have topology holes. */
        if (i == gvm_node_id(ms)) {
            continue;
        }
        else
        {
            gvm_rpc_send_request(i, SIPI, msg_data, data_size);
        }

    }
    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void x2apic_forwarding(int cpu_index, __u64 data)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    MachineState *ms = MACHINE(qdev_get_machine());

    size_t data_size = sizeof(int32_t) + sizeof(__u64);
    uint8_t *msg_data = g_malloc(data_size);

    uint8_t *ptr = msg_data;
    *(int32_t*)ptr = cpu_index;
    ptr += sizeof(int32_t);
    memcpy(ptr, &data, sizeof(data));

    for (int i = 0; i < ms->qemu_nums; i++) {
        /* The wire ID is an APIC ID and may have topology holes. */
        if (i == gvm_node_id(ms)) {
            continue;
        }
        gvm_rpc_send_request(i, X2APIC, msg_data, data_size);
    }

    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void apic_base_forwarding(int cpu_index, bool host, uint32_t index, __u64 data)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    MachineState *ms = MACHINE(qdev_get_machine());

    size_t data_size = sizeof(int32_t) + sizeof(int) + sizeof(uint32_t) + sizeof(__u64);
    uint8_t *msg_data = g_malloc(data_size);

    uint8_t *ptr = msg_data;
    *(int32_t*)ptr = cpu_index;
    ptr += sizeof(int32_t);
    *(int*)ptr = (int)host;
    ptr += sizeof(int);
    *(uint32_t*)ptr = index;
    ptr += sizeof(uint32_t);
    memcpy(ptr, &data, sizeof(data));

    for (int i = 0; i < ms->qemu_nums; i++) {
        /* The wire ID is an APIC ID and may have topology holes. */
        if (i == gvm_node_id(ms)) {
            continue;
        }
        gvm_rpc_send_request(i, APIC_BASE, msg_data, data_size);
    }

    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void ioapic_irq_forwarding(int irq, int level)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    MachineState *ms = MACHINE(qdev_get_machine());

    size_t data_size = sizeof(int32_t) + sizeof(int) * 2;
    uint8_t *msg_data = g_malloc(data_size);

    uint8_t *ptr = msg_data;
    *(int32_t*)ptr = CPU_INDEX_ANY;
    ptr += sizeof(int32_t);
    *(int*)ptr = irq;
    ptr += sizeof(int);
    *(int*)ptr = level;

    for (int i = 1; i < ms->qemu_nums; i++) {
        gvm_rpc_send_request(i, IOAPIC_INI, msg_data, data_size);
    }

    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void ioapic_router_forwarding(struct kvm_irq_routing *routing)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    MachineState *ms = MACHINE(qdev_get_machine());

    size_t data_size = sizeof(int32_t) + sizeof(uint32_t) * 2;
    for (uint32_t i = 0; i < routing->nr; i++) {
        data_size += sizeof(uint32_t) * 4;
        switch (routing->entries[i].type) {
        case KVM_IRQ_ROUTING_IRQCHIP:
            data_size += sizeof(uint32_t) * 2;
            break;
        case KVM_IRQ_ROUTING_MSI:
            data_size += sizeof(uint32_t) * 4;
            break;
        }
    }

    uint8_t *msg_data = g_malloc(data_size);
    uint8_t *ptr = msg_data;

    *(int32_t*)ptr = CPU_INDEX_ANY;
    ptr += sizeof(int32_t);
    *(uint32_t*)ptr = routing->nr;
    ptr += sizeof(uint32_t);
    *(uint32_t*)ptr = routing->flags;
    ptr += sizeof(uint32_t);

    for (uint32_t i = 0; i < routing->nr; i++) {
        struct kvm_irq_routing_entry *entry = &(routing->entries[i]);

        *(uint32_t*)ptr = entry->gsi;
        ptr += sizeof(uint32_t);
        *(uint32_t*)ptr = entry->type;
        ptr += sizeof(uint32_t);
        *(uint32_t*)ptr = entry->flags;
        ptr += sizeof(uint32_t);
        *(uint32_t*)ptr = entry->pad;
        ptr += sizeof(uint32_t);

        switch (entry->type) {
        case KVM_IRQ_ROUTING_IRQCHIP:
            *(uint32_t*)ptr = entry->u.irqchip.irqchip;
            ptr += sizeof(uint32_t);
            *(uint32_t*)ptr = entry->u.irqchip.pin;
            ptr += sizeof(uint32_t);
            break;
        case KVM_IRQ_ROUTING_MSI:
            *(uint32_t*)ptr = entry->u.msi.address_lo;
            ptr += sizeof(uint32_t);
            *(uint32_t*)ptr = entry->u.msi.address_hi;
            ptr += sizeof(uint32_t);
            *(uint32_t*)ptr = entry->u.msi.data;
            ptr += sizeof(uint32_t);
            *(uint32_t*)ptr = entry->u.msi.pad;
            ptr += sizeof(uint32_t);
            break;
        }
    }

    for (int i = 1; i < ms->qemu_nums; i++) {
        gvm_rpc_send_request(i, INI_ROUTER, msg_data, data_size);
    }

    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void eoi_forwarding(int isrv)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    size_t data_size = sizeof(int32_t) + sizeof(int);
    uint8_t *msg_data = g_malloc(data_size);

    uint8_t *ptr = msg_data;
    *(int32_t*)ptr = CPU_INDEX_ANY;
    ptr += sizeof(int32_t);
    *(int*)ptr = isrv;

    gvm_rpc_send_request(0, IOAPIC, msg_data, data_size);

    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void kvmclock_fetching(uint64_t *kvmclock)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    size_t data_size = sizeof(int32_t);
    uint8_t *msg_data = g_malloc(data_size);

    *(int32_t*)msg_data = CPU_INDEX_ANY;

    size_t resp_len;
    gvm_rpc_call(0, KVMCLOCK, msg_data, data_size,
                            kvmclock, sizeof(*kvmclock), &resp_len, 30000);

    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}
