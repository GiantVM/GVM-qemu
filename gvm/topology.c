/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "qapi/qapi-types-machine.h"
#include "qapi/qmp/qdict.h"
#include "sysemu/numa.h"
#include "gvm/topology.h"
#include "gvm/interrupt-router.h"

/* Only infer sockets for a bare -smp N. Explicit topology takes priority. */
void gvm_default_sockets(QDict *opts, int local_cpus)
{
    QDict *smp = qobject_to(QDict, qdict_get(opts, "smp"));
    const char *count;
    unsigned cpus;

    if (local_cpus <= 0 || !smp || qdict_size(smp) != 1) {
        return;
    }
    count = qdict_get_try_str(smp, "cpus");
    if (count && !qemu_strtoui(count, NULL, 0, &cpus) &&
        cpus > local_cpus && !(cpus % local_cpus)) {
        g_autofree char *sockets = g_strdup_printf("%u", cpus / local_cpus);

        qdict_put_str(smp, "sockets", sockets);
    }
}

void gvm_topology_init(MachineState *ms, int local_cpus, int first,
                       const char *cluster_iplist)
{
    uint32_t hosts;

    if (local_cpus <= 0 || local_cpus > ms->smp.cpus ||
        ms->smp.cpus % local_cpus || first < 0 ||
        first > ms->smp.cpus - local_cpus ||
        first % local_cpus) {
        error_report("-local-cpu requires equal, aligned CPU groups within -smp");
        exit(EXIT_FAILURE);
    }
    ms->local_cpus = local_cpus;
    ms->local_cpu_start_index = first;
    ms->cluster_iplist = cluster_iplist;
    ms->qemu_nums = ms->smp.cpus / local_cpus;
    get_cluster_iplist(&hosts);
    if (hosts != ms->qemu_nums) {
        error_report("-local-cpu requires one address per CPU group (%d)",
                     ms->qemu_nums);
        exit(EXIT_FAILURE);
    }
}

/* Describe the existing RAM in SRAT without changing its backing or DSM home. */
void gvm_auto_numa(MachineState *ms)
{
    unsigned groups = ms->qemu_nums;
    uint64_t size, remaining = ms->ram_size;

    if (groups > MAX_NODES) {
        error_report("Too many GiantVM CPU groups for NUMA (maximum %d)",
                     MAX_NODES);
        exit(EXIT_FAILURE);
    }
    size = QEMU_ALIGN_DOWN(remaining / groups,
                           1ULL << MACHINE_GET_CLASS(ms)->numa_mem_align_shift);
    if (!size) {
        warn_report("Too little RAM for automatic GiantVM NUMA placement");
        return;
    }

    for (unsigned i = 0; i < groups; i++) {
        NumaOptions opts = { .type = NUMA_OPTIONS_TYPE_NODE };
        unsigned first = i * ms->local_cpus;
        unsigned end = i + 1 == groups ? ms->smp.max_cpus :
                                        first + ms->local_cpus;

        /* Spare hotplug slots follow the last populated group. */
        while (end > first) {
            end--;
            QAPI_LIST_PREPEND(opts.u.node.cpus, end);
        }
        set_numa_options(ms, &opts, &error_fatal);
        qapi_free_uint16List(opts.u.node.cpus);
        ms->numa_state->nodes[i].node_mem = i + 1 == groups ? remaining : size;
        remaining -= size;
    }
}
