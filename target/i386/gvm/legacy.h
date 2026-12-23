#ifndef GVM_X86_LEGACY_H
#define GVM_X86_LEGACY_H
#include "linux/kvm.h"
#include "gvm/messages.h"

int gvm_x86_receive(int peer, GvmRpcHeader *hdr, uint8_t *ptr, int cpu);
void startup_forwarding(int cpu_index, uint32_t val, uint32_t val2, uint32_t dest_id);
void x2apic_forwarding(int cpu_index, __u64 data);
void apic_base_forwarding(int cpu_index, bool host, uint32_t index, __u64 data);
void ioapic_irq_forwarding(int irq, int level);
void ioapic_router_forwarding(struct kvm_irq_routing *routing);
void eoi_forwarding(int isrv);
void kvmclock_fetching(uint64_t *kvmclock);

#endif
