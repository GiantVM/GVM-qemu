/* Private, opt-in HPET publication; not guest RAM and not DSM memory. */
#ifndef GVM_HPET_H
#define GVM_HPET_H
#include "qemu/osdep.h"
static inline bool gvm_hpet_snapshot_addr(uint64_t addr)
{
    return addr == 0xfed000f0;
}
#ifdef CONFIG_GVM
void gvm_hpet_snapshot_update(bool enabled, uint64_t offset, uint64_t counter);
bool gvm_hpet_snapshot_local(uint64_t *counter);
#else
static inline void gvm_hpet_snapshot_update(bool e, uint64_t o, uint64_t c) {}
static inline bool gvm_hpet_snapshot_local(uint64_t *c) { return false; }
#endif
#endif
