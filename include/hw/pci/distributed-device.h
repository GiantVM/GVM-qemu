/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_PCI_DDEV_H
#define HW_PCI_DDEV_H

#include "hw/pci/pci.h"
#include "hw/pci/pci_device.h"
#include "hw/pci/msi.h"

enum {
    DDEV_PCI_CONFIG_READ = 1,
    DDEV_PCI_CONFIG_WRITE,
    DDEV_PCI_BAR_READ,
    DDEV_PCI_BAR_WRITE,
    DDEV_PCI_INTX,
    DDEV_PCI_RESET,
    DDEV_IOMMU_READ,
    DDEV_IOMMU_WRITE,
    DDEV_PCI_BRIDGE_WRITE,
};

/* Same-version peers; fixed-width requests contain no host pointers. */
typedef struct DDevPCIRequest {
    uint32_t operation;
    uint32_t device_id;
    uint32_t generation;
    uint32_t bar;
    uint64_t offset;
    uint64_t value;
    uint32_t size;
    uint32_t reserved;
} DDevPCIRequest;

typedef struct DDevPCIResponse {
    int32_t status;
    uint32_t generation;
    uint64_t value;
} DDevPCIResponse;

#define DDEV_IOMMU_MAX_NODES 4
#define DDEV_IOMMU_BASE UINT64_C(0xfed90000)
#define DDEV_IOMMU_STRIDE 4096
bool ddev_iommu_enabled(void);
void ddev_iommu_register(void);
hwaddr ddev_iommu_address(unsigned owner);
unsigned ddev_iommu_nodes(void);
unsigned ddev_pci_device_owner(PCIDevice *dev);

bool ddev_pci_enabled(void);
bool ddev_pci_userspace_msi(void);
#ifdef CONFIG_GVM
int ddev_pci_select(PCIDevice *dev);
void ddev_pci_default_mac(PCIDevice *dev);
#endif
void ddev_pci_prepare(void);
void ddev_pci_bootstrap(void);
void ddev_pci_publish(PCIDevice *dev);
void ddev_pci_config_update_begin(PCIDevice *dev);
void ddev_pci_config_update_end(PCIDevice *dev);
void ddev_pci_config_address(uint32_t value);
bool ddev_pci_handle_pio(uint16_t port, MemTxAttrs attrs, void *data,
                         int direction, int size, uint32_t count);
bool ddev_pci_handle_mmio(hwaddr addr, MemTxAttrs attrs, uint8_t *data,
                          unsigned size, bool write);
void ddev_pci_dispatch(const DDevPCIRequest *req, DDevPCIResponse *resp);
int ddev_pci_rpc(int owner, const DDevPCIRequest *req, DDevPCIResponse *resp);
bool ddev_pci_intx_requires_proxy(PCIDevice *dev);
bool ddev_pci_route_intx(PCIDevice *dev, unsigned pin, int change);
void ddev_pci_intx_notify(const DDevPCIRequest *req);
void ddev_pci_intx_dispatch(const DDevPCIRequest *req);
void ddev_pci_set_effective_irq(PCIDevice *dev, unsigned pin, bool level);
void ddev_pci_reset_begin(PCIDevice *dev);
void ddev_pci_reset_end(PCIDevice *dev);
bool ddev_pci_config_will_reset(PCIDevice *dev, uint32_t addr,
                                uint32_t value, unsigned len);

#define DDEV_DIRECTORY_CHUNK 3000
#define DDEV_DIRECTORY_UPDATE_SIZE 448
int ddev_pci_directory_push(unsigned peer, uint64_t serial, unsigned device_id,
                            const void *data, unsigned size);
int ddev_pci_directory_update_dispatch(unsigned peer, unsigned device_id,
                                       const void *data, unsigned size);
void ddev_pci_directory_ack_dispatch(unsigned peer, uint64_t serial,
                                      int status);
int ddev_pci_directory_rpc(int owner, uint32_t offset, void *buffer, uint32_t size);
void ddev_pci_directory_dispatch(uint32_t offset, void *buffer, uint32_t size,
                                 int *status);
bool ddev_pci_forward_msi(MSIMessage msg, int *status);
int ddev_pci_inject_msi(MSIMessage msg);

#endif
