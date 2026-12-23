#include "qemu/osdep.h"
#include "gvm/topology.h"
#include "qemu/error-report.h"
#include "hw/core/cpu.h"
#include "gvm/router.h"
#include "hw/boards.h"
#include "gvm/messages.h"
#include "sysemu/runstate.h"
#include "gvm/transport/transport.h"

int gvm_lifecycle_receive(int peer_id, GvmRpcHeader *hdr,
                          uint8_t *ptr, int cpu_index)
{
    switch (hdr->msg_type) {
    case SHUTDOWN:
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
        break;

    case RESET:
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        break;

    case EXIT:
        exit(0);
    default:
        return -EINVAL;
    }
    return 0;
}

static void broadcast_lifecycle(uint16_t type)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    int32_t cpu = CPU_INDEX_ANY;

    qemu_mutex_lock(&io_forwarding_mutex);
    for (int i = 0; i < ms->qemu_nums; i++) {
        if (i != gvm_node_id(ms)) {
            gvm_rpc_notify(i, type, &cpu, sizeof(cpu));
        }
    }
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void shutdown_forwarding(void)
{
    qatomic_set(&gvm_transport_stopping, true);
    broadcast_lifecycle(SHUTDOWN);
}

void reset_forwarding(void)
{
    broadcast_lifecycle(RESET);
}
