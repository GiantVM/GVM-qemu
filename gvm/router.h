#ifndef GVM_ROUTER_H
#define GVM_ROUTER_H

#include "qemu/thread.h"
#include "exec/memattrs.h"
#include "io/channel-socket.h"
#include "exec/hwaddr.h"

extern QemuMutex io_forwarding_mutex;

int parse_cluster_iplist(const char *cluster_iplist);
char **get_cluster_iplist(uint32_t *len);

void start_io_router(void);
void gvm_boot_sync(void);

void mmio_forwarding(hwaddr addr, MemTxAttrs attrs, uint8_t *buf, int len, bool is_write);
void pio_forwarding(uint16_t port, MemTxAttrs attrs, void *data, int direction, int size, uint32_t count, bool broadcast);
void shutdown_forwarding(void);
void reset_forwarding(void);

void disconnect_io_router(void);

#endif /* GVM_ROUTER_H */
