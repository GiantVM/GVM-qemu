/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_VFIO_DDEV_DMA_H
#define HW_VFIO_DDEV_DMA_H
#include "hw/vfio/vfio-container-base.h"
typedef struct DDevVFIODMA DDevVFIODMA;
enum {
    DDEV_DMA_REGISTER = 1, DDEV_DMA_UNREGISTER = 2,
    DDEV_DMA_SYNC_CPU = 3, DDEV_DMA_SYNC_DEVICE = 4,
};
bool ddev_vfio_dma_enabled(void);
/* will_initialize requires full pool initialization before hardware mapping. */
int ddev_vfio_dma_map(VFIOContainerBase *, hwaddr, uint64_t, void **,
                      bool readonly, bool will_initialize);
int ddev_vfio_dma_unmap(VFIOContainerBase *, hwaddr, uint64_t);
void ddev_vfio_dma_free(VFIOContainerBase *);
int ddev_vfio_dma_register(VFIOContainerBase *bc, hwaddr iova, hwaddr gpa,
                           uint64_t size, unsigned direction);
int ddev_vfio_dma_command(VFIOContainerBase *, unsigned, hwaddr, uint64_t, unsigned);
int ddev_vfio_dma_sync(VFIOContainerBase *, bool);
/* CPU submission only; caller preserves completion and doorbell ordering. */
int ddev_vfio_dma_sync_to_device_range(VFIOContainerBase *, hwaddr, uint64_t);
bool ddev_vfio_dma_range_covered(VFIOContainerBase *, hwaddr, uint64_t);
uint64_t ddev_vfio_dma_count(VFIOContainerBase *);
uint64_t ddev_vfio_dma_epoch(VFIOContainerBase *);
int ddev_vfio_dma_read_cpu(VFIOContainerBase *, hwaddr, void *, uint64_t);
int ddev_vfio_dma_read_baseline(VFIOContainerBase *, hwaddr, void *, uint64_t);
/* Validated CPU snapshot submission under BQL; no guest RAM reread. */
int ddev_vfio_dma_submit_snapshot(VFIOContainerBase *, hwaddr,
                                  const void *, uint64_t);
/* Device snapshot capture and exact publication; caller orders dependencies. */
int ddev_vfio_dma_read_pool(VFIOContainerBase *, hwaddr, void *, uint64_t);
/* Disjoint outputs: DD clear leaves snapshot untouched; caller rechecks status. */
int ddev_vfio_dma_read_rx_descriptor(VFIOContainerBase *, hwaddr,
                                      uint8_t *snapshot, uint64_t *status);

int ddev_vfio_dma_publish_snapshot(VFIOContainerBase *, hwaddr,
                                   const void *, uint64_t);
/* Immutable 32-byte RX writeback: metadata first, DD byte at offset 8 last. */
int ddev_vfio_dma_publish_rx_descriptor(VFIOContainerBase *, hwaddr,
                                        const void *);
/* Same ordered publication for up to 128 contiguous captured writebacks. */
int ddev_vfio_dma_publish_rx_descriptors(VFIOContainerBase *, hwaddr,
                                         const void *, unsigned);
/* Registration lifetime of a native device-writable page, or zero. */
uint64_t ddev_vfio_dma_page_generation(VFIOContainerBase *, hwaddr);
/*
 * Physical DMA prototype: caller holds BQL and supplies system-memory RAM
 * sections only. Authorization installs no hardware map. Materialization must
 * finish before any descriptor/doorbell exposes these bytes to the device.
 * Remove requires the caller to stop DMA and never resume on a failed revoke.
 */
int ddev_vfio_ram_add(VFIOContainerBase *, hwaddr, uint64_t, bool readonly);
int ddev_vfio_ram_remove(VFIOContainerBase *, hwaddr, uint64_t);
/* Queue discovery only: authorized CPU bytes, no pool allocation or DMA map. */
int ddev_vfio_ram_read_cpu(VFIOContainerBase *, hwaddr, void *, uint64_t);
int ddev_vfio_ram_materialize(VFIOContainerBase *, hwaddr, uint64_t,
                              bool device_writes);
/* Existing writable identity mapping; no allocation or persistent pointer. */
bool ddev_vfio_ram_identity_range(VFIOContainerBase *, hwaddr, uint64_t);
/* Same-page warm pair authority check; cold/unsupported retains scalar order. */
int ddev_vfio_ram_materialize_pair(VFIOContainerBase *, hwaddr, hwaddr, uint64_t);
/* Startup only: 0 default, 1 physical prototype, negative invalid setting. */
int ddev_vfio_physical_mode(void);
int ddev_vfio_physical_attach(VFIODevice *, AddressSpace *);
/* 0 legacy, 1 handled authorization/ignored overlay, negative fatal error.
 * Runtime removal with attached devices and materialized pages is unsupported.
 */
int ddev_vfio_physical_region(VFIOContainerBase *, MemoryRegionSection *, bool);

/* Two caller-owned RX payload snapshots, each of size bytes. */
int ddev_vfio_dma_publish_rx_payload_pair(VFIOContainerBase *, hwaddr, hwaddr,
                                          const void *, uint64_t);

/* Read two same-page RX buffers, merging only their individual ranges. */
int ddev_vfio_dma_sync_rx_pair(VFIOContainerBase *, hwaddr, hwaddr, uint64_t);

#endif
