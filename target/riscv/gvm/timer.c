/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "cpu.h"
#include "sysemu/kvm.h"
#include "kvm/kvm_riscv.h"
#include "gvm/transport/transport.h"
#include "gvm/clock/clock.h"

uint64_t gvm_clock_read(void)
{
    uint64_t ticks;

    asm volatile("fence iorw,iorw; rdtime %0; fence iorw,iorw"
                 : "=r"(ticks) :: "memory");
    return ticks;
}

static int set_offset(uint64_t ticks)
{
    return kvm_vm_ioctl(kvm_state, KVM_GVM_RISCV_COUNTER_OFFSET, &ticks);
}

int gvm_riscv_counter_init(unsigned node)
{
    uint64_t hz = kvm_riscv_get_timebase_frequency(first_cpu);

    return gvm_counter_start(node, hz, set_offset);
}
