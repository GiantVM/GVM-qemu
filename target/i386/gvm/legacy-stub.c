#include "qemu/osdep.h"
#include "target/i386/gvm/legacy.h"

void eoi_forwarding(int isrv)
{
}

void ioapic_irq_forwarding(int irq, int level)
{
}

void ioapic_router_forwarding(struct kvm_irq_routing *routing)
{
}

void kvmclock_fetching(uint64_t *kvmclock)
{
}

void startup_forwarding(int cpu_index, uint32_t val, uint32_t val2,uint32_t dest_id)
{
}

void x2apic_forwarding(int cpu_index, __u64 data)
{
}

void apic_base_forwarding(int cpu_index, bool host, uint32_t index, __u64 data)
{
}
