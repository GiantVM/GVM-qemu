#ifndef GVM_MESSAGES_H
#define GVM_MESSAGES_H

#include "gvm/transport/rpc.h"

#define CPU_INDEX_ANY -1

enum forward_type {
    PIO = 1,
    MMIO,
    SHUTDOWN = 14,
    RESET,
    EXIT,
    DDEV_PCI,
    DDEV_DIRECTORY,
    DDEV_INTX,
    DDEV_MSI,
    DDEV_DIRECTORY_UPDATE,
    DDEV_DIRECTORY_ACK,
    GVM_BOOT_READY,
};

typedef int (*GvmArchReceiver)(int peer, GvmRpcHeader *hdr,
                               uint8_t *payload, int cpu);
extern GvmArchReceiver gvm_arch_receive;

int gvm_device_control(int peer, GvmRpcHeader *hdr, void *data);
int gvm_device_receive(int peer_id, GvmRpcHeader *hdr,
                       uint8_t *ptr, int cpu_index);
int gvm_io_receive(int peer_id, GvmRpcHeader *hdr,
                   uint8_t *ptr, int cpu_index);
int gvm_lifecycle_receive(int peer_id, GvmRpcHeader *hdr,
                          uint8_t *ptr, int cpu_index);
#endif
