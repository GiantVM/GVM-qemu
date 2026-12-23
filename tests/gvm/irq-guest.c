/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Run inside a stock x86 Linux guest with all CPUs online. */
#define _GNU_SOURCE
#include <cpuid.h>
#include <errno.h>
#include <linux/membarrier.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>

static atomic_int ready;
static atomic_bool done;

static void pin(int cpu)
{
    cpu_set_t mask;

    CPU_ZERO(&mask);
    CPU_SET(cpu, &mask);
    if (sched_setaffinity(0, sizeof(mask), &mask)) {
        perror("sched_setaffinity");
        exit(EXIT_FAILURE);
    }
}

static void *worker(void *arg)
{
    pin((intptr_t)arg);
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&done)) {
        __builtin_ia32_pause();
    }
    return NULL;
}

static void barrier(int cmd)
{
    if (syscall(SYS_membarrier, cmd, 0, 0)) {
        perror("membarrier");
        exit(EXIT_FAILURE);
    }
}

int main(void)
{
    int n = sysconf(_SC_NPROCESSORS_ONLN);
    int cpus[] = { 1, n / 2, n - 1 };
    int count = n >= 4 ? 3 : 1;
    pthread_t threads[3];
    unsigned int a, b, c, d;

    if (n < 2 || n > CPU_SETSIZE) {
        fprintf(stderr, "Expected 2..%d online CPUs\n", CPU_SETSIZE);
        return EXIT_FAILURE;
    }
    __cpuid(0x40000001, a, b, c, d);
    printf("CPUs=%d pv_ipi=%u pv_tlb=%u\n", n, (a >> 11) & 1, (a >> 9) & 1);
    fflush(stdout);
    alarm(60);
    pin(0);
    barrier(MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED);
    for (int i = 0; i < count; i++) {
        int ret = pthread_create(&threads[i], NULL, worker,
                                 (void *)(intptr_t)cpus[i]);

        if (ret) {
            errno = ret;
            perror("pthread_create");
            return EXIT_FAILURE;
        }
    }
    while (atomic_load(&ready) != count) {
        sched_yield();
    }
    for (int i = 0; i < 50; i++) {
        barrier(MEMBARRIER_CMD_PRIVATE_EXPEDITED);
    }
    atomic_store(&done, 1);
    for (int i = 0; i < count; i++) {
        pthread_join(threads[i], NULL);
    }
    puts("Completed 50 expedited barriers");
    return EXIT_SUCCESS;
}
