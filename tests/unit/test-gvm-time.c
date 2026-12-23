/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "hw/timer/gvm-hpet.h"

/* Only the standard main counter can bypass the HPET device model. */
static void test_hpet_snapshot_range(void)
{
    for (uint64_t reg = 0; reg < 0x400; reg++) {
        g_assert_cmpint(gvm_hpet_snapshot_addr(0xfed00000 + reg), ==,
                        reg == 0xf0);
    }
    g_assert_false(gvm_hpet_snapshot_addr(0xfed010f0));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/gvm/hpet/snapshot-range", test_hpet_snapshot_range);
    return g_test_run();
}
