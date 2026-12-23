/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ARM events share the ordered TCP/RDMA router with forwarded MMIO. */
static bool arm_router_ready;

int gvm_arm_forward(const GvmArmEvent *event)
{
    MachineState *ms;
    int32_t cpu = CPU_INDEX_ANY;
    uint8_t msg[sizeof(cpu) + sizeof(*event)];
    int ret = 0;

    if (!qatomic_read(&arm_router_ready)) {
        return event->kind == KVM_GVM_ARM_SPI ? 0 : -ENOTCONN;
    }
    ms = MACHINE(qdev_get_machine());
    memcpy(msg, &cpu, sizeof(cpu));
    memcpy(msg + sizeof(cpu), event, sizeof(*event));
    qemu_mutex_lock(&io_forwarding_mutex);
    for (int i = 0; i < ms->qemu_nums; i++) {
        if (i == ms->local_cpu_start_index / ms->local_cpus ||
            (event->kind == KVM_GVM_ARM_CPU_ON &&
             i != event->target / ms->local_cpus)) {
            continue;
        }
        if (event->kind == KVM_GVM_ARM_TLBI ||
            event->kind == KVM_GVM_ARM_CPU_ON) {
            int32_t status;
            size_t len;

            ret = rdma_router_call(i, GVM_ARM_EVENT, msg, sizeof(msg),
                                   &status, sizeof(status), &len, 30000);
            if (!ret) {
                ret = len == sizeof(status) ? status : -EPROTO;
            }
        } else {
            ret = rdma_router_send_request(i, GVM_ARM_EVENT, msg, sizeof(msg),
                                           NULL, NULL);
        }
        if (ret < 0) {
            break;
        }
    }
    qemu_mutex_unlock(&io_forwarding_mutex);
    return ret;
}
