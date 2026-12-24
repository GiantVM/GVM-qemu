/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "sysemu/kvm.h"
#include "sysemu/runstate.h"
#include "hw/core/cpu.h"
#include "gvm/transport/transport.h"
#include "gvm/clock/clock.h"

static uint64_t frequency;
static uint64_t current_offset;
static bool initialized;
static bool pending;
static GvmClockSample queued;

uint64_t gvm_clock_read(void)
{
    uint64_t ticks;

    asm volatile("isb; mrs %0, cntvct_el0; isb" : "=r"(ticks) :: "memory");
    return ticks;
}

static int set_offset(uint64_t ticks)
{
    struct kvm_arm_counter_offset offset = { .counter_offset = ticks };
    int rc = kvm_vm_ioctl(kvm_state, KVM_ARM_SET_COUNTER_OFFSET, &offset);

    if (!rc) {
        current_offset = ticks;
    }
    return rc;
}

/* Predict the leader's counter at commit time, not at packet arrival. */
static int64_t correction(const GvmClockSample *s, uint64_t now)
{
    uint64_t age = now - s->local_ticks;
    int64_t delta, limit = DIV_ROUND_UP(frequency * 3, 1000000);

    if (age > frequency / 5) {
        return 0;
    }
    delta = (int64_t)(s->local_ticks - s->guest_ticks - current_offset);
    delta -= (int64_t)age * s->rate_ppb / 1000000000;
    if (delta > -(int64_t)DIV_ROUND_UP(frequency, 1000000) &&
        delta < (int64_t)DIV_ROUND_UP(frequency, 1000000)) {
        return 0;
    }
    return MIN(MAX(delta, -limit), limit);
}

/*
 * All local KVM_RUN calls have returned. The normal put/load path saves
 * compare values and rechecks timer expiry on entry. A positive offset
 * step must consume less time than has elapsed since the last CPU stopped.
 */
static void commit_offset(CPUState *cpu, run_on_cpu_data data)
{
    uint64_t stopped = gvm_clock_read();
    int64_t step = correction(&queued, stopped);

    if (step) {
        int rc;

        if (step > 0) {
            while (gvm_clock_read() - stopped <= (uint64_t)step) {
                cpu_relax();
            }
        }
        rc = set_offset(current_offset + step);
        if (rc < 0 && rc != -EBUSY) {
            warn_report_once("GVM ARM clock update failed: %s", strerror(-rc));
        }
    }
    qatomic_store_release(&pending, false);
}

static int apply_counter(const GvmClockSample *s, uint32_t khz)
{
    CPUState *cpu;
    static int previous;
    int64_t delta;
    int direction;

    if (!initialized) {
        int rc = set_offset(s->local_ticks - s->guest_ticks);

        initialized = !rc;
        return rc;
    }
    if (qatomic_load_acquire(&pending)) {
        return 0;
    }
    delta = correction(s, gvm_clock_read());
    direction = (delta > 0) - (delta < 0);
    /* Require two consecutive fits with the same direction. */
    if (!direction || previous != direction) {
        previous = direction;
        return 0;
    }
    previous = 0;
    bql_lock();
    if (runstate_is_running()) {
        CPU_FOREACH(cpu) {
            if (cpu->local && !cpu->unplug && cpu->created) {
                queued = *s;
                qatomic_set(&pending, true);
                async_safe_run_on_cpu(cpu, commit_offset, RUN_ON_CPU_NULL);
                break;
            }
        }
    }
    bql_unlock();
    return 0;
}

int gvm_arm_counter_init(unsigned node)
{
    if (kvm_check_extension(kvm_state, KVM_CAP_COUNTER_OFFSET) <= 0) {
        return -EOPNOTSUPP;
    }
    if (gvm_transport_shm) {
        /* Both VMs see one system counter. Drop per-VM creation offsets. */
        return set_offset(0);
    }
    asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    if (!frequency) {
        return -EINVAL;
    }
    gvm_clock_start(node, frequency, apply_counter, false);
    return 0;
}
