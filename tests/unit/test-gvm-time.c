/*
 * Private guest time publication conversion boundary tests.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/timer/gvm-hpet.h"

static void test_conversion(void)
{
    uint64_t p[6] = { 1000, 100, (7 << 8) + 128,
                     (UINT64_C(8) << 32) | 2560, UINT64_MAX, 1000 };
    uint64_t value;

    g_assert_true(gvm_hpet_time_to_ns(p, 103, &value));
    g_assert_cmpuint(value, ==, 1037);
    p[0] = (uint64_t)-100;
    p[2] = 0;
    g_assert_true(gvm_hpet_time_to_ns(p, 111, &value));
    g_assert_cmpuint(value, ==, 10);
    g_assert_false(gvm_hpet_time_to_ns(p, 101, &value));
}

static void test_wrap_and_bound(void)
{
    uint64_t p[6] = { 0, UINT64_MAX - 4, 0, 10, UINT64_MAX, 100 };
    uint64_t value;

    g_assert_true(gvm_hpet_time_to_ns(p, 2, &value));
    g_assert_cmpuint(value, ==, 70);
    g_assert_false(gvm_hpet_time_to_ns(p, 1000, &value));
    /* A backwards/reset counter is invalid until Linux rebases the tuple. */
    p[1] = 1000;
    g_assert_false(gvm_hpet_time_to_ns(p, 900, &value));
}

static void test_wide_and_overflow(void)
{
    uint64_t p[6] = { 0, 0, 0, (UINT64_C(24) << 32) | (1U << 24),
                     UINT64_MAX, UINT64_C(1) << 50 };
    uint64_t value;

    g_assert_true(gvm_hpet_time_to_ns(p, UINT64_C(1) << 48, &value));
    g_assert_cmpuint(value, ==, UINT64_C(1) << 48);
    p[0] = INT64_MAX - 5;
    p[3] = 10;
    g_assert_false(gvm_hpet_time_to_ns(p, 1, &value));
}

static void test_invalid_tuple(void)
{
    uint64_t p[6] = { 0, 0, 0, 10, UINT64_MAX, 100 };
    uint64_t value;

    p[3] = (UINT64_C(64) << 32) | 10;
    g_assert_false(gvm_hpet_time_to_ns(p, 1, &value));
    p[3] = 0;
    g_assert_false(gvm_hpet_time_to_ns(p, 1, &value));
    p[3] = 10;
    p[4] = UINT32_MAX;
    g_assert_false(gvm_hpet_time_to_ns(p, 1, &value));
    p[4] = UINT64_MAX;
    p[5] = 0;
    g_assert_false(gvm_hpet_time_to_ns(p, 1, &value));
}

static void test_metadata_commit(void)
{
    uint64_t p[11] = { 0, 0, 0, 10, UINT64_MAX, 100,
                       INT64_MAX, 1000, 0, 1000, 1000000 };
    uint64_t commit = (UINT64_C(0xffffffff) << 32) | 1;

    g_assert_true(gvm_hpet_time_commit_valid(p, 0x7ff, commit));
    /* An old tuple, missing bound/offset, invalidation and bad opcode. */
    g_assert_false(gvm_hpet_time_commit_valid(p, 0x3ff, commit));
    p[10] = 0;
    g_assert_false(gvm_hpet_time_commit_valid(p, 0x7ff, commit));
    p[10] = UINT64_MAX;
    g_assert_false(gvm_hpet_time_commit_valid(p, 0x7ff, commit));
    p[10] = 1000000;
    g_assert_false(gvm_hpet_time_commit_valid(p, 0x3f, commit));
    g_assert_false(gvm_hpet_time_commit_valid(p, 0x1ff, commit));
    g_assert_false(gvm_hpet_time_commit_valid(p, 0x7ff, 0));
    g_assert_false(gvm_hpet_time_commit_valid(p, 0x7ff, commit + 1));
    p[3] = 0;
    g_assert_false(gvm_hpet_time_commit_valid(p, 0x7ff, commit));
}

static void test_tick_commit(void)
{
    GvmHpetTickState s = { 0 };
    uint64_t jiffies = 0, gen;
    bool valid = false;

#define WRITE(reg, value) \
    gvm_hpet_tick_write(&s, reg, value, &jiffies, &valid)
    WRITE(GVM_TICK_JIFFIES, 100);
    WRITE(GVM_TICK_BASE, 2000);
    WRITE(GVM_TICK_COMMIT, 1);
    g_assert_true(s.valid && valid);
    g_assert_cmpuint(jiffies, ==, 100);
    g_assert_cmpuint(s.active[1], ==, 2000);
    gen = s.generation;

    WRITE(GVM_TICK_JIFFIES, 101);
    g_assert_true(s.valid);
    g_assert_cmpuint(s.generation, ==, gen);
    g_assert_cmpuint(s.active[0], ==, 100);
    g_assert_cmpuint(jiffies, ==, 100);
    WRITE(GVM_TICK_BASE, 2020);
    g_assert_cmpuint(s.active[1], ==, 2000);
    WRITE(GVM_TICK_COMMIT, 1);
    g_assert_true(s.valid && valid);
    g_assert_cmpuint(jiffies, ==, 101);
    g_assert_cmpuint(s.active[1], ==, 2020);
    g_assert_cmpuint(s.generation, ==, gen + 1);

    /* Partial/invalid commits must not change scalar jiffies. */
    WRITE(GVM_TICK_BASE, 2040);
    WRITE(GVM_TICK_COMMIT, 1);
    g_assert_false(s.valid);
    g_assert_cmpuint(jiffies, ==, 101);
    WRITE(GVM_TICK_JIFFIES, 102);
    WRITE(GVM_TICK_BASE, UINT64_MAX);
    WRITE(GVM_TICK_COMMIT, 1);
    g_assert_false(s.valid);
    g_assert_cmpuint(jiffies, ==, 101);

    /* A standalone update discards pending state as well as validity. */
    WRITE(GVM_TICK_JIFFIES, 103);
    WRITE(GVM_TIME_JIFFIES, 104);
    g_assert_false(s.valid);
    g_assert_cmpuint(s.pending_mask, ==, 0);
    g_assert_cmpuint(jiffies, ==, 104);
    WRITE(GVM_TICK_BASE, 2060);
    WRITE(GVM_TICK_COMMIT, 1);
    g_assert_false(s.valid);
    g_assert_cmpuint(jiffies, ==, 104);

    WRITE(GVM_TICK_JIFFIES, 105);
    WRITE(GVM_TICK_BASE, 2080);
    WRITE(GVM_TICK_COMMIT, 1);
    g_assert_true(s.valid);
    gen = s.generation;
    gvm_hpet_tick_invalidate(&s);
    g_assert_false(s.valid);
    g_assert_cmpuint(s.generation, ==, gen + 1);
    WRITE(GVM_TICK_COMMIT, 1);
    g_assert_false(s.valid);
#undef WRITE
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/gvm/time/conversion", test_conversion);
    g_test_add_func("/gvm/time/wrap-bound", test_wrap_and_bound);
    g_test_add_func("/gvm/time/wide-overflow", test_wide_and_overflow);
    g_test_add_func("/gvm/time/invalid-tuple", test_invalid_tuple);
    g_test_add_func("/gvm/time/metadata-commit", test_metadata_commit);
    g_test_add_func("/gvm/time/tick-commit", test_tick_commit);
    return g_test_run();
}
