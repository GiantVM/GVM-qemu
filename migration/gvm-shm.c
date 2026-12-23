/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Same-host, two-QEMU transport. Guest RAM and bounded message queues live in
 * POSIX shared mappings. Futexes provide notification, not a socket fallback. */
#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/error-report.h"
#include "qemu/cutils.h"
#include "gvm-shm.h"
#include <sys/mman.h>
#include <sys/syscall.h>
#include <linux/futex.h>
#include <signal.h>

#define SHM_MAGIC 0x47564d53484d3031ULL
#define SHM_SLOTS 16
#define SHM_FRAME 4096
#define SHM_HANDLES 128
#define SHM_HANDLE_BASE 0x40000000
#define SHM_REGIONS 32
struct ram_desc {
    uint32_t ready;
    uint64_t offset, size;
    char name[128];
};
struct shm_control {
    uint64_t magic, ram_size;
    uint32_t version, nodes, cpus, local_cpus, pids[2], cleanup_claim;
    struct ram_desc regions[SHM_REGIONS];
};
struct shm_ring {
    uint32_t head QEMU_ALIGNED(64);
    uint32_t tail QEMU_ALIGNED(64);
    struct { uint32_t size; uint8_t data[SHM_FRAME]; } slot[SHM_SLOTS];
};
struct shm_channel {
    uint32_t ready, connected, closed;
    struct shm_ring ring[2];
};
struct shm_handle {
    struct shm_channel *channel;
    unsigned side;
    char *name;
};
bool gvm_transport_shm;
static struct shm_control *control;
static struct shm_handle handles[SHM_HANDLES];
static unsigned nr_handles, local_node, ram_index;
static uint64_t ram_offset;
static int session_fd = -1;
static char *prefix, *control_name, *ram_name;

static int64_t shm_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
static void shm_wake(uint32_t *word)
{
    syscall(SYS_futex, word, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);
}
static void shm_wait_word(uint32_t *word, uint32_t expected, int64_t deadline)
{
    int64_t left = MIN(deadline - shm_ms(), 10);
    if (left > 0) {
        struct timespec ts = { .tv_sec = 0, .tv_nsec = left * 1000000 };
        syscall(SYS_futex, word, FUTEX_WAIT, expected, &ts, NULL, 0);
    }
}
static void shm_fatal(const char *what)
{
    error_report("GVM shared memory: %s: %s", what, strerror(errno));
    exit(EXIT_FAILURE);
}
static void shm_cleanup(void)
{
    if (!control) return;
    qatomic_store_release(&control->pids[local_node], 0);
    if (!qatomic_load_acquire(&control->pids[0]) &&
        !qatomic_load_acquire(&control->pids[1]) &&
        qatomic_cmpxchg(&control->cleanup_claim, 0, 1) == 0) {
        shm_unlink(control_name);
        shm_unlink(ram_name);
    }
    for (unsigned i = 0; i < nr_handles; i++) {
        if (!handles[i].side && handles[i].name) shm_unlink(handles[i].name);
    }
}
void gvm_shm_init(const char *path, unsigned node, unsigned nodes,
                  uint64_t ram_size, unsigned cpus, unsigned local_cpus)
{
    int64_t deadline = shm_ms() + 30000;
    if (nodes != 2 || node > 1 || path[0] != '/' || !path[1] ||
        strchr(path + 1, '/') || strlen(path) > 180) {
        error_report("-shm-path requires a POSIX name such as /gvm-demo and two nodes");
        exit(EXIT_FAILURE);
    }
    prefix = g_strdup(path);
    control_name = g_strdup_printf("%s.ctl", path);
    ram_name = g_strdup_printf("%s.ram", path);
    local_node = node;
    do {
        session_fd = shm_open(control_name, O_RDWR | O_CLOEXEC |
                              (node == 0 ? O_CREAT | O_EXCL : 0), 0600);
        if (session_fd >= 0) break;
        if (node == 0 || errno != ENOENT || shm_ms() >= deadline)
            shm_fatal("open session (a stale/live name is never reset)");
        usleep(10000);
    } while (true);
    if (node == 0 && ftruncate(session_fd, sizeof(*control)))
        shm_fatal("size session");
    struct stat st;
    while (fstat(session_fd, &st) == 0 && st.st_size != sizeof(*control)) {
        if (shm_ms() >= deadline) { errno = ETIMEDOUT; shm_fatal("session size"); }
        usleep(1000);
    }
    control = mmap(NULL, sizeof(*control), PROT_READ | PROT_WRITE,
                   MAP_SHARED, session_fd, 0);
    if (control == MAP_FAILED) { control = NULL; shm_fatal("map session"); }
    if (node == 0) {
        int fd = shm_open(ram_name, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0 || ftruncate(fd, ram_size)) shm_fatal("create guest RAM");
        close(fd);
        control->version = 1;
        control->nodes = nodes;
        control->cpus = cpus;
        control->local_cpus = local_cpus;
        control->ram_size = ram_size;
        qatomic_store_release(&control->magic, SHM_MAGIC);
    } else {
        while (qatomic_load_acquire(&control->magic) != SHM_MAGIC) {
            if (shm_ms() >= deadline) { errno = ETIMEDOUT; shm_fatal("session ready"); }
            usleep(1000);
        }
    }
    if (control->version != 1 || control->nodes != nodes ||
        control->cpus != cpus || control->local_cpus != local_cpus ||
        control->ram_size != ram_size) {
        error_report("GVM shared memory: mismatched guest topology/RAM");
        exit(EXIT_FAILURE);
    }
    if (qatomic_cmpxchg(&control->pids[node], 0, (uint32_t)getpid())) {
        error_report("GVM shared memory: node already attached");
        exit(EXIT_FAILURE);
    }
    atexit(shm_cleanup);
    gvm_transport_shm = true;
}
int gvm_shm_session_fd(void)
{
    if (!control || ram_offset != control->ram_size) {
        error_report("-shm-path requires memory-backend-ram for all guest RAM");
        exit(EXIT_FAILURE);
    }
    return session_fd;
}

void *gvm_shm_map_ram(const char *name, uint64_t size)
{
    int64_t deadline = shm_ms() + 30000;
    void *ptr;
    int fd;
    if (!control || ram_index >= SHM_REGIONS || strlen(name) >= 128 ||
        (size & 4095) || ram_offset > control->ram_size ||
        size > control->ram_size - ram_offset) {
        errno = EINVAL; return MAP_FAILED;
    }
    struct ram_desc *d = &control->regions[ram_index++];
    if (!local_node) {
        d->offset = ram_offset; d->size = size;
        pstrcpy(d->name, sizeof(d->name), name);
        qatomic_store_release(&d->ready, 1);
    } else {
        while (!qatomic_load_acquire(&d->ready)) {
            if (shm_ms() >= deadline) { errno = ETIMEDOUT; return MAP_FAILED; }
            usleep(1000);
        }
        if (d->offset != ram_offset || d->size != size || strcmp(d->name, name)) {
            errno = EINVAL; return MAP_FAILED;
        }
    }
    fd = shm_open(ram_name, O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0) return MAP_FAILED;
    ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, ram_offset);
    close(fd);
    if (ptr != MAP_FAILED) {
        fprintf(stderr, "GVM SHM RAM: node=%u name=%s offset=%" PRIu64
                        " size=%" PRIu64 "\n", local_node, name, ram_offset, size);
        ram_offset += size;
    }
    return ptr;
}
static struct shm_handle *shm_handle(int handle)
{
    unsigned i = (unsigned)handle - SHM_HANDLE_BASE;
    return i < nr_handles ? &handles[i] : NULL;
}
static int shm_open_channel(int port, bool listener)
{
    int64_t deadline = shm_ms() + 30000;
    char *name = g_strdup_printf("%s.ch.%d", prefix, port);
    int fd;
    struct stat st;
    if (nr_handles == SHM_HANDLES) { g_free(name); return -EMFILE; }
    do {
        fd = shm_open(name, O_RDWR | O_CLOEXEC |
                      (listener ? O_CREAT | O_EXCL : 0), 0600);
        if (fd >= 0) break;
        if (listener || errno != ENOENT || shm_ms() >= deadline) {
            int ret = -errno; g_free(name); return ret;
        }
        usleep(1000);
    } while (true);
    if (listener && ftruncate(fd, sizeof(struct shm_channel))) {
        int ret = -errno; close(fd); shm_unlink(name); g_free(name); return ret;
    }
    while (fstat(fd, &st) == 0 && st.st_size != sizeof(struct shm_channel)) {
        if (shm_ms() >= deadline) { close(fd); g_free(name); return -ETIMEDOUT; }
        usleep(1000);
    }
    struct shm_channel *c = mmap(NULL, sizeof(*c), PROT_READ | PROT_WRITE,
                                 MAP_SHARED, fd, 0);
    close(fd);
    if (c == MAP_FAILED) { int ret = -errno; g_free(name); return ret; }
    if (listener) {
        qatomic_store_release(&c->ready, 1);
    } else {
        while (!qatomic_load_acquire(&c->ready)) {
            if (shm_ms() >= deadline) {
                munmap(c, sizeof(*c)); g_free(name); return -ETIMEDOUT;
            }
            usleep(1000);
        }
        qatomic_store_release(&c->connected, 1);
        shm_wake(&c->connected);
    }
    unsigned i = nr_handles++;
    handles[i] = (struct shm_handle) { c, listener ? 0 : 1, name };
    return SHM_HANDLE_BASE + i;
}
int gvm_shm_listen(int channel) { return shm_open_channel(channel, true); }
int gvm_shm_connect(int channel) { return shm_open_channel(channel, false); }
int gvm_shm_accept(int handle)
{
    struct shm_handle *h = shm_handle(handle);
    int64_t deadline = shm_ms() + 30000;
    if (!h || h->side) return -EINVAL;
    while (!qatomic_load_acquire(&h->channel->connected)) {
        if (shm_ms() >= deadline) return -ETIMEDOUT;
        shm_wait_word(&h->channel->connected, 0, deadline);
    }
    /* Both mappings now exist; no persistent per-channel files are needed. */
    shm_unlink(h->name);
    g_clear_pointer(&h->name, g_free);
    return handle;
}
int gvm_shm_wait(int handle, unsigned timeout)
{
    struct shm_handle *h = shm_handle(handle);
    int64_t deadline = shm_ms() + timeout;
    if (!h) return -EBADF;
    struct shm_ring *r = &h->channel->ring[1 - h->side];
    for (;;) {
        uint32_t head = qatomic_load_acquire(&r->head);
        if (head != qatomic_read(&r->tail)) return 1;
        if (qatomic_load_acquire(&h->channel->closed)) return -ECONNRESET;
        if (shm_ms() >= deadline) return 0;
        shm_wait_word(&r->head, head, deadline);
    }
}
int gvm_shm_send(int handle, const void *data, size_t size, unsigned timeout)
{
    struct shm_handle *h = shm_handle(handle);
    int64_t deadline = shm_ms() + timeout;
    if (!h) return -EBADF;
    if (!size || size > SHM_FRAME) return -EMSGSIZE;
    struct shm_ring *r = &h->channel->ring[h->side];
    uint32_t head = qatomic_read(&r->head);
    for (;;) {
        uint32_t tail = qatomic_load_acquire(&r->tail);
        if (qatomic_load_acquire(&h->channel->closed)) return -ECONNRESET;
        if ((uint32_t)(head - tail) < SHM_SLOTS) break;
        if (shm_ms() >= deadline) return -ETIMEDOUT;
        shm_wait_word(&r->tail, tail, deadline);
    }
    memcpy(r->slot[head % SHM_SLOTS].data, data, size);
    r->slot[head % SHM_SLOTS].size = size;
    qatomic_store_release(&r->head, head + 1);
    shm_wake(&r->head);
    return 0;
}
int gvm_shm_recv(int handle, void *data, size_t capacity, unsigned timeout)
{
    int ret = gvm_shm_wait(handle, timeout);
    if (ret <= 0) return ret ?: -ETIMEDOUT;
    struct shm_handle *h = shm_handle(handle);
    struct shm_ring *r = &h->channel->ring[1 - h->side];
    uint32_t tail = qatomic_read(&r->tail);
    unsigned size = r->slot[tail % SHM_SLOTS].size;
    if (!size || size > SHM_FRAME || size > capacity) return -EMSGSIZE;
    memcpy(data, r->slot[tail % SHM_SLOTS].data, size);
    qatomic_store_release(&r->tail, tail + 1);
    shm_wake(&r->tail);
    return size;
}
void gvm_shm_shutdown(int handle)
{
    struct shm_handle *h = shm_handle(handle);
    if (!h) return;
    qatomic_store_release(&h->channel->closed, 1);
    for (int i = 0; i < 2; i++) {
        shm_wake(&h->channel->ring[i].head);
        shm_wake(&h->channel->ring[i].tail);
    }
}
