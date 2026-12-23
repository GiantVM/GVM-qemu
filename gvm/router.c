#include "qemu/osdep.h"
#include "gvm/topology.h"
#include "qemu/error-report.h"
#include "hw/core/cpu.h"
#include "gvm/router.h"
#include "hw/boards.h"
#include "gvm/messages.h"
#include "sysemu/sysemu.h"
#include <arpa/inet.h>
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qom/object_interfaces.h"
#include "gvm/transport/transport.h"
#include "gvm/device/private-io.h"
#include "qemu/main-loop.h"

QemuMutex io_forwarding_mutex;

static uint32_t router_hosts_num = 0;
static char **router_hosts = NULL;

int parse_cluster_iplist(const char *cluster_iplist)
{
    g_auto(GStrv) tokens = NULL;
    GPtrArray *hosts;

    if (!cluster_iplist) {
        return -EINVAL;
    }
    tokens = g_strsplit_set(cluster_iplist, " \t\r\n", -1);
    hosts = g_ptr_array_new_with_free_func(g_free);
    for (char **it = tokens; *it; it++) {
        struct in_addr addr;

        if (!**it) {
            continue;
        }
        if (inet_pton(AF_INET, *it, &addr) != 1) {
            g_ptr_array_unref(hosts);
            return -EINVAL;
        }
        g_ptr_array_add(hosts, g_strdup(*it));
    }
    if (!hosts->len) {
        g_ptr_array_unref(hosts);
        return -EINVAL;
    }
    g_strfreev(router_hosts);
    router_hosts_num = hosts->len;
    g_ptr_array_add(hosts, NULL);
    router_hosts = (char **)g_ptr_array_free(hosts, false);
    return 0;
}

char **get_cluster_iplist(uint32_t *len)
{
    *len = router_hosts_num;
    return router_hosts;
}

static int handle_control(int peer, GvmRpcHeader *hdr, void *data)
{
    if ((hdr->msg_type == SHUTDOWN || hdr->msg_type == EXIT) &&
        hdr->flags == 1 && hdr->data_len == sizeof(int32_t)) {
        /* Observe lifecycle intent before EOF can overtake the worker. */
        qatomic_set(&gvm_transport_stopping, true);
        return 0;
    }
    return gvm_device_control(peer, hdr, data);
}

static int handle_incoming_message(int peer, GvmRpcHeader *hdr, void *data)
{
    CPUState *saved = current_cpu;
    int32_t cpu;
    int ret;
    uint8_t *payload;

    if (hdr->data_len < sizeof(cpu)) {
        return -EINVAL;
    }
    memcpy(&cpu, data, sizeof(cpu));
    payload = (uint8_t *)data + sizeof(cpu);
    current_cpu = cpu == CPU_INDEX_ANY ? NULL : qemu_get_cpu(cpu);
    switch (hdr->msg_type) {
    case DDEV_PCI:
    case DDEV_DIRECTORY:
    case DDEV_INTX:
    case DDEV_MSI:
        ret = gvm_device_receive(peer, hdr, payload, cpu);
        break;
    case MMIO:
    case PIO:
        ret = gvm_io_receive(peer, hdr, payload, cpu);
        break;
    case SHUTDOWN:
    case RESET:
    case EXIT:
        ret = gvm_lifecycle_receive(peer, hdr, payload, cpu);
        break;
    default:
#ifdef __x86_64__
        ret = gvm_legacy_receive(peer, hdr, payload, cpu);
#else
        ret = -EINVAL;
#endif
        break;
    }
    current_cpu = saved;
    return ret;
}

static bool router_get_recv_cq_events(Object *obj, Error **errp)
{
    return gvm_rpc_get_recv_cq_events();
}

static void router_set_recv_cq_events(Object *obj, bool enabled, Error **errp)
{
    int ret = gvm_rpc_set_recv_cq_events(enabled);

    if (ret < 0) {
        error_setg_errno(errp, -ret,
                         "RDMA receive CQ event mode unavailable; "
                         "healthy channels must be created at startup");
    }
}

static void router_get_rpc_spin_ns(Object *obj, Visitor *v, const char *name,
                                   void *opaque, Error **errp)
{
    uint64_t budget = gvm_rpc_get_rpc_spin_ns();

    visit_type_uint64(v, name, &budget, errp);
}

static void router_set_rpc_spin_ns(Object *obj, Visitor *v, const char *name,
                                   void *opaque, Error **errp)
{
    uint64_t budget;

    if (!visit_type_uint64(v, name, &budget, errp)) {
        return;
    }
    if (gvm_rpc_set_rpc_spin_ns(budget) < 0) {
        error_setg(errp, "RDMA RPC spin budget must be in 0..20000 ns");
    }
}

static char *router_get_method(Object *obj, Error **errp)
{
    return g_strdup(gvm_transport_method());
}

void start_io_router(void)
{
    MachineState *ms = MACHINE(qdev_get_machine());

    qemu_mutex_init(&io_forwarding_mutex);

    if (ms->local_cpus == ms->smp.cpus) {
        return;
    }

    if (router_hosts_num != ms->qemu_nums) {
        error_report("Invalid number of cluster iplist");
        exit(1);
    }

    gvm_rpc_set_handler(handle_incoming_message);
    gvm_rpc_set_control_handler(handle_control);

    int ret = gvm_rpc_init(gvm_node_id(ms),
                               ms->qemu_nums,
                               router_hosts,
                               40000);

    if (ret < 0) {
        error_report("Failed to initialize %s router", gvm_transport_method());
        exit(1);
    }

    object_property_add_str(OBJECT(ms), "gvm-method", router_get_method, NULL);
    object_property_add_bool(OBJECT(ms), "ddev-rdma-recv-cq-events",
                             router_get_recv_cq_events,
                             router_set_recv_cq_events);
    object_property_add(OBJECT(ms), "ddev-rdma-rpc-spin-ns", "uint64",
                        router_get_rpc_spin_ns, router_set_rpc_spin_ns,
                        NULL, NULL);
    gvm_private_io_start(gvm_node_id(ms),
                         ms->qemu_nums, router_hosts);
}

void disconnect_io_router(void)
{
    MachineState *ms = MACHINE(qdev_get_machine());

    if (ms->local_cpus == ms->smp.cpus) {
        return;
    }

    gvm_private_io_stop();
    gvm_rpc_cleanup();

    g_clear_pointer(&router_hosts, g_strfreev);
    router_hosts_num = 0;
}
