/* Private, opt-in HPET publication; not guest RAM and not DSM memory. */
#ifndef GVM_HPET_H
#define GVM_HPET_H
#include "qemu/osdep.h"
#define GVM_TICK_COMMIT 0x40
#define GVM_TICK_JIFFIES 0x48
#define GVM_TICK_BASE 0x50
#define GVM_TIME_MAX_IDLE 0x58
#define GVM_TIME_CAP 0x80
#define GVM_TIME_JIFFIES 0x88
#define GVM_TIME_MONO 0x90
#define GVM_TIME_CYCLE 0x98
#define GVM_TIME_XTIME 0xa0
#define GVM_TIME_MULT_SHIFT 0xa8
#define GVM_TIME_MASK 0xb0
#define GVM_TIME_MAX_CYCLES 0xb8
#define GVM_TIME_COMMIT 0xc0
#define GVM_TIME_NEXT_PERIOD 0xc8
#define GVM_TIME_NEXT_LEAP 0xd0
#define GVM_TIME_OFFS_REAL 0xd8
#define GVM_TIME_OFFS_BOOT 0xe0
#define GVM_TIME_OFFS_TAI 0xe8
/* Read aliases; writes still stage cycle_last and shifted fraction. */
#define GVM_TIME_CLOCK_SEQ GVM_TIME_CYCLE
#define GVM_TIME_GENERATION GVM_TIME_XTIME
#define GVM_TIME_MAGIC UINT64_C(0x47564d54494d4505)
/* Tick and timekeeper writers have separate commit domains. */
typedef struct GvmHpetTickState {
    uint64_t pending[2], active[2], generation;
    unsigned pending_mask;
    bool valid;
} GvmHpetTickState;

static inline void gvm_hpet_tick_invalidate(GvmHpetTickState *s)
{
    s->valid = false;
    s->pending_mask = 0;
    s->generation++;
}

/* Called under the publication mutex. Staging leaves the old pair readable. */
static inline void gvm_hpet_tick_write(GvmHpetTickState *s, uint64_t reg,
                                      uint64_t value, uint64_t *jiffies,
                                      bool *jiffies_valid)
{
    if (reg == GVM_TICK_JIFFIES || reg == GVM_TICK_BASE) {
        unsigned index = (reg - GVM_TICK_JIFFIES) / 8;
        s->pending[index] = value;
        s->pending_mask |= 1U << index;
    } else if (reg == GVM_TICK_COMMIT) {
        s->valid = value == 1 && s->pending_mask == 3 &&
                   s->pending[1] <= INT64_MAX;
        if (s->valid) {
            memcpy(s->active, s->pending, sizeof(s->active));
            *jiffies = s->active[0];
            *jiffies_valid = true;
        }
        s->pending_mask = 0;
        s->generation++;
    } else if (reg == GVM_TIME_JIFFIES) {
        /* Standalone periodic updates cannot promise a coherent tick pair. */
        gvm_hpet_tick_invalidate(s);
        *jiffies = value;
        *jiffies_valid = true;
    }
}
static inline bool gvm_hpet_time_addr(uint64_t addr)
{
    return ((addr >= 0xfed00080 && addr <= 0xfed000e8) ||
            (addr >= 0xfed00040 && addr <= 0xfed00058)) && !(addr & 7);
}
static inline bool gvm_hpet_snapshot_addr(uint64_t addr)
{
    return (addr >= 0xfed00040 && addr <= 0xfed00058 && !(addr & 7)) ||
           addr == 0xfed000f0 || addr == 0xfed00080 ||
           addr == 0xfed00088 || addr == 0xfed00090 || addr == 0xfed000c8 ||
           addr == 0xfed00098 || addr == 0xfed000a0 ||
           (addr >= 0xfed000d0 && addr <= 0xfed000e8 && !(addr & 7));
}
/* Tuple: signed base, cycle_last, shifted fraction, mult/shift, mask, bound. */
static inline bool gvm_hpet_time_tuple_valid(const uint64_t p[6])
{
    return (p[3] >> 32) < 64 && (uint32_t)p[3] != 0 &&
           p[4] == UINT64_MAX && p[5] != 0;
}

/* A conversion plus all offset metadata must arrive before commit. */
static inline bool gvm_hpet_time_commit_valid(const uint64_t p[11],
                                             unsigned mask, uint64_t value)
{
    return mask == 0x7ff && (uint32_t)value == 1 &&
           gvm_hpet_time_tuple_valid(p) && p[10] && p[10] <= INT64_MAX;
}

static inline bool gvm_hpet_time_to_ns(const uint64_t p[6], uint64_t counter,
                                     uint64_t *value)
{
    uint64_t delta;
    __uint128_t fraction;
    __int128 total;

    if (!gvm_hpet_time_tuple_valid(p)) {
        return false;
    }
    delta = (counter - p[1]) & p[4];
    if (delta > p[5]) {
        return false;
    }
    fraction = ((__uint128_t)delta * (uint32_t)p[3] + p[2]) >> (p[3] >> 32);
    total = (__int128)(int64_t)p[0] + (__int128)fraction;
    if (total < 0 || total > INT64_MAX) {
        return false;
    }
    *value = total;
    return true;
}
#ifdef CONFIG_RDMA
bool gvm_hpet_time_read(uint64_t reg, uint64_t *value);
bool gvm_hpet_time_write(uint64_t reg, uint64_t value);
void gvm_hpet_time_reset(void);
void gvm_hpet_snapshot_update(bool enabled, uint64_t offset, uint64_t counter);
bool gvm_hpet_snapshot_local(uint64_t *counter);
bool gvm_hpet_snapshot_local_addr(uint64_t addr, uint64_t *value);
#else
static inline bool gvm_hpet_time_read(uint64_t r, uint64_t *v) { return false; }
static inline bool gvm_hpet_time_write(uint64_t r, uint64_t v) { return false; }
static inline void gvm_hpet_time_reset(void) {}
static inline void gvm_hpet_snapshot_update(bool e, uint64_t o, uint64_t c) {}
static inline bool gvm_hpet_snapshot_local(uint64_t *c) { return false; }
static inline bool gvm_hpet_snapshot_local_addr(uint64_t a, uint64_t *v) { return false; }
#endif
#endif
