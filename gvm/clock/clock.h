/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "fit.h"

uint64_t gvm_clock_read(void);
typedef int (*GvmClockApply)(const GvmClockSample *sample, uint32_t khz);
void gvm_clock_start(unsigned node, uint32_t khz, GvmClockApply apply);
int gvm_clock_bootstrap(unsigned node, unsigned nodes, const int *fds,
                        uint64_t hz, uint64_t *offset);
