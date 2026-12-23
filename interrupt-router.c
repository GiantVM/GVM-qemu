#include "qemu/osdep.h"
#include <linux/kvm.h>
#include "sysemu/sysemu.h"
#include "sysemu/runstate.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qemu/error-report.h"
#include "hw/i386/apic.h"
#include "hw/intc/ioapic.h"
#include "hw/i386/kvm/clock.h"
#include "hw/core/cpu.h"
#include "exec/memory.h"
#include "exec/address-spaces.h"
#include "interrupt-router.h"
#include "qom/object_interfaces.h"
#include "hw/boards.h"
#include "migration/rdma-gvm.h"
#include "migration/gvm-transport.h"
#include "migration/gvm-private-io.h"
#include "hw/pci/distributed-device.h"
#include "hw/timer/gvm-hpet.h"
#include "sysemu/kvm.h"
#include "qemu/main-loop.h"

// #define RDMA_DEBUG

#define		APIC_ICR_BUSY		0x01000

#ifdef RDMA_DEBUG
#define debugf(...) printf(__VA_ARGS__)
#else
#define debugf(...) do {} while(0)
#endif

#define ROUTER_BUFFER_SIZE 4096
#define CPU_INDEX_ANY -1

/* 消息类型定义 */
enum forward_type {
    PIO = 1,
    MMIO,
    LAPIC,
    SPECIAL_INT,
    SIPI,
    X2APIC,
    APIC_BASE,
    INIT_LEVEL_DEASSERT,
    FIXED_INT,
    IOAPIC_INI,
    IOAPIC,
    KVMCLOCK,
    INI_ROUTER,
    SHUTDOWN,
    RESET,
    EXIT,
    DDEV_PCI,
    DDEV_DIRECTORY,
    DDEV_INTX,
    DDEV_MSI,
    DDEV_DIRECTORY_UPDATE,
    DDEV_DIRECTORY_ACK,
    GVM_PRIVATE_IO_READY,
};


typedef struct DDevDirectoryRequest {
    uint32_t offset, size;
} DDevDirectoryRequest;
typedef struct DDevDirectoryResponse {
    int32_t status;
    uint32_t size;
    uint8_t data[DDEV_DIRECTORY_CHUNK];
} DDevDirectoryResponse;

typedef struct DDevDirectoryUpdate {
    uint64_t serial;
    uint32_t device_id, size;
    uint8_t data[DDEV_DIRECTORY_UPDATE_SIZE];
} DDevDirectoryUpdate;

typedef struct DDevDirectoryAck {
    uint64_t serial;
    int32_t status;
    uint32_t reserved;
} DDevDirectoryAck;

static int ddev_notify(unsigned peer, uint16_t type, const void *payload,
                        size_t size)
{
    uint8_t data[MAX_MSG_DATA_SIZE];
    int32_t cpu = CPU_INDEX_ANY;

    if (size > sizeof(data) - sizeof(cpu)) {
        return -EMSGSIZE;
    }
    memcpy(data, &cpu, sizeof(cpu));
    memcpy(data + sizeof(cpu), payload, size);
    return rdma_router_notify(peer, type, data, size + sizeof(cpu));
}

/* Startup-only rendezvous, before either peer connects its private I/O lane. */
static unsigned private_io_ready_mask;

int gvm_private_io_listeners_ready(unsigned local, unsigned nodes)
{
    uint32_t version = 1;
    unsigned peers;
    int64_t deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

    if (!nodes || nodes > 31 || local >= nodes) {
        return -EINVAL;
    }
    peers = ((1U << nodes) - 1) & ~(1U << local);
    for (unsigned peer = 0; peer < nodes; peer++) {
        if (peer != local) {
            int ret = ddev_notify(peer, GVM_PRIVATE_IO_READY,
                                  &version, sizeof(version));
            if (ret < 0) {
                return ret;
            }
        }
    }
    while ((qatomic_read(&private_io_ready_mask) & peers) != peers) {
        if (g_get_monotonic_time() >= deadline) {
            return -ETIMEDOUT;
        }
        g_usleep(1000);
    }
    return 0;
}

/* Runs directly in the CQ receive thread, never under the BQL. */
static int handle_directory_control(int peer, rdma_msg_header_t *hdr,
                                    void *data)
{
    uint8_t *payload = data;
    if (hdr->msg_type == GVM_PRIVATE_IO_READY) {
        uint32_t version;
        if (peer < 0 || peer >= 31 || hdr->flags != 1 ||
            hdr->data_len != sizeof(int32_t) + sizeof(version)) {
            error_report("GVM private I/O: malformed listener-ready message");
            exit(EXIT_FAILURE);
        }
        memcpy(&version, payload + sizeof(int32_t), sizeof(version));
        if (version != 1) {
            error_report("GVM private I/O: incompatible listener-ready version");
            exit(EXIT_FAILURE);
        }
        qatomic_or(&private_io_ready_mask, 1U << peer);
        return 1;
    }
    if ((hdr->msg_type == SHUTDOWN || hdr->msg_type == EXIT) &&
        hdr->flags == 1 && hdr->data_len == sizeof(int32_t)) {
        /* Observe lifecycle intent before EOF can overtake the worker. */
        qatomic_set(&gvm_transport_stopping, true);
        return 0;
    }
    if (hdr->msg_type != DDEV_DIRECTORY_UPDATE &&
        hdr->msg_type != DDEV_DIRECTORY_ACK) {
        return 0;
    }
    if (!ddev_pci_enabled() || hdr->flags != 1 ||
        hdr->data_len < sizeof(int32_t)) {
        error_report("Distributed device PCI: malformed directory control message");
        exit(EXIT_FAILURE);
    }
    payload += sizeof(int32_t);
    if (hdr->msg_type == DDEV_DIRECTORY_UPDATE) {
        DDevDirectoryUpdate update;
        DDevDirectoryAck ack = { 0 };
        if (hdr->data_len != sizeof(int32_t) + sizeof(update)) {
            error_report("Distributed device PCI: malformed directory update");
            exit(EXIT_FAILURE);
        }
        memcpy(&update, payload, sizeof(update));
        ack.serial = update.serial;
        ack.status = ddev_pci_directory_update_dispatch(peer, update.device_id,
                                                       update.data,
                                                       update.size);
        if (ddev_notify(peer, DDEV_DIRECTORY_ACK, &ack, sizeof(ack)) < 0) {
            error_report("Distributed device PCI: directory acknowledgement failed");
            exit(EXIT_FAILURE);
        }
    } else {
        DDevDirectoryAck ack;
        if (hdr->data_len != sizeof(int32_t) + sizeof(ack)) {
            error_report("Distributed device PCI: malformed directory acknowledgement");
            exit(EXIT_FAILURE);
        }
        memcpy(&ack, payload, sizeof(ack));
        ddev_pci_directory_ack_dispatch(peer, ack.serial, ack.status);
    }
    return 1;
}

int ddev_pci_directory_push(unsigned peer, uint64_t serial, unsigned device_id,
                            const void *data, unsigned size)
{
    DDevDirectoryUpdate update = {
        .serial = serial, .device_id = device_id, .size = size,
    };
    if (size != sizeof(update.data)) {
        return -EINVAL;
    }
    memcpy(update.data, data, size);
    return ddev_notify(peer, DDEV_DIRECTORY_UPDATE, &update, sizeof(update));
}

QemuMutex ipi_mutex;
QemuMutex io_forwarding_mutex;

static uint32_t router_hosts_num = 0;
static char **router_hosts = NULL;

/* ============ 辅助函数 ============ */

int parse_cluster_iplist(const char *cluster_iplist)
{
    int ret = 0, ip_num = 0, i;

    if (cluster_iplist == NULL) {
        ret = -EINVAL;
        goto out;
    }

    for (i = 0; cluster_iplist[i] != '\0'; i++) {
        if (isspace(cluster_iplist[i]))
            ip_num++;
        else if (!(isdigit(cluster_iplist[i]) || cluster_iplist[i] == '.')) {
            ret = -EINVAL;
            goto out;
        }
    }
    router_hosts_num = ++ip_num;

    router_hosts = (char **)g_malloc0(sizeof(char *) * ip_num);

    char *temp_iplist = (char *)g_malloc(strlen(cluster_iplist) + 1);
    strcpy(temp_iplist, cluster_iplist);
    char *parse_ip = strtok(temp_iplist, " ");
    i = 0;
    while (parse_ip != NULL) {
        char *ip = (char *)g_malloc(20);
        strcpy(ip, parse_ip);
        router_hosts[i++] = ip;
        parse_ip = strtok(NULL, " ");
    }
    g_free(temp_iplist);

out:
    return ret;
}

char **get_cluster_iplist(uint32_t *len)
{
    *len = router_hosts_num;
    return router_hosts;
}

static void kvm_handle_remote_io(uint16_t port, MemTxAttrs attrs, void *data, 
                                  int direction, int size, uint32_t count)
{
    int i;
    uint8_t *ptr = data;

    for (i = 0; i < count; i++) {
        address_space_rw(&address_space_io, port, attrs,
                         ptr, size,
                         direction == KVM_EXIT_IO_OUT);
        ptr += size;
    }
}

/* ============ 消息处理回调 ============ */

static int handle_incoming_message(int peer_id, rdma_msg_header_t *hdr, void *data)
{
    uint8_t *ptr = data;
    int cpu_index;
    
    /* 解析 CPU index（所有消息都有） */
    if (hdr->data_len < sizeof(int32_t)) {
        error_report("Message too short");
        return -1;
    }
    
    cpu_index = *(int32_t*)ptr;
    ptr += sizeof(int32_t);
    
    if (cpu_index != CPU_INDEX_ANY) {
        current_cpu = qemu_get_cpu(cpu_index);
    }
    debugf("[RDMA Router] Handling message from peer %d: type=%d, len=%d, seq=%lu, cpu_index=%d\n",
           peer_id, hdr->msg_type, hdr->data_len, hdr->sequence, cpu_index);
    if (rdma_router_is_hpet_lane() && hdr->msg_type != MMIO) {
        error_report("Non-MMIO request on an HPET-only channel");
        abort();
    }
    /* 处理消息 */
    switch (hdr->msg_type) {
    case DDEV_PCI: {
        DDevPCIRequest request;
        DDevPCIResponse response = { .status = -EINVAL };
        if (hdr->data_len == sizeof(int32_t) + sizeof(request)) {
            memcpy(&request, ptr, sizeof(request));
            ddev_pci_dispatch(&request, &response);
        }
        rdma_router_send_response(peer_id, DDEV_PCI, hdr->sequence,
                                  &response, sizeof(response));
        break;
    }
    case DDEV_DIRECTORY: {
        DDevDirectoryRequest request;
        DDevDirectoryResponse response = { .status = -EINVAL };
        if (hdr->data_len == sizeof(int32_t) + sizeof(request)) {
            memcpy(&request, ptr, sizeof(request));
            ddev_pci_directory_dispatch(request.offset, response.data,
                                         request.size, &response.status);
            if (!response.status) {
                response.size = request.size;
            }
        }
        rdma_router_send_response(peer_id, DDEV_DIRECTORY, hdr->sequence,
                                  &response, offsetof(DDevDirectoryResponse, data) +
                                  response.size);
        break;
    }
    case DDEV_INTX: {
        DDevPCIRequest request;
        if (hdr->data_len == sizeof(int32_t) + sizeof(request) &&
            MACHINE(qdev_get_machine())->local_cpu_start_index == 0) {
            memcpy(&request, ptr, sizeof(request));
            if (request.device_id / 64 == peer_id) {
                ddev_pci_intx_dispatch(&request);
            }
        }
        break;
    }
    case DDEV_MSI: {
        MSIMessage message;
        int32_t status = -EINVAL;
        MachineState *ms = MACHINE(qdev_get_machine());
        if (hdr->data_len == sizeof(int32_t) + sizeof(message)) {
            memcpy(&message, ptr, sizeof(message));
            unsigned target = (message.address >> 12) & 0xff;
            if (!(message.address & 4) && !(message.data & 0x700) &&
                target >= ms->local_cpu_start_index &&
                target < ms->local_cpu_start_index + ms->local_cpus) {
                status = ddev_pci_inject_msi(message);
            }
        }
        if (!hdr->flags) {
            rdma_router_send_response(peer_id, DDEV_MSI, hdr->sequence,
                                      &status, sizeof(status));
        }
        break;
    }
    case PIO: {
        /* 解析 PIO 数据 */
        uint16_t port = *(uint16_t*)ptr;
        ptr += sizeof(uint16_t);
        MemTxAttrs attrs = *(MemTxAttrs*)ptr;
        ptr += sizeof(MemTxAttrs);
        int direction = *(int*)ptr;
        ptr += sizeof(int);
        int size = *(int*)ptr;
        ptr += sizeof(int);
        uint32_t count = *(uint32_t*)ptr;
        ptr += sizeof(uint32_t);
        void *pio_data = ptr;
        
        /* 执行 PIO */
        kvm_handle_remote_io(port, attrs, pio_data, direction, size, count);
        
        /* 如果是输入操作，需要回复 */
        if (direction == KVM_EXIT_IO_IN && hdr->flags == 0) {
            rdma_router_send_response(peer_id, PIO, hdr->sequence, 
                                      pio_data, count * size);
        }
        break;
    }
    
    case MMIO: {
        const size_t fixed = sizeof(int32_t) + sizeof(hwaddr) +
                             sizeof(MemTxAttrs) + sizeof(int) + sizeof(bool);
        if (rdma_router_is_hpet_lane() &&
            hdr->data_len != fixed + 4 && hdr->data_len != fixed + 8) {
            error_report("Invalid HPET request size");
            abort();
        }
        /* 解析 MMIO 数据 */
        hwaddr addr = *(hwaddr*)ptr;
        ptr += sizeof(hwaddr);
        MemTxAttrs attrs = *(MemTxAttrs*)ptr;
        ptr += sizeof(MemTxAttrs);
        int len = *(int*)ptr;
        ptr += sizeof(int);
        bool is_write = *(bool*)ptr;
        ptr += sizeof(bool);
        void *mmio_data = ptr;

        if (rdma_router_is_hpet_lane() &&
            (!gvm_hpet_snapshot_addr(addr) || is_write || (len != 4 && len != 8) ||
             hdr->flags || hdr->data_len != fixed + len)) {
            error_report("HPET channels accept only snapshot reads");
            abort();
        }
        /* Dedicated time channels read the published host-private snapshot.
         * TCP carries a request/reply instead of one-sided RDMA READ, but
         * neither path acquires the PCI directory or enters the HPET model. */
        if (rdma_router_is_hpet_lane()) {
            uint64_t value;
            if (gvm_hpet_snapshot_local_addr(addr, &value)) {
                memcpy(mmio_data, &value, len);
                rdma_router_send_response(peer_id, MMIO, hdr->sequence,
                                          mmio_data, len);
                break;
            }
        }
        /* 执行 MMIO */
        if (!ddev_pci_handle_mmio(addr, attrs, mmio_data, len, is_write)) {
            address_space_rw(&address_space_memory, addr, attrs,
                             mmio_data, len, is_write);
        }
        
        /* 如果是读操作，需要回复 */
        if ((!is_write || gvm_hpet_time_addr(addr)) && hdr->flags == 0) {
            rdma_router_send_response(peer_id, MMIO, hdr->sequence, 
                                      mmio_data, len);
        }
        break;
    }
    
    case LAPIC: {
        hwaddr addr = *(hwaddr*)ptr;
        ptr += sizeof(hwaddr);
        uint32_t val = *(uint32_t*)ptr;
        
        apic_lapic_write(current_cpu, addr, val);
        break;
    }
    
    case SPECIAL_INT: {
        int mask = *(int*)ptr;
        cpu_interrupt(current_cpu, mask);
        break;
    }
    
    case SIPI: {
        uint32_t val = *(uint32_t*)ptr;
        ptr += sizeof(uint32_t);
        uint32_t val2 = *(uint32_t*)ptr;
        ptr += sizeof(uint32_t);
        uint32_t dest_id = *(uint32_t*)ptr;
        
        int ret = kvm_dipi_forwarding(cpu_index, val, val2,dest_id);
        if (ret < 0) {
            error_report("KVM DSM IPI fail");
        }
        printf("SIPI received: cpu_index=%d, val=0x%08x, val2=0x%08x, dest_id=%d\n",
               cpu_index, val, val2,dest_id);
        
         /* 回复 SIPI 响应 */
        // if (val == 0x300) {
        //         //     if (delivery_mode == 0x500 || delivery_mode == 0x600)
        //     {
        //          /* 回复 SIPI 响应 */
        //         uint32_t response = 99;
        //         rdma_router_send_response(peer_id, SIPI, hdr->sequence, 
        //                                 &response, sizeof(response));
        //     }
        // }
        // else if (val == 0x310)
        // {
        //     uint32_t response = 99;
        //     rdma_router_send_response(peer_id, SIPI, hdr->sequence, 
        //                             &response, sizeof(response));
        // }
        
        break;
    }
    
    case X2APIC: {
        __u64 x2data = *(__u64*)ptr;
        int ret = kvm_x2apic_handle(cpu_index, x2data);
        if (ret < 0) {
            error_report("KVM DSM x2apic fail");
        }
        break;
    }
    
    case APIC_BASE: {
        int host = *(int*)ptr;
        ptr += sizeof(int);
        uint32_t base_index = *(uint32_t*)ptr;
        ptr += sizeof(uint32_t);
        __u64 base_data = *(__u64*)ptr; 
        
        int ret = kvm_apic_base_handle(cpu_index, host, base_index, base_data);
        if (ret < 0) {
            error_report("KVM DSM APIC_BASE fail");
        }
        break;
    }
    
    case INIT_LEVEL_DEASSERT: {
        apic_init_level_deassert(current_cpu);
        break;
    }
    
    case FIXED_INT: {
        int vector_num = *(int*)ptr;
        ptr += sizeof(int);
        int trigger_mode = *(int*)ptr;
        
        apic_set_irq_detour(current_cpu, vector_num, trigger_mode);
        break;
    }
    
    case IOAPIC_INI: {
        uint32_t val = *(uint32_t*)ptr;
        ptr += sizeof(uint32_t);
        uint32_t val2 = *(uint32_t*)ptr;
        
        kvm_ioapic_irq_handle(val, val2);
        break;
    }
    
    case IOAPIC: {
        int isrv = *(int*)ptr;
        ioapic_eoi_broadcast(isrv);
        break;
    }
    
    case KVMCLOCK: {
        /* 获取 KVM 时钟并回复 */
        uint64_t kvmclock = kvmclock_getclock();
        rdma_router_send_response(peer_id, KVMCLOCK, hdr->sequence, 
                                  &kvmclock, sizeof(kvmclock));
        break;
    }
    
    case INI_ROUTER: {
        /* 解析路由表 */
        uint32_t nr = *(uint32_t*)ptr;
        ptr += sizeof(uint32_t);
        uint32_t flags = *(uint32_t*)ptr;
        ptr += sizeof(uint32_t);
        
        struct kvm_irq_routing *routing = malloc(sizeof(*routing) + 
                                                  nr * sizeof(struct kvm_irq_routing_entry));
        routing->nr = nr;
        routing->flags = flags;
        
        for (uint32_t i = 0; i < nr; i++) {
            struct kvm_irq_routing_entry *entry = &(routing->entries[i]);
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
                free(routing);
                return -1;
            }
        }
        
        kvm_ioapic_router_handle(routing);
        
        free(routing);
        break;
    }
    
    case SHUTDOWN:
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        break;
        
    case RESET:
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        break;
        
    case EXIT:
        exit(0);
        
    default:
        error_report("Unknown message type[%u]", hdr->msg_type);
        return -1;
    }
    
    return 0;
}

/* ============ 启动/关闭 ============ */

static bool router_get_recv_cq_events(Object *obj, Error **errp)
{
    return rdma_router_get_recv_cq_events();
}

static void router_set_recv_cq_events(Object *obj, bool enabled, Error **errp)
{
    int ret = rdma_router_set_recv_cq_events(enabled);

    if (ret < 0) {
        error_setg_errno(errp, -ret,
                         "RDMA receive CQ event mode unavailable; "
                         "healthy channels must be created at startup");
    }
}

static void router_get_rpc_spin_ns(Object *obj, Visitor *v, const char *name,
                                   void *opaque, Error **errp)
{
    uint64_t budget = rdma_router_get_rpc_spin_ns();

    visit_type_uint64(v, name, &budget, errp);
}

static void router_set_rpc_spin_ns(Object *obj, Visitor *v, const char *name,
                                   void *opaque, Error **errp)
{
    uint64_t budget;

    if (!visit_type_uint64(v, name, &budget, errp)) {
        return;
    }
    if (rdma_router_set_rpc_spin_ns(budget) < 0) {
        error_setg(errp, "RDMA RPC spin budget must be in 0..20000 ns");
    }
}

static char *router_get_hpet_local_state(Object *obj, Error **errp)
{
    return rdma_router_hpet_local_state();
}
static char *router_get_hpet_local_check(Object *obj, Error **errp)
{
    return rdma_router_hpet_local_check();
}

static char *router_get_method(Object *obj, Error **errp)
{
    return g_strdup(gvm_transport_method());
}

static bool router_get_hpet_snapshot_reads(Object *obj, Error **errp)
{
    return rdma_router_get_hpet_snapshot_reads();
}

static void router_set_hpet_snapshot_reads(Object *obj, bool enabled,
                                           Error **errp)
{
    if (rdma_router_set_hpet_snapshot_reads(enabled) < 0) {
        error_setg(errp, "HPET snapshot transport switch requires a slave "
                         "started with GVM_HPET_SNAPSHOT=1");
    }
}

void start_io_router(void)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    
    qemu_mutex_init(&io_forwarding_mutex);
    qemu_mutex_init(&ipi_mutex);
    
    if (ms->local_cpus == ms->smp.cpus) {
        printf("Single QEMU instance, router not needed\n");
        if (rdma_router_time_local_start() < 0) {
            error_report("Cannot initialize standalone PV time");
            exit(1);
        }
        return;
    }
    
    if (router_hosts_num != ms->qemu_nums) {
        error_report("Invalid number of cluster iplist");
        exit(1);
    }
    
    printf("Starting %s router for QEMU %d (total: %d)\n",
           gvm_transport_method(),
           ms->local_cpu_start_index / ms->local_cpus, ms->qemu_nums);
    
    /* 设置消息处理回调 */
    rdma_router_set_handler(handle_incoming_message);
    rdma_router_set_control_handler(handle_directory_control);
    
    /* 初始化 RDMA 路由器 */
    int ret = rdma_router_init(ms->local_cpu_start_index / ms->local_cpus,
                               ms->qemu_nums,
                               router_hosts,
                               40000);
    
    if (ret < 0) {
        error_report("Failed to initialize %s router", gvm_transport_method());
        exit(1);
    }
    
    /*
     * Counter reads are non-PCI accesses on both the vCPU and receiver paths.
     * Retain the existing BAR-update/reset invalidation protocol, but avoid
     * scanning all device descriptors (and taking their locks) for every tick.
     */
    if (rdma_router_hpet_lanes() &&
        object_property_find(OBJECT(ms), "ddev-bar-miss-index")) {
        object_property_set_bool(OBJECT(ms), "ddev-bar-miss-index", true,
                                 &error_abort);
    }

    object_property_add_str(OBJECT(ms), "gvm-method", router_get_method, NULL);
    object_property_add_str(OBJECT(ms), "gvm-hpet-local-state",
                            router_get_hpet_local_state, NULL);
    object_property_add_str(OBJECT(ms), "gvm-hpet-local-check",
                            router_get_hpet_local_check, NULL);
    object_property_add_bool(OBJECT(ms), "ddev-rdma-recv-cq-events",
                             router_get_recv_cq_events,
                             router_set_recv_cq_events);
    object_property_add_bool(OBJECT(ms), "gvm-hpet-snapshot-reads",
                             router_get_hpet_snapshot_reads,
                             router_set_hpet_snapshot_reads);
    object_property_add(OBJECT(ms), "ddev-rdma-rpc-spin-ns", "uint64",
                        router_get_rpc_spin_ns, router_set_rpc_spin_ns,
                        NULL, NULL);
    gvm_private_io_start(ms->local_cpu_start_index / ms->local_cpus,
                         ms->qemu_nums, router_hosts);
    printf("GVM %s router started successfully\n", gvm_transport_method());
}

void disconnect_io_router(void)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    
    if (ms->local_cpus == ms->smp.cpus) {
        rdma_router_time_local_stop();
        return;
    }
    
    gvm_private_io_stop();
    rdma_router_cleanup();
    
    for (int i = 0; i < router_hosts_num; i++) {
        g_free(router_hosts[i]);
    }
    g_free(router_hosts);
}

/* ============ 消息转发函数 ============ */

void pio_forwarding(uint16_t port, MemTxAttrs attrs, void *data, int direction,
                    int size, uint32_t count, bool broadcast)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    
    MachineState *ms = MACHINE(qdev_get_machine());
    
    /* 准备消息数据：cpu_index + PIO 数据 */
    size_t data_size = sizeof(int32_t) + sizeof(uint16_t) + sizeof(MemTxAttrs) + 
                       sizeof(int) * 2 + sizeof(uint32_t) + (count * size);
    uint8_t *msg_data = g_malloc(data_size);
    
    uint8_t *ptr = msg_data;
    *(int32_t*)ptr = current_cpu ? current_cpu->cpu_index : CPU_INDEX_ANY;
    ptr += sizeof(int32_t);
    *(uint16_t*)ptr = port;
    ptr += sizeof(uint16_t);
    *(MemTxAttrs*)ptr = attrs;
    ptr += sizeof(MemTxAttrs);
    *(int*)ptr = direction;
    ptr += sizeof(int);
    *(int*)ptr = size;
    ptr += sizeof(int);
    *(uint32_t*)ptr = count;
    ptr += sizeof(uint32_t);
    memcpy(ptr, data, count * size);
    debugf("[RDMA Router] PIO forwarding: port=0x%04x, direction=%s, size=%d, count=%u, broadcast=%d\n",
           port, direction == KVM_EXIT_IO_IN ? "IN" : "OUT", size, count, broadcast);
    if (broadcast) {
        /* 广播到所有其他 QEMU 实例 */
        for (int i = 0; i < ms->qemu_nums; i++) {
            if (i == ms->local_cpu_start_index / ms->local_cpus) {
                continue;
            }
            
            if (direction == KVM_EXIT_IO_IN) {
                /* 需要响应 */
                size_t resp_len;
                rdma_router_send_request(i, PIO, msg_data, data_size, 
                                        data, &resp_len);
            } else {
                /* 不需要响应 */
                rdma_router_send_request(i, PIO, msg_data, data_size, 
                                        NULL, NULL);
            }
        }
    } else {
        /* 单播到 BSP (QEMU 0) */
        if (direction == KVM_EXIT_IO_IN) {
            size_t resp_len;
            rdma_router_send_request(0, PIO, msg_data, data_size, 
                                    data, &resp_len);
        } else {
            rdma_router_send_request(0, PIO, msg_data, data_size, 
                                    NULL, NULL);
        }
    }
    
    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void mmio_forwarding(hwaddr addr, MemTxAttrs attrs, uint8_t *data,
                     int len, bool is_write)
{
    uint64_t local_counter;
    if (!is_write && addr == 0xfed000f0 && (len == 4 || len == 8) &&
        gvm_hpet_snapshot_local_addr(addr, &local_counter)) {
        memcpy(data, &local_counter, len);
        return;
    }
    uint8_t inline_data[sizeof(int32_t) + sizeof(hwaddr) +
                        sizeof(MemTxAttrs) + sizeof(int) + sizeof(bool) + 8];
    size_t data_size = sizeof(int32_t) + sizeof(hwaddr) +
                       sizeof(MemTxAttrs) + sizeof(int) + sizeof(bool) + len;
    uint8_t *msg_data, *ptr;
    int32_t cpu_index;
    bool hpet_lane = rdma_router_hpet_lanes() && !is_write &&
                     gvm_hpet_snapshot_addr(addr) && (len == 4 || len == 8);

    if (!hpet_lane) {
        qemu_mutex_lock(&io_forwarding_mutex);
    }
    debugf("[RDMA Router] MMIO forwarding: addr=0x%llx, len=%d, is_write=%d\n",
           (unsigned long long)addr, len, is_write);

    /* KVM MMIO is at most 8 bytes. The synchronous send consumes this
     * payload before returning; retain the heap fallback for larger callers. */
    msg_data = data_size <= sizeof(inline_data) ?
               inline_data : g_malloc(data_size);
    ptr = msg_data;
    cpu_index = current_cpu ? current_cpu->cpu_index : CPU_INDEX_ANY;
    memcpy(ptr, &cpu_index, sizeof(cpu_index));
    ptr += sizeof(cpu_index);
    memcpy(ptr, &addr, sizeof(addr));
    ptr += sizeof(addr);
    memcpy(ptr, &attrs, sizeof(attrs));
    ptr += sizeof(attrs);
    memcpy(ptr, &len, sizeof(len));
    ptr += sizeof(len);
    memcpy(ptr, &is_write, sizeof(is_write));
    ptr += sizeof(is_write);
    memcpy(ptr, data, len);

    if (hpet_lane) {
        size_t resp_len = 0;
        int ret = rdma_router_hpet_call(cpu_index == CPU_INDEX_ANY ? 0 :
                                        cpu_index, MMIO, msg_data, data_size,
                                        data, len, &resp_len);
        if (ret < 0 || resp_len != len) {
            error_report("HPET counter RPC failed (%d, size %zu)", ret, resp_len);
            exit(EXIT_FAILURE);
        }
    } else if (!is_write || gvm_hpet_time_addr(addr)) {
        /* Time tuple writes require an execution ACK before the next write. */
        size_t resp_len = 0;
        int ret = rdma_router_send_request(0, MMIO, msg_data, data_size,
                                          data, &resp_len);
        if (gvm_hpet_time_addr(addr) && (ret < 0 || resp_len != len)) {
            error_report("GVM time register transaction failed (%d)", ret);
            exit(EXIT_FAILURE);
        }
    } else {
        rdma_router_send_request(0, MMIO, msg_data, data_size,
                                 NULL, NULL);
    }

    if (msg_data != inline_data) {
        g_free(msg_data);
    }
    if (!hpet_lane) {
        qemu_mutex_unlock(&io_forwarding_mutex);
    }
}

void lapic_forwarding(int cpu_index, hwaddr addr, uint32_t val)
{
    
    qemu_mutex_lock(&io_forwarding_mutex);
    debugf("[RDMA Router] LAPIC forwarding: cpu_index=%d, addr=0x%llx, val=0x%08x\n",
           cpu_index, (unsigned long long)addr, val);
    MachineState *ms = MACHINE(qdev_get_machine());
    
    /* 准备消息数据 */
    size_t data_size = sizeof(int32_t) + sizeof(hwaddr) + sizeof(uint32_t);
    uint8_t *msg_data = g_malloc(data_size);
    
    uint8_t *ptr = msg_data;
    *(int32_t*)ptr = cpu_index;
    ptr += sizeof(int32_t);
    *(hwaddr*)ptr = addr;
    ptr += sizeof(hwaddr);
    *(uint32_t*)ptr = val;
    
    /* 广播到所有其他 QEMU 实例 */
    for (int i = 0; i < ms->qemu_nums; i++) {
        if (i == ms->local_cpu_start_index / ms->local_cpus) {
            continue;
        }
        rdma_router_send_request(i, LAPIC, msg_data, data_size, NULL, NULL);
    }
    
    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void special_interrupt_forwarding(int cpu_index, int mask)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    debugf("[RDMA Router] Special interrupt forwarding: cpu_index=%d, mask=0x%08x\n",
           cpu_index, mask);
    MachineState *ms = MACHINE(qdev_get_machine());
    int target_qemu = cpu_index / ms->local_cpus;
    
    /* 准备消息数据 */
    size_t data_size = sizeof(int32_t) + sizeof(int);
    uint8_t *msg_data = g_malloc(data_size);
    
    uint8_t *ptr = msg_data;
    *(int32_t*)ptr = cpu_index;
    ptr += sizeof(int32_t);
    *(int*)ptr = mask;
    
    rdma_router_send_request(target_qemu, SPECIAL_INT, msg_data, data_size, 
                            NULL, NULL);
    
    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void startup_forwarding(int cpu_index, uint32_t val, uint32_t val2,uint32_t dest_id)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    // printf("[RDMA Router] Startup forwarding: cpu_index=%d, val=0x%08x, val2=0x%08x\n",
    //        cpu_index, val, val2);
    MachineState *ms = MACHINE(qdev_get_machine());
    
    /* 准备消息数据 */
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
    /* 发送到所有其他 QEMU 实例（除了目标 CPU 所在的） */
    for (int i = 0; i < ms->qemu_nums; i++) {
        /* The wire ID is an APIC ID and may have topology holes. */
        if (i == ms->local_cpu_start_index / ms->local_cpus) {
            // kvm_dipi_forwarding(cpu_index, val, val2,dest_id);
            continue;
        }
        else
        {   
            rdma_router_send_request(i, SIPI, msg_data, data_size, NULL, NULL);
        }
        
    
    }
    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void x2apic_forwarding(int cpu_index, __u64 data)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    debugf("[RDMA Router] x2APIC forwarding: cpu_index=%d, data=0x%016llx\n",
           cpu_index, (unsigned long long)data);
    MachineState *ms = MACHINE(qdev_get_machine());
    
    /* 准备消息数据 */
    size_t data_size = sizeof(int32_t) + sizeof(__u64);
    uint8_t *msg_data = g_malloc(data_size);
    
    uint8_t *ptr = msg_data;
    *(int32_t*)ptr = cpu_index;
    ptr += sizeof(int32_t);
    *(__u64*)ptr = data;  // 使用 __u64
    
    /* 发送到所有其他 QEMU 实例 */
    for (int i = 0; i < ms->qemu_nums; i++) {
        /* The wire ID is an APIC ID and may have topology holes. */
        if (i == ms->local_cpu_start_index / ms->local_cpus) {
            continue;
        }
        rdma_router_send_request(i, X2APIC, msg_data, data_size, NULL, NULL);
    }
    
    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void apic_base_forwarding(int cpu_index, bool host, uint32_t index, __u64 data)  // 不是 uint64_t
{
    qemu_mutex_lock(&io_forwarding_mutex);
    debugf("[RDMA Router] APIC_BASE forwarding: cpu_index=%d, host=%d, index=%u, data=0x%016llx\n",
           cpu_index, host, index, (unsigned long long)data);
    MachineState *ms = MACHINE(qdev_get_machine());
    
    /* 准备消息数据 */
    size_t data_size = sizeof(int32_t) + sizeof(int) + sizeof(uint32_t) + sizeof(__u64);
    uint8_t *msg_data = g_malloc(data_size);
    
    uint8_t *ptr = msg_data;
    *(int32_t*)ptr = cpu_index;
    ptr += sizeof(int32_t);
    *(int*)ptr = (int)host;
    ptr += sizeof(int);
    *(uint32_t*)ptr = index;
    ptr += sizeof(uint32_t);
    *(__u64*)ptr = data;  // 使用 __u64
    
    /* 发送到所有其他 QEMU 实例 */
    for (int i = 0; i < ms->qemu_nums; i++) {
        /* The wire ID is an APIC ID and may have topology holes. */
        if (i == ms->local_cpu_start_index / ms->local_cpus) {
            continue;
        }
        rdma_router_send_request(i, APIC_BASE, msg_data, data_size, NULL, NULL);
    }
    
    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void init_level_deassert_forwarding(int cpu_index)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    debugf("[RDMA Router] INIT_LEVEL_DEASSERT forwarding: cpu_index=%d\n",
           cpu_index);
    MachineState *ms = MACHINE(qdev_get_machine());
    int target_qemu = cpu_index / ms->local_cpus;
    
    /* 准备消息数据 */
    size_t data_size = sizeof(int32_t);
    uint8_t *msg_data = g_malloc(data_size);
    
    *(int32_t*)msg_data = cpu_index;
    
    rdma_router_send_request(target_qemu, INIT_LEVEL_DEASSERT, msg_data, data_size, 
                            NULL, NULL);
    
    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void irq_forwarding(int cpu_index, int vector_num, int trigger_mode)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    debugf("[RDMA Router] IRQ forwarding: cpu_index=%d, vector_num=%d, trigger_mode=%d\n",
           cpu_index, vector_num, trigger_mode);
    MachineState *ms = MACHINE(qdev_get_machine());
    int target_qemu = cpu_index / ms->local_cpus;
    
    /* 准备消息数据 */
    size_t data_size = sizeof(int32_t) + sizeof(int) * 2;
    uint8_t *msg_data = g_malloc(data_size);
    
    uint8_t *ptr = msg_data;
    *(int32_t*)ptr = cpu_index;
    ptr += sizeof(int32_t);
    *(int*)ptr = vector_num;
    ptr += sizeof(int);
    *(int*)ptr = trigger_mode;
    
    rdma_router_send_request(target_qemu, FIXED_INT, msg_data, data_size, 
                            NULL, NULL);
    
    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void ioapic_irq_forwarding(int irq, int level)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    debugf("[RDMA Router] IOAPIC IRQ forwarding: irq=%d, level=%d\n",
           irq, level);
    MachineState *ms = MACHINE(qdev_get_machine());
    
    /* 准备消息数据 */
    size_t data_size = sizeof(int32_t) + sizeof(int) * 2;
    uint8_t *msg_data = g_malloc(data_size);
    
    uint8_t *ptr = msg_data;
    *(int32_t*)ptr = CPU_INDEX_ANY;
    ptr += sizeof(int32_t);
    *(int*)ptr = irq;
    ptr += sizeof(int);
    *(int*)ptr = level;
    
    /* 发送到所有其他 QEMU 实例（除了 QEMU 0） */
    for (int i = 1; i < ms->qemu_nums; i++) {
        rdma_router_send_request(i, IOAPIC_INI, msg_data, data_size, NULL, NULL);
    }
    
    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void ioapic_router_forwarding(struct kvm_irq_routing *routing)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    debugf("[RDMA Router] IOAPIC router forwarding: nr=%u, flags=0x%08x\n",
           routing->nr, routing->flags);
    MachineState *ms = MACHINE(qdev_get_machine());
    
    /* 计算消息大小 */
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
    
    /* 准备消息数据 */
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
    
    /* 发送到所有其他 QEMU 实例（除了 QEMU 0） */
    for (int i = 1; i < ms->qemu_nums; i++) {
        rdma_router_send_request(i, INI_ROUTER, msg_data, data_size, 
                                NULL, NULL);
    }
    
    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void eoi_forwarding(int isrv)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    debugf("[RDMA Router] EOI forwarding: isrv=%d\n",
           isrv);
    /* 准备消息数据 */
    size_t data_size = sizeof(int32_t) + sizeof(int);
    uint8_t *msg_data = g_malloc(data_size);
    
    uint8_t *ptr = msg_data;
    *(int32_t*)ptr = CPU_INDEX_ANY;
    ptr += sizeof(int32_t);
    *(int*)ptr = isrv;
    
    rdma_router_send_request(0, IOAPIC, msg_data, data_size, NULL, NULL);
    
    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void kvmclock_fetching(uint64_t *kvmclock)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    debugf("[RDMA Router] KVM clock fetching\n");
    /* 准备消息数据（只有 cpu_index） */
    size_t data_size = sizeof(int32_t);
    uint8_t *msg_data = g_malloc(data_size);
    
    *(int32_t*)msg_data = CPU_INDEX_ANY;
    
    size_t resp_len;
    rdma_router_send_request(0, KVMCLOCK, msg_data, data_size, 
                            kvmclock, &resp_len);
    
    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void shutdown_forwarding(void)
{
    qatomic_set(&gvm_transport_stopping, true);
    qemu_mutex_lock(&io_forwarding_mutex);
    debugf("[RDMA Router] Shutdown forwarding\n");
    MachineState *ms = MACHINE(qdev_get_machine());
    
    /* 准备消息数据 */
    size_t data_size = sizeof(int32_t);
    uint8_t *msg_data = g_malloc(data_size);
    
    *(int32_t*)msg_data = CPU_INDEX_ANY;
    
    /* 广播到所有其他 QEMU 实例 */
    for (int i = 0; i < ms->qemu_nums; i++) {
        if (i == ms->local_cpu_start_index / ms->local_cpus) {
            continue;
        }
        rdma_router_send_request(i, SHUTDOWN, msg_data, data_size, NULL, NULL);
    }
    
    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void reset_forwarding(void)
{
    qemu_mutex_lock(&io_forwarding_mutex);
    debugf("[RDMA Router] Reset forwarding\n");
    MachineState *ms = MACHINE(qdev_get_machine());
    
    /* 准备消息数据 */
    size_t data_size = sizeof(int32_t);
    uint8_t *msg_data = g_malloc(data_size);
    
    *(int32_t*)msg_data = CPU_INDEX_ANY;
    
    /* 广播到所有其他 QEMU 实例 */
    for (int i = 0; i < ms->qemu_nums; i++) {
        if (i == ms->local_cpu_start_index / ms->local_cpus) {
            continue;
        }
        rdma_router_send_request(i, RESET, msg_data, data_size, NULL, NULL);
    }
    
    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void exit_forwarding(void)
{
    qatomic_set(&gvm_transport_stopping, true);
    qemu_mutex_lock(&io_forwarding_mutex);
    debugf("[RDMA Router] Exit forwarding\n");
    MachineState *ms = MACHINE(qdev_get_machine());
    
    /* 准备消息数据 */
    size_t data_size = sizeof(int32_t);
    uint8_t *msg_data = g_malloc(data_size);
    
    *(int32_t*)msg_data = CPU_INDEX_ANY;
    
    /* 广播到所有其他 QEMU 实例 */
    for (int i = 0; i < ms->qemu_nums; i++) {
        if (i == ms->local_cpu_start_index / ms->local_cpus) {
            continue;
        }
        rdma_router_send_request(i, EXIT, msg_data, data_size, NULL, NULL);
    }
    
    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}
/* Separate request and response QPs allow the peer handler to progress.
 * Drop the BQL before waiting for any owner to acquire its BQL.
 */
static int ddev_rpc(int owner, uint16_t type, const void *payload, size_t size,
                    void *response, size_t capacity, size_t *length)
{
    uint8_t data[MAX_MSG_DATA_SIZE];
    int32_t cpu = CPU_INDEX_ANY;
    bool locked = bql_locked();
    int result;

    if (size > sizeof(data) - sizeof(cpu)) {
        return -EMSGSIZE;
    }
    memcpy(data, &cpu, sizeof(cpu));
    memcpy(data + sizeof(cpu), payload, size);
    if (locked) {
        bql_unlock();
    }
    result = rdma_router_call(owner, type, data, size + sizeof(cpu),
                              response, capacity, length, 30000);
    if (locked) {
        bql_lock();
    }
    return result;
}

int ddev_pci_rpc(int owner, const DDevPCIRequest *req, DDevPCIResponse *resp)
{
    size_t length = 0;
    int result = ddev_rpc(owner, DDEV_PCI, req, sizeof(*req), resp,
                          sizeof(*resp), &length);
    return result < 0 ? result : length == sizeof(*resp) ? 0 : -EPROTO;
}

int ddev_pci_directory_rpc(int owner, uint32_t offset, void *buffer, uint32_t size)
{
    uint8_t *out = buffer;
    while (size) {
        DDevDirectoryRequest req = { offset, MIN(size, DDEV_DIRECTORY_CHUNK) };
        DDevDirectoryResponse resp;
        size_t length = 0;
        int result = ddev_rpc(owner, DDEV_DIRECTORY, &req, sizeof(req),
                              &resp, sizeof(resp), &length);
        if (result < 0) {
            return result;
        }
        if (length < offsetof(DDevDirectoryResponse, data) || resp.status ||
            resp.size != req.size ||
            length != offsetof(DDevDirectoryResponse, data) + resp.size) {
            return -EPROTO;
        }
        memcpy(out, resp.data, resp.size);
        out += resp.size;
        offset += resp.size;
        size -= resp.size;
    }
    return 0;
}

static void ddev_send_intx(void *opaque)
{
    DDevPCIRequest *req = opaque;
    ddev_rpc(0, DDEV_INTX, req, sizeof(*req), NULL, 0, NULL);
    g_free(req);
}

void ddev_pci_intx_notify(const DDevPCIRequest *req)
{
    /* Do not send while the owner's PCI/BQL callback is active. */
    aio_bh_schedule_oneshot(qemu_get_aio_context(), ddev_send_intx,
                            g_memdup2(req, sizeof(*req)));
}

static void ddev_send_msi(void *opaque)
{
    MSIMessage *msg = opaque;
    MachineState *ms = MACHINE(qdev_get_machine());
    int owner = ((msg->address >> 12) & 0xff) / ms->local_cpus;
    int32_t status;
    size_t length = 0;
    int result = ddev_rpc(owner, DDEV_MSI, msg, sizeof(*msg), &status,
                          sizeof(status), &length);
    g_free(msg);
    if (result < 0 || length != sizeof(status) || status < 0) {
        error_report("Distributed device RDMA: remote MSI delivery failed");
        exit(EXIT_FAILURE);
    }
}

bool ddev_pci_forward_msi(MSIMessage msg, int *status)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    unsigned cpu, owner;
    if (!ddev_pci_enabled()) {
        return false;
    }
    /* Initial routing contract: physical, fixed, xAPIC destinations. */
    if ((msg.address & 4) || (msg.address >> 32) || (msg.data & 0x700)) {
        *status = -EOPNOTSUPP;
        return true;
    }
    cpu = (msg.address >> 12) & 0xff;
    if (cpu >= ms->smp.cpus) {
        *status = -EINVAL;
        return true;
    }
    owner = cpu / ms->local_cpus;
    if (owner == ms->local_cpu_start_index / ms->local_cpus) {
        return false;
    }
    /* Queue after the model callback; simultaneous cross-owner MMIO must
     * not recurse into a response QP already owned by another vCPU. */
    aio_bh_schedule_oneshot(qemu_get_aio_context(), ddev_send_msi,
                            g_memdup2(&msg, sizeof(msg)));
    *status = 0;
    return true;
}
