/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "sysemu/kvm.h"
#include "sysemu/runstate.h"
#include "hw/core/cpu.h"
#include "gvm/transport/transport.h"
#include "gvm/clock/clock.h"

uint64_t gvm_clock_read(void)
{
    uint64_t ticks;

    asm volatile("isb; mrs %0, cntvct_el0; isb" : "=r"(ticks) :: "memory");
    return ticks;
}

static int set_offset(uint64_t ticks)
{
    struct kvm_arm_counter_offset offset = { .counter_offset = ticks };
    return kvm_vm_ioctl(kvm_state, KVM_ARM_SET_COUNTER_OFFSET, &offset);
}

int gvm_arm_counter_init(unsigned node)
{
    uint64_t frequency;

    if (kvm_check_extension(kvm_state, KVM_CAP_COUNTER_OFFSET) <= 0) {
        return -EOPNOTSUPP;
    }
    if (gvm_transport_shm) {
        /* Both VMs see one system counter. Drop per-VM creation offsets. */
        return set_offset(0);
    }
    asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    return gvm_counter_start(node, frequency, set_offset);
}
