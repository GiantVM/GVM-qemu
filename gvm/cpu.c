/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/core/cpu.h"
#include "qemu/error-report.h"
#include "sysemu/kvm.h"
#include "gvm/topology.h"

void gvm_cpu_place(MachineState *ms, CPUState *cpu, unsigned index)
{
    cpu->local = gvm_cpu_local(ms, index);
}

/* Use the same IDs as KVM_CREATE_VCPU, in logical CPU order. */
void gvm_cpu_ids(MachineState *ms, uint32_t *ids)
{
    CPUState *cpu;
    unsigned count = 0;

    memset(ids, 0xff, sizeof(*ids) * ms->smp.cpus);
    CPU_FOREACH(cpu) {
        unsigned index = cpu->cpu_index;
        unsigned long id = kvm_arch_vcpu_id(cpu);

        if (index >= ms->smp.cpus || ids[index] != UINT32_MAX ||
            id >= UINT32_MAX) {
            error_report("GiantVM: invalid vCPU index %u or KVM ID %lu", index, id);
            exit(EXIT_FAILURE);
        }
        ids[index] = id;
        count++;
    }
    if (count != ms->smp.cpus) {
        error_report("GiantVM: expected %u vCPUs, got %u", ms->smp.cpus, count);
        exit(EXIT_FAILURE);
    }
}
