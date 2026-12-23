/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Ordinary QEMU has no remote peers or DMA staging. */
#include "qemu/osdep.h"
#include "hw/vfio/vfio-common.h"
#include "hw/vfio/ddev-dma.h"
#include "hw/vfio/ddev-iavf.h"

void ddev_iavf_free(VFIODevice *dev)
{
}

void ddev_iavf_observe_completion(VFIODevice *dev)
{
}

void ddev_iavf_observe_write(VFIODevice *dev, hwaddr addr, uint32_t value)
{
}

void ddev_iavf_physical_bar_read(VFIORegion *r, hwaddr addr,
                                  unsigned size, uint64_t *value)
{
}

int ddev_iavf_physical_bar_write(VFIORegion *r, hwaddr addr,
                                  uint64_t value, unsigned size)
{
    return 0;
}

void ddev_iavf_reconcile_completion(VFIODevice *dev)
{
}

void ddev_iavf_reset(VFIODevice *dev)
{
}

int ddev_iavf_submit_rx(VFIODevice *dev, hwaddr addr, uint32_t value)
{
    return 0;
}

int ddev_iavf_submit_tx(VFIODevice *dev, hwaddr addr, uint32_t value)
{
    return 0;
}

int ddev_iavf_sync_control_completion(VFIODevice *dev)
{
    return 0;
}

int ddev_iavf_sync_control_write(VFIORegion *region, hwaddr addr, unsigned size)
{
    return 0;
}

int ddev_iavf_sync_data_completion(VFIODevice *dev)
{
    return 0;
}

bool ddev_vfio_dma_enabled(void)
{
    return false;
}

void ddev_vfio_dma_free(VFIOContainerBase *bc)
{
}

int ddev_vfio_dma_map(VFIOContainerBase *bc, hwaddr iova, uint64_t size,
                     void **vaddr, bool readonly, bool will_initialize)
{
    return 0;
}

int ddev_vfio_dma_register(VFIOContainerBase *bc, hwaddr iova, hwaddr gpa,
                           uint64_t size, unsigned direction)
{
    return 0;
}

int ddev_vfio_dma_sync(VFIOContainerBase *bc, bool to_device)
{
    return 0;
}

int ddev_vfio_dma_unmap(VFIOContainerBase *bc, hwaddr iova, uint64_t size)
{
    return 0;
}

int ddev_vfio_physical_attach(VFIODevice *dev, AddressSpace *as)
{
    return 0;
}

int ddev_vfio_physical_mode(void)
{
    return 0;
}

int ddev_vfio_physical_region(VFIOContainerBase *bc,
                               MemoryRegionSection *section, bool add)
{
    return 0;
}
