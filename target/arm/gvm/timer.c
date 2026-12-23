/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "sysemu/kvm.h"
#include "gvm/gvm-transport.h"

#define CLOCK_SAMPLES 24
#define CLOCK_TIMEOUT_MS 30000

static uint64_t read_counter(void)
{
    uint64_t ticks;

    asm volatile("isb; mrs %0, cntvct_el0" : "=r"(ticks) :: "memory");
    return ticks;
}

/*
 * Bootstrap one counter epoch before handing the ordered control sockets
 * to KVM. The lowest-RTT exchange bounds scheduling and queueing noise.
 * Normal guest counter reads remain local to the physical CPU.
 */
int gvm_arm_counter_init(unsigned node, unsigned nodes, const int *fds)
{
    struct kvm_arm_counter_offset offset = { 0 };
    uint64_t freq, best = UINT64_MAX;

    if (kvm_check_extension(kvm_state, KVM_CAP_COUNTER_OFFSET) <= 0) {
        return -EOPNOTSUPP;
    }
    asm volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    if (!node) {
        offset.counter_offset = read_counter();
        for (unsigned peer = 1; peer < nodes; peer++) {
            for (int i = 0; i < CLOCK_SAMPLES; i++) {
                uint64_t request, now;

                if (gvm_tcp_recv_frame(fds[peer], &request, sizeof(request),
                                       CLOCK_TIMEOUT_MS) != sizeof(request)) {
                    return -EIO;
                }
                if (request != freq) {
                    return -EINVAL;
                }
                now = read_counter() - offset.counter_offset;
                if (gvm_tcp_send_frame(fds[peer], &now, sizeof(now),
                                       CLOCK_TIMEOUT_MS)) {
                    return -EIO;
                }
            }
        }
    } else {
        for (int i = 0; i < CLOCK_SAMPLES; i++) {
            uint64_t start = read_counter();
            uint64_t elapsed, remote;

            if (gvm_tcp_send_frame(fds[0], &freq, sizeof(freq),
                                   CLOCK_TIMEOUT_MS) ||
                gvm_tcp_recv_frame(fds[0], &remote, sizeof(remote),
                                   CLOCK_TIMEOUT_MS) != sizeof(remote)) {
                return -EIO;
            }
            elapsed = read_counter() - start;
            if (elapsed < best) {
                best = elapsed;
                offset.counter_offset = start + elapsed / 2 - remote;
            }
        }
    }
    return kvm_vm_ioctl(kvm_state, KVM_ARM_SET_COUNTER_OFFSET, &offset);
}
