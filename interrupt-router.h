#ifndef INTERRUPT_ROUTER_H
#define INTERRUPT_ROUTER_H

#include "qemu/thread.h"
#include "exec/memattrs.h"
#include "io/channel-socket.h"
#include "exec/hwaddr.h"
#include "linux/kvm.h"

extern QemuMutex io_forwarding_mutex;
#if defined(CONFIG_GVM) && defined(__aarch64__)
typedef struct kvm_gvm_arm_event GvmArmEvent;
int gvm_arm_deliver(const GvmArmEvent *event);
int gvm_arm_forward(const GvmArmEvent *event);
#endif

int parse_cluster_iplist(const char *cluster_iplist);
char **get_cluster_iplist(uint32_t *len);


void start_io_router(void);
int gvm_private_io_listeners_ready(unsigned local, unsigned nodes);

void mmio_forwarding(hwaddr addr, MemTxAttrs attrs, uint8_t *buf, int len, bool is_write);
void pio_forwarding(uint16_t port, MemTxAttrs attrs, void *data, int direction, int size, uint32_t count, bool broadcast);
void startup_forwarding(int cpu_index, uint32_t val, uint32_t val2, uint32_t dest_id);
void x2apic_forwarding(int cpu_index, __u64 data);
void apic_base_forwarding(int cpu_index, bool host, uint32_t index, __u64 data);
void ioapic_irq_forwarding(int irq, int level);
void ioapic_router_forwarding(struct kvm_irq_routing *routing);
void eoi_forwarding(int isrv);
void shutdown_forwarding(void);
void reset_forwarding(void);
void exit_forwarding(void);
void kvmclock_fetching(uint64_t *kvmclock);

void disconnect_io_router(void);

#endif /* INTERRUPT_ROUTER_H */