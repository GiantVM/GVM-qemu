/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "hw/boards.h"

/* Placement uses the logical CPU index, never a sparse APIC ID or MPIDR. */
static inline unsigned gvm_cpu_owner(const MachineState *ms, unsigned index)
{
    return ms->qemu_nums > 1 ? index / ms->local_cpus : 0;
}

static inline unsigned gvm_node_id(const MachineState *ms)
{
    return gvm_cpu_owner(ms, ms->local_cpu_start_index);
}

static inline bool gvm_cpu_local(const MachineState *ms, unsigned index)
{
    return ms->qemu_nums <= 1 ||
           (index < ms->smp.cpus && gvm_cpu_owner(ms, index) == gvm_node_id(ms));
}

void gvm_default_sockets(QDict *opts, int local_cpus);
void gvm_topology_init(MachineState *ms, int local_cpus, int first,
                       const char *cluster_iplist);
void gvm_auto_numa(MachineState *ms);
void gvm_cpu_place(MachineState *ms, CPUState *cpu, unsigned index);
void gvm_cpu_ids(MachineState *ms, uint32_t *ids);
