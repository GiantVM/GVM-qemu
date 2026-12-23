/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "gvm/clock/fit.h"

static void test_fit(void)
{
    const uint64_t epoch = 1ULL << 56;
    GvmClockSample sample = { 0 };
    ClockPoint p[32];

    for (int sign = -1; sign <= 1; sign++) {
        for (int i = 0; i < ARRAY_SIZE(p); i++) {
            p[i].local = (1ULL << 55) + i * 1000000000ULL;
            p[i].remote = epoch + i * 1000000000ULL + sign * i * 7225;
        }
        g_assert_true(gvm_clock_fit(p, ARRAY_SIZE(p), epoch, &sample));
        g_assert_cmpuint(sample.local_ticks, ==, p[31].local);
        g_assert_cmpuint(sample.guest_ticks, ==, p[31].remote - epoch);
        g_assert_cmpint(sample.rate_ppb, ==, sign * 7225);
    }
}

static void test_invalid(void)
{
    GvmClockSample sample = { 0 };
    ClockPoint p[] = { {1, 1}, {1, 1} };

    g_assert_false(gvm_clock_fit(p, 2, 0, &sample));
    p[1] = (ClockPoint){1000001, 1001001};
    g_assert_false(gvm_clock_fit(p, 2, 0, &sample));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/gvm/tsc/fit", test_fit);
    g_test_add_func("/gvm/tsc/invalid", test_invalid);
    return g_test_run();
}
