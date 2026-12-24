/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Ordinary QEMU has no remote peers or DMA staging. */
#include "qemu/osdep.h"
#include "gvm/router.h"

QemuMutex io_forwarding_mutex;

void start_io_router(void)
{
    qemu_mutex_init(&io_forwarding_mutex);
}

void gvm_boot_sync(void)
{
}

void disconnect_io_router(void)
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
