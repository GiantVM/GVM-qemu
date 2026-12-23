/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "sysemu/kvm.h"
#include "gvm/clock/clock.h"
#include "gvm/transport/transport.h"

bool gvm_tsc_active;

uint64_t gvm_clock_read(void)
{
    uint32_t lo, hi;

    asm volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static int apply_tsc(const GvmClockSample *sample, uint32_t khz)
{
    struct kvm_gvm_tsc tsc = {
        .host_tsc = sample->local_ticks,
        .guest_tsc = sample->guest_ticks,
        .rate_ppb = sample->rate_ppb,
        .khz = khz,
    };

    return kvm_vm_ioctl(kvm_state, KVM_GVM_SET_TSC, &tsc);
}

void gvm_tsc_start(unsigned node, int guest_khz)
{
    int host = kvm_check_extension(kvm_state, KVM_CAP_GVM_TSC);

    if (host <= 0 || (guest_khz && guest_khz != host)) {
        warn_report("GVM TSC: scaling unavailable or custom frequency, using legacy clock");
        return;
    }
    gvm_clock_start(node, host * 1000ULL, apply_tsc, true);
    gvm_tsc_active = true;
}
