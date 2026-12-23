/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Ordinary QEMU has no remote peers or DMA staging. */
#include "qemu/osdep.h"
#include "interrupt-router.h"
#include "migration/gvm-private-io.h"

QemuMutex ipi_mutex;
QemuMutex io_forwarding_mutex;

void start_io_router(void)
{
    qemu_mutex_init(&ipi_mutex);
    qemu_mutex_init(&io_forwarding_mutex);
}

void disconnect_io_router(void)
{
}

void eoi_forwarding(int isrv)
{
}

void init_level_deassert_forwarding(int cpu_index)
{
}

void ioapic_irq_forwarding(int irq, int level)
{
}

void ioapic_router_forwarding(struct kvm_irq_routing *routing)
{
}

void irq_forwarding(int cpu_index, int vector_num, int trigger_mode)
{
}

void kvmclock_fetching(uint64_t *kvmclock)
{
}

void lapic_forwarding(int cpu_index, hwaddr addr, uint32_t val)
{
}

void mmio_forwarding(hwaddr addr, MemTxAttrs attrs, uint8_t *data,
                     int len, bool is_write)
{
}

void pio_forwarding(uint16_t port, MemTxAttrs attrs, void *data, int direction,
                    int size, uint32_t count, bool broadcast)
{
}

void reset_forwarding(void)
{
}

void shutdown_forwarding(void)
{
}

void special_interrupt_forwarding(int cpu_index, int mask)
{
}

void startup_forwarding(int cpu_index, uint32_t val, uint32_t val2,uint32_t dest_id)
{
}

void x2apic_forwarding(int cpu_index, __u64 data)
{
}

void exit_forwarding(void)
{
}

void gvm_private_io_complete(const VirtQueueElement *elem, unsigned accessed)
{
}

void gvm_private_io_prepare(const VirtQueueElement *elem)
{
}

bool gvm_private_io_map(AddressSpace *as, hwaddr addr, hwaddr *len,
                        bool write, void **buffer)
{
    return false;
}

bool gvm_private_io_unmap(void *buffer, hwaddr accessed, bool write)
{
    return false;
}

void apic_base_forwarding(int cpu_index, bool host, uint32_t index, __u64 data)
{
}
