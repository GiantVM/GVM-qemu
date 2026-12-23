/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef GVM_DMA_H
#define GVM_DMA_H
#include "exec/memory.h"

#ifdef CONFIG_GVM
bool dsm_ram_access(void);
MemTxResult dsm_ram_copy(void *host, void *buffer, size_t length, bool write);
void *gvm_dma_map(MemoryRegion *mr, ram_addr_t offset, void *ram, hwaddr len,
                  bool write, bool transient, bool writes_prefix);
MemoryRegion *gvm_dma_unmap(void *data, hwaddr len, bool write, hwaddr used,
                            ram_addr_t *offset);
void gvm_dma_unpin(void *ram, hwaddr len, bool write);
#else
#define dsm_ram_access() false
#define dsm_ram_copy(...) MEMTX_ERROR
#define gvm_dma_map(mr, offset, ram, ...) (ram)
static inline MemoryRegion *gvm_dma_unmap(void *data, hwaddr len, bool write,
                                          hwaddr used, ram_addr_t *offset)
{
    g_assert_not_reached();
}
#define gvm_dma_unpin(...) ((void)0)
#endif
#endif
