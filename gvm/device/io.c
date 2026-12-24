#include "qemu/osdep.h"
#include <linux/kvm.h>
#include "gvm/topology.h"
#include "qemu/error-report.h"
#include "hw/core/cpu.h"
#include "gvm/router.h"
#include "hw/boards.h"
#include "gvm/messages.h"
#include "exec/memory.h"
#include "exec/address-spaces.h"
#include "hw/pci/distributed-device.h"
#include "sysemu/kvm.h"
#include "sysemu/arch_init.h"
#include "qemu/main-loop.h"

static void kvm_handle_remote_io(uint16_t port, MemTxAttrs attrs, void *data,
                                  int direction, int size, uint32_t count)
{
    int i;
    uint8_t *ptr = data;

    for (i = 0; i < count; i++) {
        address_space_rw(&address_space_io, port, attrs,
                         ptr, size,
                         direction == KVM_EXIT_IO_OUT);
        ptr += size;
    }
}

int gvm_io_receive(int peer_id, GvmRpcHeader *hdr,
                   uint8_t *ptr, int cpu_index)
{
    switch (hdr->msg_type) {
    case PIO: {
        size_t fixed = sizeof(int32_t) + sizeof(uint16_t) + sizeof(MemTxAttrs) +
                       2 * sizeof(int) + sizeof(uint32_t);

        if (hdr->data_len < fixed) {
            return -EINVAL;
        }
        uint16_t port;
        memcpy(&port, ptr, sizeof(port));
        ptr += sizeof(uint16_t);
        MemTxAttrs attrs;
        memcpy(&attrs, ptr, sizeof(attrs));
        ptr += sizeof(MemTxAttrs);
        int direction;
        memcpy(&direction, ptr, sizeof(direction));
        ptr += sizeof(int);
        int size;
        memcpy(&size, ptr, sizeof(size));
        ptr += sizeof(int);
        uint32_t count;
        memcpy(&count, ptr, sizeof(count));
        ptr += sizeof(uint32_t);
        if (size <= 0 || count > (hdr->data_len - fixed) / size) {
            return -EINVAL;
        }
        void *pio_data = ptr;

        kvm_handle_remote_io(port, attrs, pio_data, direction, size, count);

        /* A synchronous CONFIG_ADDRESS write also requests a reply. */
        if (hdr->flags == 0) {
            gvm_rpc_send_response(peer_id, PIO, hdr->sequence,
                                      pio_data, count * size);
        }
        break;
    }

    case MMIO: {
        size_t fixed = sizeof(int32_t) + sizeof(hwaddr) + sizeof(MemTxAttrs) +
                       sizeof(int) + sizeof(bool);

        if (hdr->data_len < fixed) {
            return -EINVAL;
        }
        hwaddr addr;
        memcpy(&addr, ptr, sizeof(addr));
        ptr += sizeof(hwaddr);
        MemTxAttrs attrs;
        memcpy(&attrs, ptr, sizeof(attrs));
        ptr += sizeof(MemTxAttrs);
        int len;
        memcpy(&len, ptr, sizeof(len));
        ptr += sizeof(int);
        bool is_write;
        memcpy(&is_write, ptr, sizeof(is_write));
        ptr += sizeof(bool);
        if (len <= 0 || len > hdr->data_len - fixed) {
            return -EINVAL;
        }
        void *mmio_data = ptr;

        if (!ddev_pci_handle_mmio(addr, attrs, mmio_data, len, is_write)) {
            address_space_rw(&address_space_memory, addr, attrs,
                             mmio_data, len, is_write);
        }

        if (hdr->flags == 0) {
            gvm_rpc_send_response(peer_id, MMIO, hdr->sequence,
                                      mmio_data, len);
        }
        break;
    }
    default:
        return -EINVAL;
    }
    return 0;
}

void pio_forwarding(uint16_t port, MemTxAttrs attrs, void *data, int direction,
                    int size, uint32_t count, bool broadcast)
{
    qemu_mutex_lock(&io_forwarding_mutex);

    MachineState *ms = MACHINE(qdev_get_machine());

    size_t data_size = sizeof(int32_t) + sizeof(uint16_t) + sizeof(MemTxAttrs) +
                       sizeof(int) * 2 + sizeof(uint32_t) + (count * size);
    uint8_t *msg_data = g_malloc(data_size);

    uint8_t *ptr = msg_data;
    *(int32_t*)ptr = current_cpu ? current_cpu->cpu_index : CPU_INDEX_ANY;
    ptr += sizeof(int32_t);
    memcpy(ptr, &port, sizeof(uint16_t));
    ptr += sizeof(uint16_t);
    memcpy(ptr, &attrs, sizeof(MemTxAttrs));
    ptr += sizeof(MemTxAttrs);
    memcpy(ptr, &direction, sizeof(int));
    ptr += sizeof(int);
    memcpy(ptr, &size, sizeof(int));
    ptr += sizeof(int);
    memcpy(ptr, &count, sizeof(uint32_t));
    ptr += sizeof(uint32_t);
    memcpy(ptr, data, count * size);
    if (broadcast) {
        for (int i = 0; i < ms->qemu_nums; i++) {
            if (i == gvm_node_id(ms)) {
                continue;
            }

            if (direction == KVM_EXIT_IO_IN) {
                size_t resp_len;
                gvm_rpc_call(i, PIO, msg_data, data_size, data,
                             size * count, &resp_len, 30000);
            } else if (port == 0xcf8 && size == 4 && count == 1 &&
                       ddev_pci_enabled()) {
                /* Drain preceding config writes before scanning another BDF. */
                uint32_t ack;
                size_t len;

                if (gvm_rpc_call(i, PIO, msg_data, data_size,
                                     &ack, sizeof(ack), &len, 30000) < 0 ||
                    len != sizeof(ack) || memcmp(&ack, data, sizeof(ack))) {
                    error_report("GVM PCI address sync failed on peer %d", i);
                    exit(EXIT_FAILURE);
                }
            } else {
                gvm_rpc_send_request(i, PIO, msg_data, data_size);
            }
        }
    } else {
        if (direction == KVM_EXIT_IO_IN) {
            size_t resp_len;
            gvm_rpc_call(0, PIO, msg_data, data_size, data,
                             size * count, &resp_len, 30000);
        } else {
            gvm_rpc_send_request(0, PIO, msg_data, data_size);
        }
    }

    g_free(msg_data);
    qemu_mutex_unlock(&io_forwarding_mutex);
}

void mmio_forwarding(hwaddr addr, MemTxAttrs attrs, uint8_t *data,
                     int len, bool is_write)
{
    uint8_t inline_data[sizeof(int32_t) + sizeof(hwaddr) +
                        sizeof(MemTxAttrs) + sizeof(int) + sizeof(bool) + 8];
    size_t data_size = sizeof(int32_t) + sizeof(hwaddr) +
                       sizeof(MemTxAttrs) + sizeof(int) + sizeof(bool) + len;
    uint8_t *msg_data, *ptr;
    int32_t cpu_index;

    qemu_mutex_lock(&io_forwarding_mutex);

    /* KVM MMIO is at most 8 bytes. The synchronous send consumes this
     * payload before returning; retain the heap fallback for larger callers. */
    msg_data = data_size <= sizeof(inline_data) ?
               inline_data : g_malloc(data_size);
    ptr = msg_data;
    cpu_index = current_cpu ? current_cpu->cpu_index : CPU_INDEX_ANY;
    memcpy(ptr, &cpu_index, sizeof(cpu_index));
    ptr += sizeof(cpu_index);
    memcpy(ptr, &addr, sizeof(addr));
    ptr += sizeof(addr);
    memcpy(ptr, &attrs, sizeof(attrs));
    ptr += sizeof(attrs);
    memcpy(ptr, &len, sizeof(len));
    ptr += sizeof(len);
    memcpy(ptr, &is_write, sizeof(is_write));
    ptr += sizeof(is_write);
    memcpy(ptr, data, len);

    /* A RISC-V hart can release a device lock to the owner immediately
     * after a store. Complete it before a local MMIO access can overtake it. */
    if (!is_write || arch_type == QEMU_ARCH_RISCV) {
        size_t resp_len = 0;
        int ret = gvm_rpc_call(0, MMIO, msg_data, data_size, data,
                               len, &resp_len, 30000);

        if (ret == 0 && resp_len != len) {
            error_report("GiantVM: invalid MMIO response length");
            exit(EXIT_FAILURE);
        }
    } else {
        gvm_rpc_send_request(0, MMIO, msg_data, data_size);
    }

    if (msg_data != inline_data) {
        g_free(msg_data);
    }
    qemu_mutex_unlock(&io_forwarding_mutex);
}
