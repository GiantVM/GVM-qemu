/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <math.h>
#include <linux/kvm.h>

typedef struct ClockPoint {
    uint64_t local, remote;
} ClockPoint;

/* Fit remote-local against local cycles, subtracting a nearby origin
 * before converting to double. Do not chase individual network samples. */
static inline bool gvm_tsc_fit(const ClockPoint *p, int n, uint64_t epoch,
                               uint32_t khz, struct kvm_gvm_tsc *sample)
{
    double x = 0, y = 0, xx = 0, xy = 0, slope;
    ClockPoint base = p[n - 1];

    for (int i = 0; i < n; i++) {
        double dx = (int64_t)(p[i].local - base.local);
        double dy = (int64_t)((p[i].remote - base.remote) -
                              (p[i].local - base.local));
        x += dx;
        y += dy;
        xx += dx * dx;
        xy += dx * dy;
    }
    if (!xx || xx * n <= x * x) {
        return false;
    }
    slope = (xy - x * y / n) / (xx - x * x / n);
    if (!(fabs(slope) <= 0.0002)) {
        return false;
    }
    sample->host_tsc = base.local;
    sample->guest_tsc = base.remote - epoch + (int64_t)((y - slope * x) / n);
    sample->rate_ppb = slope * 1e9;
    sample->khz = khz;
    return true;
}
