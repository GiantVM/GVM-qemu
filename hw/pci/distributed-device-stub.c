/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Ordinary QEMU has no remote peers or DMA staging. */
#include "qemu/osdep.h"
#include "hw/pci/distributed-device.h"

hwaddr ddev_iommu_address(unsigned owner)
{
    return 0;
}

bool ddev_iommu_enabled(void)
{
    return false;
}

unsigned ddev_iommu_nodes(void)
{
    return 0;
}

void ddev_iommu_register(void)
{
}

void ddev_pci_bootstrap(void)
{
}

void ddev_pci_config_address(uint32_t value)
{
}

void ddev_pci_config_update_begin(PCIDevice *dev)
{
}

void ddev_pci_config_update_end(PCIDevice *dev)
{
}

bool ddev_pci_config_will_reset(PCIDevice *dev, uint32_t addr,
                                uint32_t value, unsigned len)
{
    return false;
}

unsigned ddev_pci_device_owner(PCIDevice *dev)
{
    return 0;
}

bool ddev_pci_userspace_msi(void)
{
    return false;
}

bool ddev_pci_enabled(void)
{
    return false;
}

bool ddev_pci_handle_mmio(hwaddr addr, MemTxAttrs attrs, uint8_t *data,
                          unsigned size, bool write)
{
    return false;
}

bool ddev_pci_handle_pio(uint16_t port, MemTxAttrs attrs, void *data,
                         int direction, int size, uint32_t count)
{
    return false;
}

void ddev_pci_prepare(void)
{
}

void ddev_pci_publish(PCIDevice *dev)
{
}

void ddev_pci_reset_begin(PCIDevice *dev)
{
}

void ddev_pci_reset_end(PCIDevice *dev)
{
}

bool ddev_pci_route_intx(PCIDevice *dev, unsigned pin, int change)
{
    return false;
}

bool ddev_pci_intx_requires_proxy(PCIDevice *dev)
{
    return false;
}

bool ddev_pci_forward_msi(MSIMessage msg, int *status)
{
    return false;
}
