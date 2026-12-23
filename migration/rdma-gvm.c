#include "qemu/osdep.h"
#include "sysemu/kvm.h"
#include <linux/kvm.h>
#include "hw/timer/gvm-hpet.h"
#include "qemu/rcu.h"
#include "qemu/host-utils.h"
#include "hw/core/cpu.h"
#include "sysemu/runstate.h"
#include "qemu/atomic.h"
#include "qemu/processor.h"
#include "qemu/timer.h"
#include "hw/timer/hpet.h"
#include "hw/timer/gvm-hpet.h"
#include <poll.h>
#include <sys/eventfd.h>
#include "rdma-gvm.h"
#include "gvm-transport.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <errno.h>
#include <arpa/inet.h>
#include <time.h>
#include <stdbool.h> 

// #define RDMA_DEBUG

#ifdef RDMA_DEBUG
#define debugf(...) printf(__VA_ARGS__)
#else
#define debugf(...) do {} while(0)
#endif


// pending response 
typedef struct pending_response {
    uint64_t sequence;
    uint8_t data[RDMA_BUFFER_SIZE];
    size_t data_len;
    struct pending_response *next;
} pending_response_t;

// RDMA 连接
typedef struct {
    int tcp_fd; /* -1 for RDMA. */
    struct rdma_cm_id *cm_id;
    struct ibv_pd *pd;
    struct ibv_cq *cq;
    struct ibv_comp_channel *cq_channel;
    bool cq_wait_enabled, cq_armed;
    struct ibv_qp *qp;
    
    // Send buffers
    void *send_bufs[RDMA_BUFFER_COUNT];
    struct ibv_mr *send_mrs[RDMA_BUFFER_COUNT];
    int send_free_mask;  // legacy field; the serialized sender uses buffer 0
    bool failed;
    struct ibv_mr *hpet_mr;
    uint64_t hpet_remote_addr;
    uint32_t hpet_remote_key;
    uint64_t hpet_last_sequence, hpet_last_progress_ms;
    
    // Recv buffers
    void *recv_bufs[RDMA_BUFFER_COUNT];
    struct ibv_mr *recv_mrs[RDMA_BUFFER_COUNT];
    
    pthread_mutex_t send_lock;
    pthread_mutex_t recv_lock;
    
    uint64_t next_seq;  // 下一个发送的序列号

    pending_response_t *response_queue;
    pthread_mutex_t response_lock;
} rdma_conn_t;

typedef struct router_work {
    rdma_msg_header_t hdr;
    void *data;
    struct router_work *next;
} router_work_t;

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t ready;
    router_work_t *head, *tail;
    unsigned queued;
    pthread_t thread;
} router_worker_t;

/* Independent request/reply domains; HPET lanes never share CQs or buffers. */
typedef struct RdmaRouterContext {
    int local_id;
    int total_nodes;
    
    // 🔑 四条连接
    rdma_conn_t **request_conns;           // 发送请求
    rdma_conn_t **response_for_req_conns;  // 接收对我请求的响应
    rdma_conn_t **recv_conns;              // 接收请求
    rdma_conn_t **reply_for_recv_conns;    // 发送对请求的回复
    
    pthread_t *recv_threads;
    router_worker_t *workers;
    bool running;
    bool recv_cq_events; /* Immutable: channels created at initialization. */
    bool recv_cq_event_wait; /* Runtime receive policy, atomic access. */
    int stop_fd;
    uint32_t rpc_spin_ns; /* Atomic; snapshot once per completion wait. */
    bool hpet_lane;
    unsigned buffer_count;
} RdmaRouterContext;

static RdmaRouterContext default_ctx = { .stop_fd = -1 };
static RdmaRouterContext *hpet_lanes;
static unsigned hpet_lane_count;

/*
 * A receiver/worker owns one context for its entire lifetime. A synchronous
 * vCPU HPET call selects a lane only for that call and restores its context.
 * This also makes replies from the existing message handler use the same
 * transport domain as the incoming request.
 */
static __thread RdmaRouterContext *router_ctx;
#define g_ctx (*(router_ctx ? router_ctx : &default_ctx))

typedef struct RouterThreadArg {
    RdmaRouterContext *ctx;
    int peer;
} RouterThreadArg;

bool rdma_router_is_hpet_lane(void)
{
    return g_ctx.hpet_lane;
}

unsigned rdma_router_hpet_lanes(void)
{
    return hpet_lane_count;
}

// 消息处理回调
typedef int (*msg_handler_t)(int peer_id, rdma_msg_header_t *hdr, void *data);
static msg_handler_t g_msg_handler = NULL;
static msg_handler_t g_control_handler;


/*
 * CPU-coherent, host-private memory on the supported x86 RDMA hosts.
 * A ring avoids retry starvation when publication is faster than three
 * RDMA READ round trips. Every slot is validated by a separate final READ.
 * No assumption of multiword RDMA READ atomicity is made.
 */
#define HPET_SNAPSHOT_MSG 0x7ff0
#define HPET_SNAPSHOT_SLOTS 256
typedef struct HpetSlot {
    uint64_t sequence, counter, host_ns, generation;
    uint64_t jiffies, mono_ns, time_flags, time_generation;
    uint64_t next_period, clock_seq, next_leap;
    uint64_t offs_real, offs_boot, offs_tai, max_idle;
    uint64_t tick_generation, tick_jiffies, tick_base, reserved[6];
} HpetSlot;
G_STATIC_ASSERT(sizeof(HpetSlot) == 192);
typedef struct HpetPublication {
    uint64_t latest;
    uint64_t reserved[7];
    HpetSlot slots[HPET_SNAPSHOT_SLOTS];
} HpetPublication;
typedef struct HpetDescriptor {
    uint64_t address;
    uint32_t rkey, size;
    uint64_t abi;
} HpetDescriptor;

static HpetPublication hpet_publication QEMU_ALIGNED(64);
static pthread_mutex_t hpet_publish_lock = PTHREAD_MUTEX_INITIALIZER;
static bool hpet_shadow_ready, hpet_shadow_enabled;
static uint64_t hpet_shadow_offset, hpet_shadow_counter, hpet_generation;
static bool hpet_snapshot_enabled, hpet_publish_running, hpet_publish_started;
static bool hpet_snapshot_reads;
static pthread_t hpet_publish_thread;
static unsigned hpet_publish_cpu;
static uint64_t hpet_publish_period_ns = 10000;
static uint64_t hpet_publish_updates, hpet_publish_max_gap, hpet_publish_last_ns;

/* All update state is private to master QEMU and protected by publish_lock. */
static bool hpet_time_enabled, hpet_jiffies_valid, hpet_time_valid;
static uint64_t hpet_jiffies, hpet_time_generation, hpet_time_last_mono;
/* Conversion tuple followed by leap deadline and real/boot/TAI offsets. */
static uint64_t hpet_time_pending[11], hpet_time_active[11];
static uint64_t hpet_time_clock_seq;
static unsigned hpet_time_pending_mask;
static GvmHpetTickState hpet_tick;
static uint64_t hpet_next_period;
static bool hpet_next_period_valid, hpet_next_period_enabled;

#include "gvm-hpet-local.inc.c"

static uint64_t hpet_time_value(const HpetSlot *slot, uint64_t addr)
{
    switch (addr) {
    case 0xfed00040:
        return (slot->time_flags & 16) ? slot->tick_generation : UINT64_MAX;
    case 0xfed00048:
        return slot->tick_jiffies;
    case 0xfed00050:
        return slot->tick_base;
    case 0xfed00058:
        return (slot->time_flags & 4) ? slot->max_idle : UINT64_MAX;
    case 0xfed000f0:
        return slot->counter;
    case 0xfed00080:
        return (slot->time_flags & 1) ? GVM_TIME_MAGIC : 0;
    case 0xfed00088:
        return (slot->time_flags & 2) ? slot->jiffies : UINT64_MAX;
    case 0xfed00090:
        return (slot->time_flags & 4) ? slot->mono_ns : UINT64_MAX;
    case 0xfed000c8:
        return (slot->time_flags & 8) ? slot->next_period : UINT64_MAX;
    case 0xfed00098:
        return (slot->time_flags & 4) ? slot->clock_seq : UINT64_MAX;
    case 0xfed000a0:
        return (slot->time_flags & 4) ? slot->time_generation : UINT64_MAX;
    case 0xfed000d0:
        return slot->next_leap;
    case 0xfed000d8:
        return slot->offs_real;
    case 0xfed000e0:
        return slot->offs_boot;
    case 0xfed000e8:
        return slot->offs_tai;
    default:
        return 0;
    }
}

static void hpet_publish_locked(void)
{
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
    uint64_t seq = qatomic_read(&hpet_publication.latest) + 1;
    HpetSlot *slot = &hpet_publication.slots[seq % HPET_SNAPSHOT_SLOTS];
    uint64_t counter = hpet_shadow_enabled ?
        ((uint64_t)qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
         hpet_shadow_offset) / HPET_CLK_PERIOD : hpet_shadow_counter;

    uint64_t flags = hpet_time_enabled ? 1 : 0;
    uint64_t mono = UINT64_MAX;

    if (hpet_time_enabled && hpet_jiffies_valid) {
        flags |= 2;
    }
    if (hpet_time_enabled && hpet_time_valid && hpet_shadow_enabled) {
        uint64_t value;
        if (gvm_hpet_time_to_ns(hpet_time_active, counter, &value)) {
            /* A single publisher enforces monotonicity in private host RAM. */
            mono = MAX(value, hpet_time_last_mono);
            hpet_time_last_mono = mono;
            flags |= 4;
        }
    }

    if (hpet_time_enabled && hpet_next_period_enabled &&
        hpet_next_period_valid && hpet_shadow_enabled) {
        flags |= 8;
    }

    if (hpet_time_enabled && hpet_tick.valid && hpet_shadow_enabled) {
        flags |= 16;
    }

    /* Invalidate before changing payload, publish the sequence last. */
    qatomic_set(&slot->sequence, 0);
    smp_wmb();
    qatomic_set(&slot->counter, counter);
    qatomic_set(&slot->host_ns, now);
    qatomic_set(&slot->generation, hpet_generation);
    qatomic_set(&slot->jiffies, hpet_jiffies);
    qatomic_set(&slot->mono_ns, mono);
    qatomic_set(&slot->time_flags, flags);
    qatomic_set(&slot->time_generation, hpet_time_generation);
    qatomic_set(&slot->next_period, hpet_next_period);
    qatomic_set(&slot->clock_seq, hpet_time_clock_seq);
    qatomic_set(&slot->next_leap, hpet_time_active[6]);
    qatomic_set(&slot->offs_real, hpet_time_active[7]);
    qatomic_set(&slot->offs_boot, hpet_time_active[8]);
    qatomic_set(&slot->offs_tai, hpet_time_active[9]);
    qatomic_set(&slot->max_idle, hpet_time_active[10]);
    qatomic_set(&slot->tick_generation, hpet_tick.generation);
    qatomic_set(&slot->tick_jiffies, hpet_tick.active[0]);
    qatomic_set(&slot->tick_base, hpet_tick.active[1]);
    smp_wmb();
    qatomic_set(&slot->sequence, seq);
    smp_wmb();
    qatomic_set(&hpet_publication.latest, seq);
    if (hpet_publish_last_ns) {
        hpet_publish_max_gap = MAX(hpet_publish_max_gap,
                                   now - hpet_publish_last_ns);
    }
    hpet_publish_last_ns = now;
    hpet_publish_updates++;
}

void gvm_hpet_snapshot_update(bool enabled, uint64_t offset, uint64_t counter)
{
    pthread_mutex_lock(&hpet_publish_lock);
    hpet_local_control_prepare();
    hpet_time_valid = false;
    hpet_next_period_valid = false;
    gvm_hpet_tick_invalidate(&hpet_tick);
    hpet_time_pending_mask = 0;
    hpet_time_generation++;
    if (!enabled) {
        hpet_jiffies_valid = false;
    }
    hpet_shadow_ready = true;
    hpet_shadow_enabled = enabled;
    hpet_shadow_offset = offset;
    hpet_shadow_counter = counter;
    hpet_generation++;
    hpet_local_control_commit();
    if (hpet_snapshot_enabled && default_ctx.local_id == 0) {
        hpet_publish_locked();
    }
    pthread_mutex_unlock(&hpet_publish_lock);
}

bool gvm_hpet_snapshot_local_addr(uint64_t addr, uint64_t *counter)
{
    if (addr == 0xfed000f0 && gvm_hpet_local_counter_read(counter)) {
        return true;
    }
    if (gvm_hpet_time_cache_read(addr, counter)) {
        return true;
    }
    if (!hpet_snapshot_enabled || default_ctx.local_id != 0) {
        return false;
    }
    for (;;) {
        uint64_t seq = qatomic_load_acquire(&hpet_publication.latest);
        HpetSlot *slot = &hpet_publication.slots[seq % HPET_SNAPSHOT_SLOTS];
        uint64_t before = qatomic_load_acquire(&slot->sequence);
        HpetSlot copy;
        /* Values are protected by the slot's publication sequence. */
        copy.counter = qatomic_read(&slot->counter);
        copy.jiffies = qatomic_read(&slot->jiffies);
        copy.mono_ns = qatomic_read(&slot->mono_ns);
        copy.time_flags = qatomic_read(&slot->time_flags);
        copy.next_period = qatomic_read(&slot->next_period);
        copy.time_generation = qatomic_read(&slot->time_generation);
        copy.clock_seq = qatomic_read(&slot->clock_seq);
        copy.next_leap = qatomic_read(&slot->next_leap);
        copy.offs_real = qatomic_read(&slot->offs_real);
        copy.offs_boot = qatomic_read(&slot->offs_boot);
        copy.offs_tai = qatomic_read(&slot->offs_tai);
        copy.max_idle = qatomic_read(&slot->max_idle);
        copy.tick_generation = qatomic_read(&slot->tick_generation);
        copy.tick_jiffies = qatomic_read(&slot->tick_jiffies);
        copy.tick_base = qatomic_read(&slot->tick_base);
        uint64_t value = hpet_time_value(&copy, addr);
        uint64_t published_ns = qatomic_read(&slot->host_ns);
        smp_rmb();
        if (seq && before == seq && qatomic_read(&slot->sequence) == seq) {
            if ((uint64_t)qemu_clock_get_ns(QEMU_CLOCK_REALTIME) -
                published_ns > 1000000000ULL) {
                fprintf(stderr, "GVM HPET: publisher stalled\n");
                abort();
            }
            *counter = value;
            return true;
        }
    }
}

bool gvm_hpet_snapshot_local(uint64_t *counter)
{
    return gvm_hpet_snapshot_local_addr(0xfed000f0, counter);
}

bool gvm_hpet_time_read(uint64_t reg, uint64_t *value)
{
    if (!hpet_time_enabled || !gvm_hpet_time_addr(0xfed00000 + reg)) {
        return false;
    }
    return gvm_hpet_snapshot_local_addr(0xfed00000 + reg, value);
}

bool gvm_hpet_time_write(uint64_t reg, uint64_t value)
{
    if (!hpet_time_enabled || default_ctx.local_id != 0 ||
        !gvm_hpet_time_addr(0xfed00000 + reg)) {
        return false;
    }
    bool commit = reg == GVM_TICK_COMMIT || reg == GVM_TIME_JIFFIES ||
                  reg == GVM_TIME_COMMIT || reg == GVM_TIME_NEXT_PERIOD;
    pthread_mutex_lock(&hpet_publish_lock);
    if (commit) {
        hpet_data_prepare();
    }
    if (reg == GVM_TIME_MAX_IDLE) {
        hpet_time_pending[10] = value;
        hpet_time_pending_mask |= 1U << 10;
    } else if (reg == GVM_TICK_JIFFIES || reg == GVM_TICK_BASE ||
               reg == GVM_TICK_COMMIT || reg == GVM_TIME_JIFFIES) {
        gvm_hpet_tick_write(&hpet_tick, reg, value,
                            &hpet_jiffies, &hpet_jiffies_valid);
    } else if (reg == GVM_TIME_NEXT_PERIOD) {
        hpet_next_period = value;
        hpet_next_period_valid = value <= INT64_MAX;
    } else if (reg >= GVM_TIME_MONO && reg <= GVM_TIME_MAX_CYCLES) {
        unsigned index = (reg - GVM_TIME_MONO) / 8;
        hpet_time_pending[index] = value;
        hpet_time_pending_mask |= 1U << index;
    } else if (reg >= GVM_TIME_NEXT_LEAP && reg <= GVM_TIME_OFFS_TAI) {
        unsigned index = 6 + (reg - GVM_TIME_NEXT_LEAP) / 8;
        hpet_time_pending[index] = value;
        hpet_time_pending_mask |= 1U << index;
    } else if (reg == GVM_TIME_COMMIT) {
        hpet_time_valid = gvm_hpet_time_commit_valid(hpet_time_pending,
            hpet_time_pending_mask, value);
        if (hpet_time_valid) {
            memcpy(hpet_time_active, hpet_time_pending, sizeof(hpet_time_active));
            hpet_time_clock_seq = value >> 32;
        }
        hpet_time_pending_mask = 0;
        hpet_time_generation++;
    }
    /* Staging registers do not expose a partially updated tuple. */
    if (reg == GVM_TICK_COMMIT || reg == GVM_TIME_JIFFIES || reg == GVM_TIME_COMMIT ||
        reg == GVM_TIME_NEXT_PERIOD) {
        hpet_publish_locked();
    }
    if (commit) {
        hpet_data_commit();
    }
    pthread_mutex_unlock(&hpet_publish_lock);
    return true;
}

void gvm_hpet_time_reset(void)
{
    pthread_mutex_lock(&hpet_publish_lock);
    hpet_data_prepare();
    hpet_time_valid = hpet_jiffies_valid = false;
    hpet_next_period_valid = false;
    gvm_hpet_tick_invalidate(&hpet_tick);
    hpet_time_pending_mask = 0;
    hpet_time_last_mono = 0;
    hpet_time_generation++;
    if (hpet_snapshot_enabled && default_ctx.local_id == 0) {
        hpet_publish_locked();
    }
    hpet_data_commit();
    pthread_mutex_unlock(&hpet_publish_lock);
}

static void *hpet_publisher(void *opaque)
{
    cpu_set_t affinity;
    uint64_t next = 0;
    CPU_ZERO(&affinity);
    CPU_SET(hpet_publish_cpu, &affinity);
    if (pthread_setaffinity_np(pthread_self(), sizeof(affinity), &affinity)) {
        fprintf(stderr, "GVM HPET: cannot pin publisher CPU %u\n",
                hpet_publish_cpu);
        abort();
    }
    pthread_setname_np(pthread_self(), "gvm-hpet-pub");
    while (qatomic_read(&hpet_publish_running)) {
        uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        if (now < next) {
            cpu_relax();
            continue;
        }
        pthread_mutex_lock(&hpet_publish_lock);
        hpet_publish_locked();
        pthread_mutex_unlock(&hpet_publish_lock);
        next = now + hpet_publish_period_ns;
    }
    return NULL;
}

static int hpet_snapshot_start(int local_id, unsigned lanes)
{
    const char *mode = getenv("GVM_HPET_SNAPSHOT");
    const char *cpu = getenv("GVM_HPET_PUBLISH_CPU");
    const char *period = getenv("GVM_HPET_PUBLISH_NS");
    char *end;
    unsigned long value;

    const char *local = getenv("GVM_HPET_LOCAL");
    const char *sync = getenv("GVM_HPET_SYNC_NS");
    if (local && strcmp(local, "0") && strcmp(local, "1")) {
        return -EINVAL;
    }
    if (local && !strcmp(local, "1")) {
        if (!mode || strcmp(mode, "1") || !lanes ||
            default_ctx.total_nodes < 1 || default_ctx.total_nodes > 64) {
            fprintf(stderr, "Local HPET requires 1..64 nodes and HPET snapshot lanes\n");
            return -EINVAL;
        }
        if (sync) {
            errno = 0;
            value = strtoul(sync, &end, 10);
            if (errno || end == sync || *end ||
                (value && (value < 1000000 || value > 1000000000))) {
                return -EINVAL;
            }
            hpet_local_period_ns = value;
        }
        hpet_local_enabled = true;
    }
    if (!mode || !strcmp(mode, "0")) {
        return 0;
    }
    if (strcmp(mode, "1") || !lanes) {
        fprintf(stderr, "GVM HPET snapshot requires independent HPET channels\n");
        return -EINVAL;
    }
    if (local_id == 0) {
        if (!cpu || !hpet_shadow_ready) {
            fprintf(stderr, "GVM HPET snapshot needs HPET and PUBLISH_CPU\n");
            return -EINVAL;
        }
        errno = 0;
        value = strtoul(cpu, &end, 10);
        if (errno || end == cpu || *end || value >= CPU_SETSIZE) {
            return -EINVAL;
        }
        hpet_publish_cpu = value;
        if (period) {
            errno = 0;
            value = strtoul(period, &end, 10);
            if (errno || end == period || *end || value < 1000 ||
                value > 1000000) {
                return -EINVAL;
            }
            hpet_publish_period_ns = value;
        }
    }
    hpet_time_enabled = getenv("GVM_TIME_SNAPSHOT") &&
                        !strcmp(getenv("GVM_TIME_SNAPSHOT"), "1");
    hpet_next_period_enabled = !getenv("GVM_TIME_NEXT_PERIOD") ||
        strcmp(getenv("GVM_TIME_NEXT_PERIOD"), "0");
    if (hpet_time_enabled) {
        fprintf(stderr, "GVM HPET: private guest time snapshots enabled\n");
    }
    hpet_snapshot_enabled = true;
    qatomic_set(&hpet_snapshot_reads, local_id != 0);
    if (!local_id) {
        pthread_mutex_lock(&hpet_publish_lock);
        hpet_publish_locked();
        pthread_mutex_unlock(&hpet_publish_lock);
        qatomic_set(&hpet_publish_running, true);
        if (pthread_create(&hpet_publish_thread, NULL, hpet_publisher, NULL)) {
            return -EIO;
        }
        hpet_publish_started = true;
        fprintf(stderr, "GVM HPET: snapshot publisher CPU %u period %"PRIu64
                " ns, %u slots\n", hpet_publish_cpu, hpet_publish_period_ns,
                HPET_SNAPSHOT_SLOTS);
    }
    return 0;
}

/* Single-instance PV time uses the same model, without any router or DSM. */
int rdma_router_time_local_start(void)
{
    int ret;
    if (g_strcmp0(getenv("GVM_HPET_PVTIME"), "1")) {
        return 0;
    }
    if (!kvm_enabled() || !hpet_shadow_ready ||
        g_strcmp0(getenv("GVM_HPET_SNAPSHOT"), "1") ||
        g_strcmp0(getenv("GVM_HPET_LOCAL"), "1")) {
        fprintf(stderr, "Standalone PV time requires KVM, HPET and local snapshots\n");
        return -EINVAL;
    }
    default_ctx.local_id = 0;
    default_ctx.total_nodes = 1;
    ret = hpet_snapshot_start(0, 1);
    if (!ret) {
        ret = hpet_local_start(0);
    }
    if (!ret) {
        fprintf(stderr, "GVM PV time: single instance, no DSM or transport\n");
    }
    return ret;
}

void rdma_router_time_local_stop(void)
{
    hpet_pv_stop();
    if (hpet_local_vm_handler) {
        qemu_del_vm_change_state_handler(hpet_local_vm_handler);
        hpet_local_vm_handler = NULL;
    }
    if (hpet_publish_started) {
        qatomic_set(&hpet_publish_running, false);
        pthread_join(hpet_publish_thread, NULL);
        hpet_publish_started = false;
    }
    hpet_snapshot_enabled = hpet_local_enabled = hpet_data_enabled = false;
}

static bool hpet_snapshot_descriptor(int peer, rdma_msg_header_t *hdr)
{
    HpetDescriptor desc;
    rdma_conn_t *conn;

    if (hdr->msg_type != HPET_SNAPSHOT_MSG) {
        return false;
    }
    if (!hpet_snapshot_enabled || g_ctx.local_id || hdr->data_len ||
        hdr->flags || !g_ctx.hpet_lane || gvm_transport_tcp) {
        fprintf(stderr, "GVM HPET: snapshot negotiation mismatch\n");
        abort();
    }
    conn = g_ctx.recv_conns[peer];
    if (!conn->hpet_mr) {
        conn->hpet_mr = ibv_reg_mr(conn->pd, &hpet_publication,
                                  sizeof(hpet_publication),
                                  IBV_ACCESS_REMOTE_READ);
        if (!conn->hpet_mr) {
            perror("GVM HPET register publication");
            abort();
        }
    }
    desc = (HpetDescriptor) {
        .address = (uintptr_t)&hpet_publication,
        .rkey = conn->hpet_mr->rkey,
        .size = sizeof(hpet_publication),
        .abi = GVM_TIME_MAGIC,
    };
    if (rdma_router_send_response(peer, hdr->msg_type, hdr->sequence,
                                   &desc, sizeof(desc)) < 0) {
        abort();
    }
    return true;
}

// 前向声明
static int create_connection(const char *host, int port, struct rdma_cm_id *server_cm_id, rdma_conn_t **out_conn, bool event_receive);
static int post_all_recvs(rdma_conn_t *conn);
static int rdma_send_msg(rdma_conn_t *conn, rdma_msg_header_t *hdr, const void *data);
static int rdma_wait_completion(rdma_conn_t *conn, struct ibv_wc *wc);
static void* recv_thread_func(void *arg);
static void *request_worker_func(void *arg);


/* Preserve the independent request/reply streams and control/worker split. */
static rdma_conn_t *tcp_router_connection(int fd, int peer, int channel)
{
    uint32_t hello[] = { 0x47565431, 1, g_ctx.local_id, peer,
                         g_ctx.total_nodes, channel };
    uint32_t remote[G_N_ELEMENTS(hello)];
    if (fd < 0 ||
        gvm_tcp_send_frame(fd, hello, sizeof(hello), 30000) < 0 ||
        gvm_tcp_recv_frame(fd, remote, sizeof(remote), 30000) != sizeof(remote) ||
        remote[0] != hello[0] || remote[1] != hello[1] ||
        remote[2] != peer || remote[3] != g_ctx.local_id ||
        remote[4] != g_ctx.total_nodes || remote[5] != channel) {
        if (fd >= 0) { gvm_transport_close(fd); }
        return NULL;
    }
    rdma_conn_t *conn = g_new0(rdma_conn_t, 1);
    conn->tcp_fd = fd;
    conn->next_seq = 1;
    conn->recv_bufs[0] = g_malloc(RDMA_BUFFER_SIZE);
    pthread_mutex_init(&conn->send_lock, NULL);
    pthread_mutex_init(&conn->recv_lock, NULL);
    pthread_mutex_init(&conn->response_lock, NULL);
    return conn;
}
static int tcp_router_init(char **hosts, int base)
{
    int listeners[16][2];
    int local = g_ctx.local_id, nodes = g_ctx.total_nodes;
    if (nodes < 2 || nodes > 16 || local < 0 || local >= nodes) { return -EINVAL; }
    for (int i = 0; i < nodes; i++) {
        if (i == local) { continue; }
        for (int j = 0; j < 2; j++) {
            listeners[i][j] = gvm_tcp_listen(hosts[local],
                                            base + i * nodes * 2 + local * 2 + j);
            if (listeners[i][j] < 0) { return listeners[i][j]; }
        }
    }
    for (int i = 0; i < nodes; i++) {
        if (i == local) { continue; }
        for (int step = 0; step < 2; step++) {
            bool outgoing = (local < i) == (step == 0);
            for (int j = 0; j < 2; j++) {
                int fd = outgoing ?
                    gvm_tcp_connect(hosts[i], base + local * nodes * 2 + i * 2 + j) :
                    gvm_tcp_accept(listeners[i][j]);
                rdma_conn_t *c = tcp_router_connection(fd, i, j);
                if (!c) { return -EPROTO; }
                if (outgoing) {
                    if (!j) { g_ctx.request_conns[i] = c; }
                    else { g_ctx.reply_for_recv_conns[i] = c; }
                } else if (!j) { g_ctx.recv_conns[i] = c; }
                else { g_ctx.response_for_req_conns[i] = c; }
            }
        }
        gvm_transport_close(listeners[i][0]);
        gvm_transport_close(listeners[i][1]);
    }
    return 0;
}
static int tcp_router_recv(rdma_conn_t *conn, struct ibv_wc *wc, unsigned timeout)
{
    int ret = gvm_tcp_recv_frame(conn->tcp_fd, conn->recv_bufs[0],
                                 RDMA_BUFFER_SIZE, timeout);
    if (ret < 0) { conn->failed = true; return ret; }
    *wc = (struct ibv_wc) { .wr_id = 0, .status = IBV_WC_SUCCESS,
                           .opcode = IBV_WC_RECV, .byte_len = ret };
    return 1;
}

/*
 * Called by the main-loop control plane after router initialization. Connection
 * storage stays valid until cleanup; only the receiver changes its fallback
 * flag, which must be read atomically here. Never re-enable a failed channel.
 */
bool rdma_router_get_recv_cq_events(void)
{
    if (!qatomic_read(&g_ctx.running) ||
        !qatomic_read(&g_ctx.recv_cq_event_wait) || !g_ctx.recv_conns) {
        return false;
    }
    for (int i = 0; i < g_ctx.total_nodes; i++) {
        rdma_conn_t *conn = g_ctx.recv_conns[i];

        if (i != g_ctx.local_id &&
            (!conn || !qatomic_read(&conn->cq_wait_enabled))) {
            return false;
        }
    }
    return true;
}

int rdma_router_set_recv_cq_events(bool enabled)
{
    if (!qatomic_read(&g_ctx.running) || !g_ctx.recv_conns) {
        return -ESHUTDOWN;
    }
    if (enabled) {
        if (!g_ctx.recv_cq_events) {
            return -ENOTSUP;
        }
        for (int i = 0; i < g_ctx.total_nodes; i++) {
            rdma_conn_t *conn = g_ctx.recv_conns[i];

            if (i != g_ctx.local_id &&
                (!conn || !conn->cq_channel ||
                 !qatomic_read(&conn->cq_wait_enabled))) {
                return -ENOTSUP;
            }
        }
    }
    /*
     * A blocked receiver observes the new policy within its 100 ms poll bound.
     * Do not consume or write the shared stop fd for a configuration change.
     * Pending CQ events/armed state remain owned by the receiver and are
     * acknowledged on resuming event mode or during shutdown.
     */
    qatomic_set(&g_ctx.recv_cq_event_wait, enabled);
    return 0;
}

/* A live policy change affects new waits, never CQ ownership or DMA state. */
uint64_t rdma_router_get_rpc_spin_ns(void)
{
    return qatomic_read(&g_ctx.rpc_spin_ns);
}

int rdma_router_set_rpc_spin_ns(uint64_t budget)
{
    if (budget > 20000) {
        return -EINVAL;
    }
    qatomic_set(&g_ctx.rpc_spin_ns, (uint32_t)budget);
    return 0;
}

// ============ 初始化 ============
static int rdma_router_init_one(int local_id, int total_nodes,
                                char **hosts, int base_port)
{
    debugf("[RDMA Router] Initializing local_id=%d, total=%d\n", local_id, total_nodes);
    
    g_ctx.buffer_count = g_ctx.hpet_lane ? 8 : RDMA_BUFFER_COUNT;
    g_ctx.rpc_spin_ns = g_ctx.hpet_lane ? 20000 : 0;
    g_ctx.local_id = local_id;
    g_ctx.total_nodes = total_nodes;
    qatomic_set(&g_ctx.running, true);
    g_ctx.recv_cq_events = !gvm_transport_tcp &&
        g_strcmp0(getenv("GVM_DDEV_RDMA_RECV_CQ_EVENTS"), "1") == 0;
    qatomic_set(&g_ctx.recv_cq_event_wait, g_ctx.recv_cq_events);
    if (g_ctx.recv_cq_events) {
        g_ctx.stop_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (g_ctx.stop_fd < 0) {
            return -1;
        }
    }
    
    g_ctx.request_conns = calloc(total_nodes, sizeof(rdma_conn_t*));
    g_ctx.response_for_req_conns = calloc(total_nodes, sizeof(rdma_conn_t*));
    g_ctx.recv_conns = calloc(total_nodes, sizeof(rdma_conn_t*));
    g_ctx.reply_for_recv_conns = calloc(total_nodes, sizeof(rdma_conn_t*));
    g_ctx.recv_threads = calloc(total_nodes, sizeof(pthread_t));
    g_ctx.workers = calloc(total_nodes, sizeof(*g_ctx.workers));
    
    if (gvm_transport_tcp) {
        int ret = tcp_router_init(hosts, base_port);
        if (ret < 0) {
            fprintf(stderr, "GVM TCP router initialization failed: %s\n", strerror(-ret));
            return ret;
        }
        goto start_workers;
    }
    // ========== 创建所有 listener ==========
    struct rdma_cm_id ***listeners = calloc(total_nodes, sizeof(struct rdma_cm_id**));
    for (int i = 0; i < total_nodes; i++) {
        listeners[i] = calloc(2, sizeof(struct rdma_cm_id*));
    }
    
    for (int i = 0; i < total_nodes; i++) {
        if (i == local_id) continue;
        
        // Listener 1: 接收请求
        int port1 = base_port + i * total_nodes * 2 + local_id * 2;
        struct rdma_cm_id *listen_id1;
        struct rdma_event_channel *cm_channel1 = rdma_create_event_channel();
        rdma_create_id(cm_channel1, &listen_id1, NULL, RDMA_PS_TCP);
        
        struct sockaddr_in addr1;
        memset(&addr1, 0, sizeof(addr1));
        addr1.sin_family = AF_INET;
        addr1.sin_addr.s_addr = inet_addr(hosts[local_id]);
        addr1.sin_port = htons(port1);
        
        rdma_bind_addr(listen_id1, (struct sockaddr*)&addr1);
        rdma_listen(listen_id1, 10);
        listeners[i][0] = listen_id1;
        
        debugf("[RDMA Router] Listening on %s:%d for requests from peer %d\n", 
               hosts[local_id], port1, i);
        
        // Listener 2: 接收响应
        int port2 = base_port + i * total_nodes * 2 + local_id * 2 + 1;
        struct rdma_cm_id *listen_id2;
        struct rdma_event_channel *cm_channel2 = rdma_create_event_channel();
        rdma_create_id(cm_channel2, &listen_id2, NULL, RDMA_PS_TCP);
        
        struct sockaddr_in addr2;
        memset(&addr2, 0, sizeof(addr2));
        addr2.sin_family = AF_INET;
        addr2.sin_addr.s_addr = inet_addr(hosts[local_id]);
        addr2.sin_port = htons(port2);
        
        rdma_bind_addr(listen_id2, (struct sockaddr*)&addr2);
        rdma_listen(listen_id2, 10);
        listeners[i][1] = listen_id2;
        
        debugf("[RDMA Router] Listening on %s:%d for responses from peer %d\n",
               hosts[local_id], port2, i);
    }
    
    debugf("[RDMA Router] Waiting for all listeners to be ready...\n");
    sleep(5);
    
    // ========== 🔑 关键改动：逐对建立连接 ==========
    for (int i = 0; i < total_nodes; i++) {
        if (i == local_id) continue;
        
        if (local_id < i) {
            // ===== 我的 ID 小，我先主动连接，再被动接受 =====
            
            debugf("[RDMA Router] Establishing connections with peer %d (I connect first)...\n", i);
            
            // 步骤1：主动连接 2 条
            int port1 = base_port + local_id * total_nodes * 2 + i * 2;
            rdma_conn_t *conn1;
            debugf("[RDMA] Connecting to %s:%d (request channel)\n", hosts[i], port1);
            int retry = 0;
            while (retry < 60) {
                if (create_connection(hosts[i], port1, NULL, &conn1, false) == 0) {
                    break;
                }
                retry++;
                sleep(1);
            }
            if (retry >= 60) {
                fprintf(stderr, "[RDMA Router] Failed to connect request channel to %d\n", i);
                return -1;
            }
            g_ctx.request_conns[i] = conn1;
            debugf("[RDMA Router] Connected request channel to peer %d\n", i);
            
            int port2 = base_port + local_id * total_nodes * 2 + i * 2 + 1;
            rdma_conn_t *conn2;
            debugf("[RDMA] Connecting to %s:%d (reply channel)\n", hosts[i], port2);
            retry = 0;
            while (retry < 60) {
                if (create_connection(hosts[i], port2, NULL, &conn2, false) == 0) {
                    break;
                }
                retry++;
                sleep(1);
            }
            if (retry >= 60) {
                fprintf(stderr, "[RDMA Router] Failed to connect reply channel to %d\n", i);
                return -1;
            }
            g_ctx.reply_for_recv_conns[i] = conn2;
            debugf("[RDMA Router] Connected reply channel to peer %d\n", i);
            
            // 步骤2：被动接受 2 条（对方会连接我）
            debugf("[RDMA Router] Waiting for request connection from peer %d...\n", i);
            struct rdma_cm_event *event1;
            rdma_get_cm_event(listeners[i][0]->channel, &event1);
            if (event1->event != RDMA_CM_EVENT_CONNECT_REQUEST) {
                fprintf(stderr, "[RDMA Router] Unexpected event\n");
                return -1;
            }
            
            rdma_conn_t *recv_conn;
            if (create_connection(NULL, 0, event1->id, &recv_conn, true) < 0) {
                return -1;
            }
            
            struct ibv_qp_init_attr qp_attr1;
            memset(&qp_attr1, 0, sizeof(qp_attr1));
            qp_attr1.send_cq = recv_conn->cq;
            qp_attr1.recv_cq = recv_conn->cq;
            qp_attr1.qp_type = IBV_QPT_RC;
            qp_attr1.cap.max_send_wr = g_ctx.buffer_count;
            qp_attr1.cap.max_recv_wr = g_ctx.buffer_count;
            qp_attr1.cap.max_send_sge = 1;
            qp_attr1.cap.max_recv_sge = 1;
            
            rdma_create_qp(recv_conn->cm_id, recv_conn->pd, &qp_attr1);
            recv_conn->qp = recv_conn->cm_id->qp;
            post_all_recvs(recv_conn);
            
            struct rdma_conn_param cm_params1;
            memset(&cm_params1, 0, sizeof(cm_params1));
            cm_params1.responder_resources = 1;
            cm_params1.initiator_depth = 1;
            cm_params1.retry_count = 7;
            cm_params1.rnr_retry_count = 7;
            rdma_accept(recv_conn->cm_id, &cm_params1);
            rdma_ack_cm_event(event1);
            
            rdma_get_cm_event(recv_conn->cm_id->channel, &event1);
            if (event1->event != RDMA_CM_EVENT_ESTABLISHED) {
                fprintf(stderr, "[RDMA Router] Connection not established\n");
                return -1;
            }
            rdma_ack_cm_event(event1);
            
            g_ctx.recv_conns[i] = recv_conn;
            rdma_destroy_id(listeners[i][0]);
            debugf("[RDMA Router] Accepted request connection from peer %d\n", i);
            
            // 接受响应连接
            debugf("[RDMA Router] Waiting for response connection from peer %d...\n", i);
            struct rdma_cm_event *event2;
            rdma_get_cm_event(listeners[i][1]->channel, &event2);
            if (event2->event != RDMA_CM_EVENT_CONNECT_REQUEST) {
                fprintf(stderr, "[RDMA Router] Unexpected event\n");
                return -1;
            }
            
            rdma_conn_t *resp_conn;
            if (create_connection(NULL, 0, event2->id, &resp_conn, false) < 0) {
                return -1;
            }
            
            struct ibv_qp_init_attr qp_attr2;
            memset(&qp_attr2, 0, sizeof(qp_attr2));
            qp_attr2.send_cq = resp_conn->cq;
            qp_attr2.recv_cq = resp_conn->cq;
            qp_attr2.qp_type = IBV_QPT_RC;
            qp_attr2.cap.max_send_wr = g_ctx.buffer_count;
            qp_attr2.cap.max_recv_wr = g_ctx.buffer_count;
            qp_attr2.cap.max_send_sge = 1;
            qp_attr2.cap.max_recv_sge = 1;
            
            rdma_create_qp(resp_conn->cm_id, resp_conn->pd, &qp_attr2);
            resp_conn->qp = resp_conn->cm_id->qp;
            post_all_recvs(resp_conn);
            
            struct rdma_conn_param cm_params2;
            memset(&cm_params2, 0, sizeof(cm_params2));
            cm_params2.responder_resources = 1;
            cm_params2.initiator_depth = 1;
            cm_params2.retry_count = 7;
            cm_params2.rnr_retry_count = 7;
            rdma_accept(resp_conn->cm_id, &cm_params2);
            rdma_ack_cm_event(event2);
            
            rdma_get_cm_event(resp_conn->cm_id->channel, &event2);
            if (event2->event != RDMA_CM_EVENT_ESTABLISHED) {
                fprintf(stderr, "[RDMA Router] Connection not established\n");
                return -1;
            }
            rdma_ack_cm_event(event2);
            
            g_ctx.response_for_req_conns[i] = resp_conn;
            rdma_destroy_id(listeners[i][1]);
            debugf("[RDMA Router] Accepted response connection from peer %d\n", i);
            
            debugf("[RDMA Router] All 4 connections established with peer %d\n", i);
            
        } else {
            // ===== 我的 ID 大，我先被动接受，再主动连接 =====
            
            debugf("[RDMA Router] Establishing connections with peer %d (I accept first)...\n", i);
            
            // 步骤1：被动接受 2 条（对方会先连接我）
            debugf("[RDMA Router] Waiting for request connection from peer %d...\n", i);
            struct rdma_cm_event *event1;
            rdma_get_cm_event(listeners[i][0]->channel, &event1);
            if (event1->event != RDMA_CM_EVENT_CONNECT_REQUEST) {
                fprintf(stderr, "[RDMA Router] Unexpected event\n");
                return -1;
            }
            
            rdma_conn_t *recv_conn;
            if (create_connection(NULL, 0, event1->id, &recv_conn, true) < 0) {
                return -1;
            }
            
            struct ibv_qp_init_attr qp_attr1;
            memset(&qp_attr1, 0, sizeof(qp_attr1));
            qp_attr1.send_cq = recv_conn->cq;
            qp_attr1.recv_cq = recv_conn->cq;
            qp_attr1.qp_type = IBV_QPT_RC;
            qp_attr1.cap.max_send_wr = g_ctx.buffer_count;
            qp_attr1.cap.max_recv_wr = g_ctx.buffer_count;
            qp_attr1.cap.max_send_sge = 1;
            qp_attr1.cap.max_recv_sge = 1;
            
            rdma_create_qp(recv_conn->cm_id, recv_conn->pd, &qp_attr1);
            recv_conn->qp = recv_conn->cm_id->qp;
            post_all_recvs(recv_conn);
            
            struct rdma_conn_param cm_params1;
            memset(&cm_params1, 0, sizeof(cm_params1));
            cm_params1.responder_resources = 1;
            cm_params1.initiator_depth = 1;
            cm_params1.retry_count = 7;
            cm_params1.rnr_retry_count = 7;
            rdma_accept(recv_conn->cm_id, &cm_params1);
            rdma_ack_cm_event(event1);
            
            rdma_get_cm_event(recv_conn->cm_id->channel, &event1);
            if (event1->event != RDMA_CM_EVENT_ESTABLISHED) {
                fprintf(stderr, "[RDMA Router] Connection not established\n");
                return -1;
            }
            rdma_ack_cm_event(event1);
            
            g_ctx.recv_conns[i] = recv_conn;
            rdma_destroy_id(listeners[i][0]);
            debugf("[RDMA Router] Accepted request connection from peer %d\n", i);
            
            // 接受响应连接
            debugf("[RDMA Router] Waiting for response connection from peer %d...\n", i);
            struct rdma_cm_event *event2;
            rdma_get_cm_event(listeners[i][1]->channel, &event2);
            if (event2->event != RDMA_CM_EVENT_CONNECT_REQUEST) {
                fprintf(stderr, "[RDMA Router] Unexpected event\n");
                return -1;
            }
            
            rdma_conn_t *resp_conn;
            if (create_connection(NULL, 0, event2->id, &resp_conn, false) < 0) {
                return -1;
            }
            
            struct ibv_qp_init_attr qp_attr2;
            memset(&qp_attr2, 0, sizeof(qp_attr2));
            qp_attr2.send_cq = resp_conn->cq;
            qp_attr2.recv_cq = resp_conn->cq;
            qp_attr2.qp_type = IBV_QPT_RC;
            qp_attr2.cap.max_send_wr = g_ctx.buffer_count;
            qp_attr2.cap.max_recv_wr = g_ctx.buffer_count;
            qp_attr2.cap.max_send_sge = 1;
            qp_attr2.cap.max_recv_sge = 1;
            
            rdma_create_qp(resp_conn->cm_id, resp_conn->pd, &qp_attr2);
            resp_conn->qp = resp_conn->cm_id->qp;
            post_all_recvs(resp_conn);
            
            struct rdma_conn_param cm_params2;
            memset(&cm_params2, 0, sizeof(cm_params2));
            cm_params2.responder_resources = 1;
            cm_params2.initiator_depth = 1;
            cm_params2.retry_count = 7;
            cm_params2.rnr_retry_count = 7;
            rdma_accept(resp_conn->cm_id, &cm_params2);
            rdma_ack_cm_event(event2);
            
            rdma_get_cm_event(resp_conn->cm_id->channel, &event2);
            if (event2->event != RDMA_CM_EVENT_ESTABLISHED) {
                fprintf(stderr, "[RDMA Router] Connection not established\n");
                return -1;
            }
            rdma_ack_cm_event(event2);
            
            g_ctx.response_for_req_conns[i] = resp_conn;
            rdma_destroy_id(listeners[i][1]);
            debugf("[RDMA Router] Accepted response connection from peer %d\n", i);
            
            // 步骤2：主动连接 2 条
            int port1 = base_port + local_id * total_nodes * 2 + i * 2;
            rdma_conn_t *conn1;
            debugf("[RDMA] Connecting to %s:%d (request channel)\n", hosts[i], port1);
            int retry = 0;
            while (retry < 60) {
                if (create_connection(hosts[i], port1, NULL, &conn1, false) == 0) {
                    break;
                }
                retry++;
                sleep(1);
            }
            if (retry >= 60) {
                fprintf(stderr, "[RDMA Router] Failed to connect request channel to %d\n", i);
                return -1;
            }
            g_ctx.request_conns[i] = conn1;
            debugf("[RDMA Router] Connected request channel to peer %d\n", i);
            
            int port2 = base_port + local_id * total_nodes * 2 + i * 2 + 1;
            rdma_conn_t *conn2;
            debugf("[RDMA] Connecting to %s:%d (reply channel)\n", hosts[i], port2);
            retry = 0;
            while (retry < 60) {
                if (create_connection(hosts[i], port2, NULL, &conn2, false) == 0) {
                    break;
                }
                retry++;
                sleep(1);
            }
            if (retry >= 60) {
                fprintf(stderr, "[RDMA Router] Failed to connect reply channel to %d\n", i);
                return -1;
            }
            g_ctx.reply_for_recv_conns[i] = conn2;
            debugf("[RDMA Router] Connected reply channel to peer %d\n", i);
            
            debugf("[RDMA Router] All 4 connections established with peer %d\n", i);
        }
    }
    
    // 清理 listeners
    for (int i = 0; i < total_nodes; i++) {
        free(listeners[i]);
    }
    free(listeners);
    
start_workers:
    // 启动接收线程
    for (int i = 0; i < total_nodes; i++) {
        if (i == local_id) continue;
        
        if (!g_ctx.hpet_lane) {
            router_worker_t *worker = &g_ctx.workers[i];
            pthread_mutex_init(&worker->lock, NULL);
            pthread_cond_init(&worker->ready, NULL);
            RouterThreadArg *work_peer = g_new(RouterThreadArg, 1);
            *work_peer = (RouterThreadArg) { .ctx = &g_ctx, .peer = i };
            if (pthread_create(&worker->thread, NULL, request_worker_func,
                               work_peer)) {
                g_free(work_peer);
                return -1;
            }
        }
        RouterThreadArg *peer_id = g_new(RouterThreadArg, 1);
        *peer_id = (RouterThreadArg) { .ctx = &g_ctx, .peer = i };
        if (pthread_create(&g_ctx.recv_threads[i], NULL, recv_thread_func,
                           peer_id)) {
            g_free(peer_id);
            return -1;
        }
    }
    
    debugf("[RDMA Router] Initialization complete\n");
    return 0;
}

int rdma_router_init(int local_id, int total_nodes, char **hosts, int base_port)
{
    const char *value = getenv("GVM_HPET_RPC_CHANNELS");
    char *end;
    unsigned long lanes = 0;
    int ret, stride;

    if (value) {
        errno = 0;
        lanes = strtoul(value, &end, 10);
        if (errno || end == value || *end || lanes > 16) {
            fprintf(stderr, "GVM_HPET_RPC_CHANNELS must be in 0..16\n");
            return -EINVAL;
        }
    }
    if (total_nodes < 2 || total_nodes > 16) {
        return -EINVAL;
    }
    stride = 2 * total_nodes * total_nodes;
    if (base_port < 1 || (uint64_t)base_port + (lanes + 2) * stride > 65536) {
        return -EINVAL;
    }
    router_ctx = &default_ctx;
    ret = rdma_router_init_one(local_id, total_nodes, hosts, base_port);
    if (ret < 0) {
        router_ctx = NULL;
        return ret;
    }
    ret = hpet_snapshot_start(local_id, lanes);
    if (ret < 0) {
        router_ctx = NULL;
        return ret;
    }
    hpet_lanes = g_new0(RdmaRouterContext, lanes);
    for (unsigned i = 0; i < lanes; i++) {
        router_ctx = &hpet_lanes[i];
        router_ctx->stop_fd = -1;
        router_ctx->hpet_lane = true;
        ret = rdma_router_init_one(local_id, total_nodes, hosts,
                                   base_port + (i + 1) * stride);
        if (ret < 0) {
            router_ctx = NULL;
            return ret;
        }
    }
    hpet_lane_count = lanes;
    router_ctx = NULL;
    if (hpet_local_enabled) {
        router_ctx = &hpet_local_ctx;
        router_ctx->hpet_lane = true;
        ret = rdma_router_init_one(local_id, total_nodes, hosts,
                                   base_port + (lanes + 1) * stride);
        router_ctx = NULL;
        if (ret < 0) {
            return ret;
        }
        hpet_local_ctx_started = true;
        ret = hpet_local_start(local_id);
        if (ret < 0) {
            return ret;
        }
    }
    if (hpet_snapshot_enabled && local_id && !gvm_transport_tcp) {
        for (unsigned i = 0; i < lanes; i++) {
            HpetDescriptor desc;
            size_t size = 0;
            router_ctx = &hpet_lanes[i];
            ret = rdma_router_call(0, HPET_SNAPSHOT_MSG, NULL, 0,
                                   &desc, sizeof(desc), &size, 30000);
            if (ret < 0 || size != sizeof(desc) ||
                desc.size != sizeof(hpet_publication) || !desc.address ||
                desc.abi != GVM_TIME_MAGIC) {
                router_ctx = NULL;
                return -EPROTO;
            }
            router_ctx->request_conns[0]->hpet_remote_addr = desc.address;
            router_ctx->request_conns[0]->hpet_remote_key = desc.rkey;
        }
        router_ctx = NULL;
        fprintf(stderr, "GVM HPET: one-sided snapshot READ ready\n");
    }
    if (lanes) {
        fprintf(stderr, "GVM HPET: %lu independent %s channels, %s\n", lanes,
                gvm_transport_shm ? "SHM" : gvm_transport_tcp ? "TCP" : "RDMA",
                hpet_snapshot_enabled ? "published counter snapshots" :
                                        "direct master counter RPC");
    }
    return 0;
}

// ============ 创建连接 ============

// 修改函数签名，服务器端传入 cm_id
static int create_connection(const char *host, int port, struct rdma_cm_id *server_cm_id, rdma_conn_t **out_conn, bool event_receive)
{
    rdma_conn_t *conn = calloc(1, sizeof(rdma_conn_t));
    conn->tcp_fd = -1;
    pthread_mutex_init(&conn->send_lock, NULL);
    pthread_mutex_init(&conn->recv_lock, NULL);
    pthread_mutex_init(&conn->response_lock, NULL);
    conn->send_free_mask = 1;
    conn->next_seq = 1;
    conn->response_queue = NULL;
    
    if (server_cm_id) {
        // ========== 服务器端：使用传入的 cm_id ==========
        debugf("[RDMA] Creating server connection\n");
        conn->cm_id = server_cm_id;
        
        // 从 cm_id 的 verbs 创建资源
        conn->pd = ibv_alloc_pd(conn->cm_id->verbs);
        if (event_receive && g_ctx.recv_cq_events) {
            conn->cq_channel = ibv_create_comp_channel(conn->cm_id->verbs);
            if (conn->cq_channel) {
                int flags = fcntl(conn->cq_channel->fd, F_GETFL);
                if (flags < 0 ||
                    fcntl(conn->cq_channel->fd, F_SETFL,
                          flags | O_NONBLOCK) < 0) {
                    ibv_destroy_comp_channel(conn->cq_channel);
                    conn->cq_channel = NULL;
                }
            }
        }
        conn->cq = ibv_create_cq(conn->cm_id->verbs, 2 * g_ctx.buffer_count,
                                 conn->cq_channel ? conn : NULL,
                                 conn->cq_channel, 0);
        if (!conn->cq && conn->cq_channel) {
            ibv_destroy_comp_channel(conn->cq_channel);
            conn->cq_channel = NULL;
            conn->cq = ibv_create_cq(conn->cm_id->verbs, 2 * g_ctx.buffer_count,
                                     NULL, NULL, 0);
        }
        qatomic_set(&conn->cq_wait_enabled, conn->cq_channel != NULL);
        if (event_receive) {
            fprintf(stderr, "[RDMA] receive CQ mode: %s\n",
                    qatomic_read(&conn->cq_wait_enabled) ? "events" : "poll");
        }
        
    } else {
        // ========== 客户端：创建新的 cm_id 并连接 ==========
        debugf("[RDMA] Creating client connection to %s:%d\n", host, port);
        
        struct rdma_event_channel *cm_channel = rdma_create_event_channel();
        struct rdma_cm_id *cm_id;
        rdma_create_id(cm_channel, &cm_id, NULL, RDMA_PS_TCP);
        conn->cm_id = cm_id;
        
        // Resolve address
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = inet_addr(host);
        addr.sin_port = htons(port);
        
        debugf("[RDMA] Resolving address %s:%d\n", host, port);
        rdma_resolve_addr(cm_id, NULL, (struct sockaddr*)&addr, 2000);
        
        struct rdma_cm_event *event;
        rdma_get_cm_event(cm_channel, &event);
        if (event->event != RDMA_CM_EVENT_ADDR_RESOLVED) {
            fprintf(stderr, "[RDMA] Addr resolve failed: %d\n", event->event);
            rdma_ack_cm_event(event);
            return -1;
        }
        rdma_ack_cm_event(event);
        
        debugf("[RDMA] Resolving route\n");
        rdma_resolve_route(cm_id, 2000);
        rdma_get_cm_event(cm_channel, &event);
        if (event->event != RDMA_CM_EVENT_ROUTE_RESOLVED) {
            fprintf(stderr, "[RDMA] Route resolve failed: %d\n", event->event);
            rdma_ack_cm_event(event);
            return -1;
        }
        rdma_ack_cm_event(event);
        
        // Create PD, CQ
        debugf("[RDMA] Creating resources\n");
        conn->pd = ibv_alloc_pd(cm_id->verbs);
        conn->cq = ibv_create_cq(cm_id->verbs, 2 * g_ctx.buffer_count, NULL, NULL, 0);
    }
    
    // ========== 公共部分：分配 buffers ==========
    debugf("[RDMA] Allocating buffers\n");
    for (int i = 0; i < g_ctx.buffer_count; i++) {
        conn->send_bufs[i] = malloc(RDMA_BUFFER_SIZE);
        conn->send_mrs[i] = ibv_reg_mr(conn->pd, conn->send_bufs[i], RDMA_BUFFER_SIZE,
                                        IBV_ACCESS_LOCAL_WRITE);
        
        conn->recv_bufs[i] = malloc(RDMA_BUFFER_SIZE);
        conn->recv_mrs[i] = ibv_reg_mr(conn->pd, conn->recv_bufs[i], RDMA_BUFFER_SIZE,
                                        IBV_ACCESS_LOCAL_WRITE);
    }
    debugf("[RDMA] Buffers allocated\n");
    
    if (!server_cm_id) {
        // ========== 客户端：创建 QP 并连接 ==========
        struct ibv_qp_init_attr qp_attr;
        memset(&qp_attr, 0, sizeof(qp_attr));
        qp_attr.send_cq = conn->cq;
        qp_attr.recv_cq = conn->cq;
        qp_attr.qp_type = IBV_QPT_RC;
        qp_attr.cap.max_send_wr = 2 * g_ctx.buffer_count;
        qp_attr.cap.max_recv_wr = 2 * g_ctx.buffer_count;
        qp_attr.cap.max_send_sge = 1;
        qp_attr.cap.max_recv_sge = 1;
        
        rdma_create_qp(conn->cm_id, conn->pd, &qp_attr);
        conn->qp = conn->cm_id->qp;
        
        // Post recvs
        post_all_recvs(conn);
        
        // Connect
        debugf("[RDMA] Connecting to %s:%d\n", host, port);
        struct rdma_conn_param cm_params;
        memset(&cm_params, 0, sizeof(cm_params));
            cm_params.responder_resources = 1;
            cm_params.initiator_depth = 1;
        rdma_connect(conn->cm_id, &cm_params);
        
        struct rdma_cm_event *event;
        rdma_get_cm_event(conn->cm_id->channel, &event);
        if (event->event != RDMA_CM_EVENT_ESTABLISHED) {
            fprintf(stderr, "[RDMA] Connection not established: %d\n", event->event);
            rdma_ack_cm_event(event);
            return -1;
        }
        rdma_ack_cm_event(event);
        debugf("[RDMA] Connected successfully\n");
    }
    // 服务器端的 QP 创建和 accept 在外面做
    
    *out_conn = conn;
    return 0;
}


// ============ 发送/接收 ============

static int post_all_recvs(rdma_conn_t *conn)
{
    for (int i = 0; i < g_ctx.buffer_count; i++) {
        struct ibv_sge sge;
        sge.addr = (uint64_t)conn->recv_bufs[i];
        sge.length = RDMA_BUFFER_SIZE;
        sge.lkey = conn->recv_mrs[i]->lkey;
        
        struct ibv_recv_wr wr, *bad_wr;
        memset(&wr, 0, sizeof(wr));
        wr.wr_id = i;
        wr.sg_list = &sge;
        wr.num_sge = 1;
        
        if (ibv_post_recv(conn->qp, &wr, &bad_wr)) {
            fprintf(stderr, "[RDMA] post_recv failed\n");
            return -1;
        }
    }
    return 0;
}

/*
 * Spend at most budget nanoseconds spinning per wait, starting on its first
 * empty poll. Once exhausted, retain the original sleep policy for this wait.
 * Snapshotting the atomic policy avoids extending an active wait on QMP changes.
 */
typedef struct RdmaRpcWait {
    uint64_t start_ns;
    uint32_t budget_ns;
    bool started;
} RdmaRpcWait;

static RdmaRpcWait rdma_rpc_wait_init(void)
{
    return (RdmaRpcWait) {
        .budget_ns = qatomic_read(&g_ctx.rpc_spin_ns),
    };
}

static uint64_t rdma_monotonic_ns(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void rdma_rpc_wait_pause(RdmaRpcWait *wait)
{
    if (wait->budget_ns) {
        uint64_t now = rdma_monotonic_ns();

        if (!wait->started) {
            wait->start_ns = now;
            wait->started = true;
        }
        if (now - wait->start_ns < wait->budget_ns) {
            cpu_relax();
            return;
        }
        wait->budget_ns = 0;
    }
    usleep(1);
}

static uint64_t rdma_monotonic_ms(void);

static int rdma_send_msg(rdma_conn_t *conn, rdma_msg_header_t *hdr, const void *data)
{
    pthread_mutex_lock(&conn->send_lock);
    
    /* send_lock and synchronous completion make one send buffer enough.
     * A 32-bit bitmask cannot describe RDMA_BUFFER_COUNT (1024) entries. */
    int buf_idx = 0;
    if (hdr->data_len > MAX_MSG_DATA_SIZE || (hdr->data_len && !data)) {
        pthread_mutex_unlock(&conn->send_lock);
        return -EMSGSIZE;
    }

    if (conn->failed) {
        pthread_mutex_unlock(&conn->send_lock);
        return -ENOTCONN;
    }
    if (gvm_transport_tcp) {
        uint8_t frame[RDMA_BUFFER_SIZE];
        memcpy(frame, hdr, sizeof(*hdr));
        if (hdr->data_len) { memcpy(frame + sizeof(*hdr), data, hdr->data_len); }
        int ret = gvm_tcp_send_frame(conn->tcp_fd, frame,
                                     sizeof(*hdr) + hdr->data_len, 30000);
        if (ret < 0) { conn->failed = true; }
        pthread_mutex_unlock(&conn->send_lock);
        return ret < 0 ? ret : (int)(sizeof(*hdr) + hdr->data_len);
    }
    // Copy message
    void *buf = conn->send_bufs[buf_idx];
    memcpy(buf, hdr, sizeof(*hdr));
    if (data && hdr->data_len > 0) {
        memcpy(buf + sizeof(*hdr), data, hdr->data_len);
    }
    
    // Post send
    struct ibv_sge sge;
    sge.addr = (uint64_t)buf;
    sge.length = sizeof(*hdr) + hdr->data_len;
    sge.lkey = conn->send_mrs[buf_idx]->lkey;
    
    struct ibv_send_wr wr, *bad_wr;
    memset(&wr, 0, sizeof(wr));
    wr.wr_id = buf_idx;
    wr.sg_list = &sge;
    wr.num_sge = 1;
    wr.opcode = IBV_WR_SEND;
    wr.send_flags = IBV_SEND_SIGNALED;
    
    if (ibv_post_send(conn->qp, &wr, &bad_wr)) {
        conn->failed = true;
        conn->send_free_mask |= (1 << buf_idx);
        pthread_mutex_unlock(&conn->send_lock);
        fprintf(stderr, "[RDMA] post_send failed\n");
        return -1;
    }
    
    // Wait for completion
    struct ibv_wc wc;
    if (rdma_wait_completion(conn, &wc) < 0 || wc.wr_id != buf_idx) {
        conn->failed = true;
        pthread_mutex_unlock(&conn->send_lock);
        return -1;
    }
    
    conn->send_free_mask |= (1 << buf_idx);
    pthread_mutex_unlock(&conn->send_lock);
    
    return sge.length;
}

static int rdma_wait_completion(rdma_conn_t *conn, struct ibv_wc *wc)
{
    RdmaRpcWait wait = rdma_rpc_wait_init();
    uint64_t deadline = rdma_monotonic_ms() + 5000;
    while (rdma_monotonic_ms() < deadline) {
        int n = ibv_poll_cq(conn->cq, 1, wc);
        if (n < 0) {
            fprintf(stderr, "[RDMA] poll_cq failed\n");
            return -1;
        }
        if (n == 1) {
            if (wc->status != IBV_WC_SUCCESS) {
                fprintf(stderr, "[RDMA] WC error: %s\n", ibv_wc_status_str(wc->status));
                return -1;
            }
            return 0;
        }
        rdma_rpc_wait_pause(&wait);
    }
    return -ETIMEDOUT;
}

// ============ 接收线程 ============

/*
 * Keep normal requests FIFO per peer, but never block control reception on
 * a model callback, BQL acquisition, or a nested RPC in that callback.
 */
static void *request_worker_func(void *arg)
{
    RouterThreadArg *thread_arg = arg;
    int peer = thread_arg->peer;
    router_ctx = thread_arg->ctx;
    router_worker_t *worker = &g_ctx.workers[peer];

    g_free(arg);
    pthread_setname_np(pthread_self(), gvm_transport_shm ? "gvm-shm-req" : gvm_transport_tcp ? "gvm-tcp-req" : "gvm-rdma-req");
    rcu_register_thread();
    for (;;) {
        router_work_t *work;
        pthread_mutex_lock(&worker->lock);
        while (qatomic_read(&g_ctx.running) && !worker->head) {
            pthread_cond_wait(&worker->ready, &worker->lock);
        }
        if (!qatomic_read(&g_ctx.running)) {
            pthread_mutex_unlock(&worker->lock);
            break;
        }
        work = worker->head;
        worker->head = work->next;
        worker->queued--;
        if (!worker->head) {
            worker->tail = NULL;
        }
        pthread_mutex_unlock(&worker->lock);
        if (g_msg_handler) {
            g_msg_handler(peer, &work->hdr, work->data);
        }
        free(work->data);
        free(work);
    }
    rcu_unregister_thread();
    return NULL;
}


/*
 * One consumer owns each request receive CQ. Arm before draining, then wait
 * for its event channel; an extra event without a CQE is valid. The stop fd
 * remains readable for every receiver until all threads have joined.
 */
static int rdma_recv_completion(rdma_conn_t *conn, struct ibv_wc *wc)
{
    if (gvm_transport_tcp) {
        struct pollfd p = { .fd = conn->tcp_fd, .events = POLLIN };
        int ret = gvm_transport_shm ? gvm_shm_wait(conn->tcp_fd, 100) :
                  poll(&p, 1, 100);
        if (!qatomic_read(&g_ctx.running) || !ret ||
            (!gvm_transport_shm && ret < 0 && errno == EINTR)) {
            return 0;
        }
        if (ret < 0) {
            return gvm_transport_shm ? ret : -errno;
        }
        return tcp_router_recv(conn, wc, 30000);
    }
    while (qatomic_read(&g_ctx.running)) {
        int n;
        bool wait_events = qatomic_read(&g_ctx.recv_cq_event_wait) &&
                           qatomic_read(&conn->cq_wait_enabled);

        if (wait_events && !conn->cq_armed) {
            if (ibv_req_notify_cq(conn->cq, 0)) {
                fprintf(stderr, "[RDMA] CQ notify failed; using polling\n");
                qatomic_set(&conn->cq_wait_enabled, false);
            } else {
                conn->cq_armed = true;
            }
        }
        n = ibv_poll_cq(conn->cq, 1, wc);
        if (n) {
            return n;
        }
        if (!wait_events || !qatomic_read(&conn->cq_wait_enabled)) {
            usleep(10);
            return 0;
        }

        struct pollfd fds[2] = {
            { .fd = conn->cq_channel->fd, .events = POLLIN },
            { .fd = g_ctx.stop_fd, .events = POLLIN },
        };
        int ret = poll(fds, 2, 100);

        if (ret < 0 && errno == EINTR) {
            continue;
        }
        if (ret < 0 || (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL))) {
            fprintf(stderr, "[RDMA] CQ event wait failed; using polling\n");
            qatomic_set(&conn->cq_wait_enabled, false);
            continue;
        }
        if (!qatomic_read(&g_ctx.running) || (fds[1].revents & POLLIN)) {
            return 0;
        }
        if (fds[0].revents & POLLIN) {
            struct ibv_cq *cq;
            void *context;

            if (ibv_get_cq_event(conn->cq_channel, &cq, &context)) {
                if (errno != EAGAIN && errno != EINTR) {
                    fprintf(stderr, "[RDMA] CQ event read failed; using polling\n");
                    qatomic_set(&conn->cq_wait_enabled, false);
                }
                continue;
            }
            ibv_ack_cq_events(cq, 1);
            if (cq != conn->cq) {
                fprintf(stderr, "[RDMA] unexpected CQ event; using polling\n");
                qatomic_set(&conn->cq_wait_enabled, false);
                continue;
            }
            conn->cq_armed = false;
        }
    }
    return 0;
}

static void* recv_thread_func(void *arg)
{
    RouterThreadArg *thread_arg = arg;
    int peer_id = thread_arg->peer;
    router_ctx = thread_arg->ctx;
    g_free(arg);
    pthread_setname_np(pthread_self(), g_ctx.hpet_lane ? "gvm-hpet-rx" :
                      (gvm_transport_shm ? "gvm-shm-rx" : gvm_transport_tcp ? "gvm-tcp-rx" : "gvm-rdma-rx"));
    if (g_ctx.hpet_lane) {
        rcu_register_thread();
    }
    
    rdma_conn_t *conn = g_ctx.recv_conns[peer_id];
    debugf("[RDMA Router] Recv thread started for peer %d\n", peer_id);
    
    while (qatomic_read(&g_ctx.running)) {
        struct ibv_wc wc;
        int n = rdma_recv_completion(conn, &wc);
        
        if (n < 0) {
            if (gvm_transport_tcp && qatomic_read(&g_ctx.running) &&
                !qatomic_read(&gvm_transport_stopping)) {
                fprintf(stderr, "GVM %s router connection failed; stopping VM\n",
                        gvm_transport_method());
                _exit(EXIT_FAILURE);
            }
            if (qatomic_read(&g_ctx.running) &&
                !qatomic_read(&gvm_transport_stopping)) {
                fprintf(stderr, "GVM %s receive failed: %d\n",
                        gvm_transport_method(), n);
            }
            break;
        }
        
        if (n == 0) {
            continue;
        }
        
        if (wc.status != IBV_WC_SUCCESS) {
            fprintf(stderr, "[RDMA] WC error: %s\n", ibv_wc_status_str(wc.status));
            continue;
        }
        
        if (wc.opcode == IBV_WC_RECV) {
            int buf_idx = wc.wr_id;
            if (wc.wr_id >= g_ctx.buffer_count) {
                fprintf(stderr, "[RDMA] Invalid receive buffer index\n");
                break;
            }
            void *buf = conn->recv_bufs[buf_idx];
            
            rdma_msg_header_t *hdr = (rdma_msg_header_t*)buf;
            if (wc.byte_len < sizeof(*hdr) || hdr->data_len > MAX_MSG_DATA_SIZE ||
                hdr->data_len > wc.byte_len - sizeof(*hdr)) {
                fprintf(stderr, "[RDMA] Malformed request\n");
                qatomic_set(&g_ctx.running, false);
                break;
            }
            void *data = buf + sizeof(*hdr);
            
            debugf("[RDMA Router] Received request from peer %d: type=%d, len=%d, seq=%lu\n",
                   peer_id, hdr->msg_type, hdr->data_len, hdr->sequence);
            
            // 🔑 关键修改：先复制消息到临时缓冲区
            rdma_msg_header_t hdr_copy = *hdr;
            void *data_copy = NULL;
            if (hdr->data_len > 0) {
                data_copy = malloc(hdr->data_len);
                memcpy(data_copy, data, hdr->data_len);
            }
            
            if (!gvm_transport_tcp) {
            // 🔑 立即 re-post recv（在处理消息之前！）
            struct ibv_sge sge;
            sge.addr = (uint64_t)buf;
            sge.length = RDMA_BUFFER_SIZE;
            sge.lkey = conn->recv_mrs[buf_idx]->lkey;
            
            struct ibv_recv_wr wr, *bad_wr;
            memset(&wr, 0, sizeof(wr));
            wr.wr_id = buf_idx;
            wr.sg_list = &sge;
            wr.num_sge = 1;
            
            if (ibv_post_recv(conn->qp, &wr, &bad_wr) != 0) {
                fprintf(stderr, "[RDMA] Failed to re-post recv\n");
            }
            
            }
            // 🔑 现在可以慢慢处理消息了（使用副本）
            debugf("[RDMA Router] Handling message from peer %d\n", peer_id);
            if (g_ctx.hpet_lane) {
                /*
                 * Counter reads cannot initiate nested RPCs. This dedicated
                 * receiver may enter the device model without blocking the
                 * control receiver or taking another worker wakeup.
                 */
                if (!hpet_local_message(peer_id, &hdr_copy, data_copy) &&
                    !hpet_snapshot_descriptor(peer_id, &hdr_copy)) {
                    g_msg_handler(peer_id, &hdr_copy, data_copy);
                }
                free(data_copy);
            } else if (g_control_handler &&
                g_control_handler(peer_id, &hdr_copy, data_copy)) {
                free(data_copy);
            } else {
                router_worker_t *worker = &g_ctx.workers[peer_id];
                router_work_t *work = calloc(1, sizeof(*work));
                if (!work) {
                    fprintf(stderr, "[RDMA] request queue allocation failed\n");
                    abort();
                }
                work->hdr = hdr_copy;
                work->data = data_copy;
                pthread_mutex_lock(&worker->lock);
                if (worker->queued == RDMA_BUFFER_COUNT) {
                    fprintf(stderr, "[RDMA] request queue exhausted\n");
                    abort();
                }
                worker->queued++;
                if (worker->tail) {
                    worker->tail->next = work;
                } else {
                    worker->head = work;
                }
                worker->tail = work;
                pthread_cond_signal(&worker->ready);
                pthread_mutex_unlock(&worker->lock);
            }
        }
    }
    
    if (g_ctx.hpet_lane) {
        rcu_unregister_thread();
    }
    return NULL;
}


// ============ API 实现 ============


static uint64_t rdma_monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int rdma_repost_response(rdma_conn_t *conn, unsigned index)
{
    if (gvm_transport_tcp) { return 0; }
    struct ibv_sge sge = {
        .addr = (uint64_t)conn->recv_bufs[index],
        .length = RDMA_BUFFER_SIZE,
        .lkey = conn->recv_mrs[index]->lkey,
    };
    struct ibv_recv_wr wr = {
        .wr_id = index, .sg_list = &sge, .num_sge = 1,
    }, *bad;
    return ibv_post_recv(conn->qp, &wr, &bad) ? -EIO : 0;
}

int rdma_router_call(int target_id, uint16_t msg_type,
                      const void *req_data, size_t req_len,
                      void *resp_data, size_t resp_capacity, size_t *resp_len,
                      unsigned timeout_ms)
{
    rdma_conn_t *req, *resp;
    rdma_msg_header_t hdr;
    uint64_t deadline;
    RdmaRpcWait wait;
    int result = -EIO;

    if (target_id < 0 || target_id >= g_ctx.total_nodes ||
        req_len > MAX_MSG_DATA_SIZE || (req_len && !req_data)) {
        return -EINVAL;
    }
    req = g_ctx.request_conns[target_id];
    resp = g_ctx.response_for_req_conns[target_id];
    if (!req || (resp_data && !resp)) {
        return -ENOTCONN;
    }
    /* Every response CQ has one consumer, including legacy callers. */
    pthread_mutex_lock(&req->response_lock);
    hdr = (rdma_msg_header_t) {
        .msg_type = msg_type, .flags = resp_data ? 0 : 1,
        .data_len = req_len,
        .sequence = __sync_fetch_and_add(&req->next_seq, 1),
    };
    deadline = rdma_monotonic_ms() + timeout_ms;
    if (rdma_send_msg(req, &hdr, req_data) < 0) {
        goto out;
    }
    if (!resp_data) {
        result = 0;
        goto out;
    }
    wait = rdma_rpc_wait_init();
    while (rdma_monotonic_ms() < deadline) {
        struct ibv_wc wc;
        int n = gvm_transport_tcp ?
            tcp_router_recv(resp, &wc, MIN(timeout_ms, deadline - rdma_monotonic_ms() + 1)) :
            ibv_poll_cq(resp->cq, 1, &wc);
        if (n < 0) {
            goto out;
        }
        if (!n) {
            rdma_rpc_wait_pause(&wait);
            continue;
        }
        if (wc.status != IBV_WC_SUCCESS || wc.opcode != IBV_WC_RECV ||
            wc.wr_id >= g_ctx.buffer_count || wc.byte_len < sizeof(hdr)) {
            result = -EPROTO;
            goto out;
        }
        rdma_msg_header_t *reply = resp->recv_bufs[wc.wr_id];
        if (reply->data_len > MAX_MSG_DATA_SIZE ||
            reply->data_len > wc.byte_len - sizeof(*reply)) {
            rdma_repost_response(resp, wc.wr_id);
            result = -EPROTO;
            goto out;
        }
        if (reply->sequence != hdr.sequence) {
            /* A response to a timed-out operation has no live waiter. */
            rdma_repost_response(resp, wc.wr_id);
            continue;
        }
        if (reply->msg_type != msg_type || reply->data_len > resp_capacity) {
            rdma_repost_response(resp, wc.wr_id);
            result = -EMSGSIZE;
            goto out;
        }
        memcpy(resp_data, (uint8_t *)reply + sizeof(*reply), reply->data_len);
        if (resp_len) {
            *resp_len = reply->data_len;
        }
        result = rdma_repost_response(resp, wc.wr_id);
        goto out;
    }
    result = -ETIMEDOUT;
out:
    pthread_mutex_unlock(&req->response_lock);
    if (gvm_transport_tcp && result < 0 && qatomic_read(&g_ctx.running) &&
        !qatomic_read(&gvm_transport_stopping)) {
        fprintf(stderr, "GVM TCP RPC failed (%d); stopping before further I/O\n", result);
        _exit(EXIT_FAILURE);
    }
    return result;
}


bool rdma_router_get_hpet_snapshot_reads(void)
{
    return qatomic_read(&hpet_snapshot_reads);
}

int rdma_router_set_hpet_snapshot_reads(bool enabled)
{
    /* Switch only the reader transport. The clock source stays identical. */
    if (!hpet_snapshot_enabled || default_ctx.local_id == 0) {
        return -ENOTSUP;
    }
    qatomic_set(&hpet_snapshot_reads, enabled);
    return 0;
}

static int hpet_rdma_read(rdma_conn_t *conn, uint64_t offset, size_t len)
{
    struct ibv_sge sge = {
        .addr = (uintptr_t)conn->send_bufs[0], .length = len,
        .lkey = conn->send_mrs[0]->lkey,
    };
    struct ibv_send_wr wr = {
        .wr_id = 0, .sg_list = &sge, .num_sge = 1,
        .opcode = IBV_WR_RDMA_READ, .send_flags = IBV_SEND_SIGNALED,
        .wr.rdma = {
            .remote_addr = conn->hpet_remote_addr + offset,
            .rkey = conn->hpet_remote_key,
        },
    }, *bad;
    struct ibv_wc wc;
    if (ibv_post_send(conn->qp, &wr, &bad) ||
        rdma_wait_completion(conn, &wc) < 0 ||
        wc.status != IBV_WC_SUCCESS || wc.opcode != IBV_WC_RDMA_READ) {
        conn->failed = true;
        return -EIO;
    }
    return 0;
}

static int hpet_snapshot_read(uint64_t addr, void *reply, size_t capacity, size_t *reply_len)
{
    rdma_conn_t *conn = g_ctx.request_conns[0];
    uint64_t deadline = rdma_monotonic_ms() + 5000;
    int ret = -ETIMEDOUT;

    /* One consumer per lane owns its QP, CQ and registered scratch buffer. */
    pthread_mutex_lock(&conn->response_lock);
    if (conn->failed) {
        ret = -EIO;
        goto out;
    }
    if (!conn->hpet_remote_addr) {
        ret = -ENOTCONN;
        goto out;
    }
    pthread_mutex_lock(&conn->send_lock);
    while (rdma_monotonic_ms() < deadline) {
        uint64_t seq, verify, offset;
        HpetSlot slot;
        ret = hpet_rdma_read(conn, 0, sizeof(seq));
        if (ret) {
            break;
        }
        memcpy(&seq, conn->send_bufs[0], sizeof(seq));
        if (!seq) {
            ret = -ETIMEDOUT;
            continue;
        }
        if (seq != conn->hpet_last_sequence) {
            conn->hpet_last_sequence = seq;
            conn->hpet_last_progress_ms = rdma_monotonic_ms();
        } else if (rdma_monotonic_ms() -
                   conn->hpet_last_progress_ms > 1000) {
            ret = -ETIMEDOUT;
            break;
        }
        offset = offsetof(HpetPublication, slots) +
                 (seq % HPET_SNAPSHOT_SLOTS) * sizeof(HpetSlot);
        ret = hpet_rdma_read(conn, offset, sizeof(slot));
        if (ret) {
            break;
        }
        memcpy(&slot, conn->send_bufs[0], sizeof(slot));
        ret = hpet_rdma_read(conn, offset, sizeof(verify));
        if (ret) {
            break;
        }
        memcpy(&verify, conn->send_bufs[0], sizeof(verify));
        if (slot.sequence != seq || verify != seq) {
            ret = -ETIMEDOUT;
            continue;
        }
        uint64_t value = hpet_time_value(&slot, addr);
        memcpy(reply, &value, capacity);
        *reply_len = capacity;
        ret = 0;
        break;
    }
    pthread_mutex_unlock(&conn->send_lock);
out:
    pthread_mutex_unlock(&conn->response_lock);
    return ret;
}

int rdma_router_hpet_call(unsigned cpu, uint16_t msg_type,
                          const void *data, size_t len, void *reply,
                          size_t capacity, size_t *reply_len)
{
    RdmaRouterContext *saved = router_ctx;
    int ret;

    if (!hpet_lane_count) {
        return -ENOTSUP;
    }
    router_ctx = &hpet_lanes[cpu % hpet_lane_count];
    if (qatomic_read(&hpet_snapshot_reads) && !gvm_transport_tcp) {
        rdma_conn_t *conn = g_ctx.request_conns[0];

        /* Initialization precedes any vCPU use: see router_init(). */
        if (capacity != 4 && capacity != 8) {
            ret = -EINVAL;
        } else if (!conn->hpet_remote_addr) {
            ret = -ENOTCONN;
        } else {
            uint64_t addr;
            if (len < sizeof(int32_t) + sizeof(addr)) {
                ret = -EINVAL;
            } else {
                memcpy(&addr, (const char *)data + sizeof(int32_t), sizeof(addr));
                ret = gvm_hpet_snapshot_addr(addr) ?
                    hpet_snapshot_read(addr, reply, capacity, reply_len) : -EINVAL;
            }
        }
    } else {
        ret = rdma_router_call(0, msg_type, data, len, reply, capacity,
                               reply_len, 30000);
    }
    router_ctx = saved;
    return ret;
}

int rdma_router_send_request(int target_id, uint16_t msg_type,
                              const void *req_data, size_t req_len,
                              void *resp_data, size_t *resp_len)
{
    return rdma_router_call(target_id, msg_type, req_data, req_len,
                            resp_data, MAX_MSG_DATA_SIZE, resp_len, 30000);
}

int rdma_router_notify(int target_id, uint16_t type, const void *data,
                       size_t len)
{
    rdma_conn_t *conn;
    rdma_msg_header_t hdr;

    if (target_id < 0 || target_id >= g_ctx.total_nodes ||
        len > MAX_MSG_DATA_SIZE || (len && !data)) {
        return -EINVAL;
    }
    conn = g_ctx.request_conns[target_id];
    if (!conn) {
        return -ENOTCONN;
    }
    hdr = (rdma_msg_header_t) {
        .msg_type = type, .flags = 1, .data_len = len,
        .sequence = __sync_fetch_and_add(&conn->next_seq, 1),
    };
    return rdma_send_msg(conn, &hdr, data) < 0 ? -EIO : 0;
}

int rdma_router_send_response(int peer_id, uint16_t msg_type, uint64_t sequence,
                               const void *data, size_t len)
{
    rdma_conn_t *conn = g_ctx.reply_for_recv_conns[peer_id];  // 专用回复通道
    if (!conn) return -1;
    
    rdma_msg_header_t hdr;
    hdr.msg_type = msg_type;
    hdr.flags = 1;
    hdr.data_len = len;
    hdr.sequence = sequence;
    
    return rdma_send_msg(conn, &hdr, data);
}

static void rdma_router_cleanup_one(void)
{
    qatomic_set(&g_ctx.running, false);
    if (gvm_transport_tcp) {
        for (int i = 0; i < g_ctx.total_nodes; i++) {
            rdma_conn_t *all[] = { g_ctx.request_conns[i],
                g_ctx.response_for_req_conns[i], g_ctx.recv_conns[i],
                g_ctx.reply_for_recv_conns[i] };
            for (unsigned j = 0; j < G_N_ELEMENTS(all); j++) {
                if (all[j]) { gvm_transport_shutdown(all[j]->tcp_fd); }
            }
        }
    }
    if (g_ctx.stop_fd >= 0) {
        uint64_t wake = 1;
        ssize_t ret = write(g_ctx.stop_fd, &wake, sizeof(wake));

        if (ret < 0 && errno != EAGAIN) {
            fprintf(stderr, "[RDMA] receiver stop wake failed: %s\n",
                    strerror(errno));
        }
    }
    
    for (int i = 0; i < g_ctx.total_nodes; i++) {
        if (i != g_ctx.local_id) {
            if (g_ctx.hpet_lane) {
                pthread_join(g_ctx.recv_threads[i], NULL);
                continue;
            }
            router_worker_t *worker = &g_ctx.workers[i];
            pthread_mutex_lock(&worker->lock);
            pthread_cond_broadcast(&worker->ready);
            pthread_mutex_unlock(&worker->lock);
            pthread_join(g_ctx.recv_threads[i], NULL);
            pthread_join(worker->thread, NULL);
            while (worker->head) {
                router_work_t *work = worker->head;
                worker->head = work->next;
                free(work->data);
                free(work);
            }
            pthread_cond_destroy(&worker->ready);
            pthread_mutex_destroy(&worker->lock);
        }
    }
    
    /*
     * Release only event-mode receive CQ resources after all consumers exit.
     * Stop the QP first so no further completion events can be generated.
     * Other legacy connection resources keep their existing lifetime.
     */
    for (int i = 0; i < g_ctx.total_nodes; i++) {
        rdma_conn_t *conn = g_ctx.recv_conns[i];

        if (!conn || !conn->cq_channel) {
            continue;
        }
        rdma_destroy_qp(conn->cm_id);
        conn->qp = NULL;
        struct ibv_cq *cq;
        void *context;
        for (;;) {
            if (ibv_get_cq_event(conn->cq_channel, &cq, &context) == 0) {
                ibv_ack_cq_events(cq, 1);
            } else if (errno != EINTR) {
                break;
            }
        }
        if (ibv_destroy_cq(conn->cq)) {
            fprintf(stderr, "[RDMA] receive CQ destroy failed\n");
            continue;
        }
        conn->cq = NULL;
        ibv_destroy_comp_channel(conn->cq_channel);
        conn->cq_channel = NULL;
    }
    if (g_ctx.stop_fd >= 0) {
        close(g_ctx.stop_fd);
        g_ctx.stop_fd = -1;
    }
    // TODO: cleanup connections, buffers, etc.
}

void rdma_router_cleanup(void)
{
    hpet_pv_stop();
    if (hpet_local_vm_handler) {
        qemu_del_vm_change_state_handler(hpet_local_vm_handler);
        hpet_local_vm_handler = NULL;
    }
    if (hpet_local_sync_started) {
        qatomic_set(&hpet_local_sync_running, false);
        pthread_join(hpet_local_sync_thread, NULL);
        hpet_local_sync_started = false;
    }
    if (hpet_local_ctx_started) {
        router_ctx = &hpet_local_ctx;
        rdma_router_cleanup_one();
        router_ctx = NULL;
        hpet_local_ctx_started = false;
    }
    if (hpet_publish_started) {
        qatomic_set(&hpet_publish_running, false);
        pthread_join(hpet_publish_thread, NULL);
        hpet_publish_started = false;
        fprintf(stderr, "GVM HPET: published %"PRIu64
                " snapshots, max publication gap %"PRIu64" ns\n",
                hpet_publish_updates, hpet_publish_max_gap);
    }
    for (unsigned i = 0; i < hpet_lane_count; i++) {
        router_ctx = &hpet_lanes[i];
        rdma_router_cleanup_one();
    }
    hpet_lane_count = 0;
    router_ctx = &default_ctx;
    rdma_router_cleanup_one();
    router_ctx = NULL;
}

// 设置消息处理回调
void rdma_router_set_handler(msg_handler_t handler)
{
    g_msg_handler = handler;
}
void rdma_router_set_control_handler(msg_handler_t handler)
{
    g_control_handler = handler;
}
