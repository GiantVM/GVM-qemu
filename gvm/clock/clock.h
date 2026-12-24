/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "fit.h"

uint64_t gvm_clock_read(void);
typedef int (*GvmClockApply)(const GvmClockSample *sample, uint32_t khz);
void gvm_clock_start(unsigned node, uint64_t hz, GvmClockApply apply,
                     bool use_ib);
typedef int (*GvmClockSetOffset)(uint64_t offset);
int gvm_counter_start(unsigned node, uint64_t hz, GvmClockSetOffset set);
