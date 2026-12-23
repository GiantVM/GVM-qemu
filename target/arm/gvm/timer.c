/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "sysemu/kvm.h"
#include "gvm/gvm-transport.h"

#include "gvm/clock/clock.h"

uint64_t gvm_clock_read(void)
{
    uint64_t ticks;

    asm volatile("isb; mrs %0, cntvct_el0; isb" : "=r"(ticks) :: "memory");
    return ticks;
}

int gvm_arm_counter_init(unsigned node, unsigned nodes, const int *fds)
{
    struct kvm_arm_counter_offset offset = { 0 };
    uint64_t hz, ticks;
    int rc;

    if (kvm_check_extension(kvm_state, KVM_CAP_COUNTER_OFFSET) <= 0) {
        return -EOPNOTSUPP;
    }
    asm volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    rc = gvm_clock_bootstrap(node, nodes, fds, hz, &ticks);
    if (rc < 0) {
        return rc;
    }
    /* The standard ARM interface sets the epoch, not a scaling factor. */
    offset.counter_offset = ticks;
    return kvm_vm_ioctl(kvm_state, KVM_ARM_SET_COUNTER_OFFSET, &offset);
}
