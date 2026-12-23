/* Local HPET interpolation. Included only by rdma-gvm.c.
 * Host-private state: never guest RAM/DSM. SYNC and CHECK use a dedicated
 * connection; counter reads do not acquire its locks or send messages.
 */
static int hpet_pv_start(void);
static void hpet_pv_invalidate(void);
static void hpet_pv_stop(void);
static void hpet_data_prepare(void);
static void hpet_data_commit(void);
#define HPET_LOCAL_HELLO 0x7ff1
#define HPET_LOCAL_SYNC 0x7ff2
#define HPET_LOCAL_CONTROL 0x7ff3
#define HPET_LOCAL_TIME_DATA 0x7ff4
typedef struct HpetLocalControl {
    uint64_t generation, host_ns, counter_ns, running, prepare;
} HpetLocalControl;
typedef struct HpetLocalReply {
    int64_t status;
    uint64_t t2, t3, h2, h3;
    HpetLocalControl control;
} HpetLocalReply;
typedef struct HpetLocalModel {
    uint64_t sequence, raw_ns, master_ns, rate;
    uint64_t clock_valid, control_valid;
    HpetLocalControl control;
} HpetLocalModel;
static HpetLocalModel hpet_local_model QEMU_ALIGNED(64);
static pthread_mutex_t hpet_local_lock = PTHREAD_MUTEX_INITIALIZER;
static RdmaRouterContext hpet_local_ctx = { .stop_fd = -1 };
static bool hpet_local_enabled, hpet_local_ready;
/* Bit i set: node i (i >= 1) completed HELLO with the master. */
static uint64_t hpet_local_peers;
static bool hpet_local_ctx_started;
static bool hpet_local_vm_running, hpet_local_sync_running, hpet_local_sync_started;
static uint64_t hpet_local_ref_sequence = 2;
static uint64_t hpet_local_period_ns, hpet_local_calibrations, hpet_local_best_rtt;
static uint64_t hpet_local_last_sync_raw, hpet_local_frequency = 1ULL << 32;
static int64_t hpet_local_last_offset, hpet_local_last_phase;
static uint64_t hpet_local_startup_span_ns, hpet_local_startup_residual_ns;
static int64_t hpet_local_startup_ppb;
static pthread_t hpet_local_sync_thread;
static VMChangeStateEntry *hpet_local_vm_handler;
static struct { uint64_t count; char pad[56]; } hpet_local_read_counts[1025];

static uint64_t hpet_local_raw_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

/* Writer is the master device/control path under hpet_publish_lock.
 * QEMU_CLOCK_VIRTUAL uses the VM's seqlocked clock, including pause/resume.
 * Its running rate is the host QEMU_CLOCK_REALTIME (CLOCK_MONOTONIC) rate.
 */
static void hpet_local_reference(HpetLocalControl *v)
{
    for (;;) {
        uint64_t seq = qatomic_load_acquire(&hpet_local_ref_sequence);
        uint64_t before, after, ns, offset, counter, generation;
        bool enabled, running;
        if (seq & 1) {
            cpu_relax();
            continue;
        }
        enabled = qatomic_read(&hpet_shadow_enabled);
        offset = qatomic_read(&hpet_shadow_offset);
        counter = qatomic_read(&hpet_shadow_counter);
        generation = qatomic_read(&hpet_generation);
        running = qatomic_read(&hpet_local_vm_running);
        before = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        ns = enabled ? qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + offset :
                       counter * HPET_CLK_PERIOD;
        after = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
        smp_rmb();
        if (qatomic_read(&hpet_local_ref_sequence) == seq) {
            *v = (HpetLocalControl) {
                .generation = generation, .host_ns = before + (after-before)/2,
                .counter_ns = ns, .running = enabled && running,
            };
            return;
        }
    }
}

static void hpet_local_model_copy(HpetLocalModel *v)
{
    for (;;) {
        uint64_t seq = qatomic_load_acquire(&hpet_local_model.sequence);
        if (seq & 1) {
            cpu_relax();
            continue;
        }
#define HCOPY(f) v->f = qatomic_read(&hpet_local_model.f)
        HCOPY(raw_ns); HCOPY(master_ns); HCOPY(rate);
        HCOPY(clock_valid); HCOPY(control_valid);
        HCOPY(control.generation); HCOPY(control.host_ns);
        HCOPY(control.counter_ns); HCOPY(control.running); HCOPY(control.prepare);
#undef HCOPY
        smp_rmb();
        if (qatomic_read(&hpet_local_model.sequence) == seq) {
            v->sequence = seq;
            return;
        }
    }
}

static void hpet_local_model_store(const HpetLocalModel *v)
{
    uint64_t seq = qatomic_read(&hpet_local_model.sequence);
    qatomic_set(&hpet_local_model.sequence, seq + 1);
    smp_wmb();
#define HSTORE(f) qatomic_set(&hpet_local_model.f, v->f)
    HSTORE(raw_ns); HSTORE(master_ns); HSTORE(rate);
    HSTORE(clock_valid); HSTORE(control_valid);
    HSTORE(control.generation); HSTORE(control.host_ns);
    HSTORE(control.counter_ns); HSTORE(control.running); HSTORE(control.prepare);
#undef HSTORE
    smp_wmb();
    qatomic_store_release(&hpet_local_model.sequence, seq + 2);
}
static uint64_t hpet_local_muldiv(uint64_t a, uint64_t b, uint64_t c)
{
    return (unsigned __int128)a * b / c;
}
/* Mirror of the last PV HPET publication. The guest falls back to the MMIO
 * counter when a PV read fails; answering that read from the same slewed
 * function as the PV page (not the unslewed reference) keeps the guest's
 * counter monotonic across the fallback. Writers are the PV publisher. */
static pthread_mutex_t hpet_pv_snap_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t hpet_pv_snap_seq;
static struct kvm_gvm_pvtime hpet_pv_snap;
static void hpet_pv_snap_set(const struct kvm_gvm_pvtime *p)
{
    pthread_mutex_lock(&hpet_pv_snap_lock);
    qatomic_set(&hpet_pv_snap_seq, hpet_pv_snap_seq + 1);
    smp_wmb();
    if (p) {
        hpet_pv_snap = *p;
    } else {
        hpet_pv_snap.valid = 0;
    }
    smp_wmb();
    qatomic_store_release(&hpet_pv_snap_seq, hpet_pv_snap_seq + 1);
    pthread_mutex_unlock(&hpet_pv_snap_lock);
}
static bool hpet_pv_snap_counter(uint64_t generation, uint64_t *counter)
{
    for (;;) {
        uint64_t seq = qatomic_load_acquire(&hpet_pv_snap_seq);
        struct kvm_gvm_pvtime p;
        uint32_t lo, hi;
        uint64_t tsc;
        if (seq & 1) {
            cpu_relax();
            continue;
        }
        p = hpet_pv_snap;
        asm volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
        tsc = ((uint64_t)hi << 32) | lo;
        smp_rmb();
        if (qatomic_read(&hpet_pv_snap_seq) != seq) {
            continue;
        }
        if (!p.valid || p.generation != generation || !p.period_ns) {
            return false;
        }
        /* Same formula as the guest PV reader (host TSC = guest TSC - offset). */
        *counter = (p.ns_base + hpet_local_muldiv(tsc > p.tsc_base ? tsc - p.tsc_base : 0,
                                                  p.mult, 1ULL << 32)) / p.period_ns;
        return true;
    }
}
static uint64_t hpet_local_master_at(const HpetLocalModel *v, uint64_t raw)
{
    if (raw >= v->raw_ns) {
        return v->master_ns + hpet_local_muldiv(raw-v->raw_ns, v->rate, 1ULL<<32);
    }
    return v->master_ns - hpet_local_muldiv(v->raw_ns-raw, v->rate, 1ULL<<32);
}
static uint64_t hpet_local_counter_at(const HpetLocalModel *v, uint64_t raw)
{
    int64_t delta = hpet_local_master_at(v, raw) - v->control.host_ns;
    int64_t ns = v->control.counter_ns;
    if (v->control.running) {
        ns += delta;
    }
    return ns > 0 ? ns : 0;
}

static bool __attribute__((noinline)) gvm_hpet_local_counter_read(uint64_t *counter);
/* Host-local copy of the committed time-page data. The guest falls back to the
 * MMIO time registers when a time-page read fails during a publication; answer
 * them here from the same committed tuple and the live (PV-mirrored) counter,
 * i.e. the value the page itself yields, instead of a value frozen at the last
 * snapshot publication or a forwarded read from the master. */
static pthread_mutex_t hpet_tcache_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t hpet_tcache_seq;
static bool hpet_tcache_valid;
static struct kvm_gvm_time_data hpet_tcache;
static void hpet_tcache_set(const struct kvm_gvm_time_data *p)
{
    pthread_mutex_lock(&hpet_tcache_lock);
    qatomic_set(&hpet_tcache_seq, hpet_tcache_seq + 1);
    smp_wmb();
    hpet_tcache = *p;
    hpet_tcache_valid = true;
    smp_wmb();
    qatomic_store_release(&hpet_tcache_seq, hpet_tcache_seq + 1);
    pthread_mutex_unlock(&hpet_tcache_lock);
}
/* Same arithmetic as the guest's time-page reader (hpet_time_page_mono). */
static bool hpet_tcache_mono(const struct kvm_gvm_time_data *v, uint64_t counter,
                             uint64_t *ns)
{
    const uint64_t *p = (const uint64_t *)v->timekeeper;
    unsigned shift = p[3] >> 32;
    uint32_t mult = p[3];
    uint64_t delta;
    __int128 total;

    if (!(v->flags & 4) || shift >= 64 || !mult || p[4] != UINT64_MAX) {
        return false;
    }
    delta = (counter - p[1]) & p[4];
    if (delta > p[5]) {
        return false;
    }
    total = (__int128)(int64_t)p[0] +
            (__int128)((((unsigned __int128)delta * mult) + p[2]) >> shift);
    if (total < 0 || total > INT64_MAX) {
        return false;
    }
    *ns = total;
    return true;
}
static bool gvm_hpet_time_cache_read(uint64_t addr, uint64_t *value)
{
    struct kvm_gvm_time_data v;
    bool valid;
    uint64_t c, ns;

    if (addr != 0xfed00090 && addr != 0xfed00098 && addr != 0xfed000a0 &&
        (addr < 0xfed000d0 || addr > 0xfed000e8)) {
        return false;
    }
    for (;;) {
        uint64_t seq = qatomic_load_acquire(&hpet_tcache_seq);
        if (seq & 1) {
            cpu_relax();
            continue;
        }
        valid = hpet_tcache_valid;
        v = hpet_tcache;
        smp_rmb();
        if (qatomic_read(&hpet_tcache_seq) == seq) {
            break;
        }
    }
    if (!valid) {
        return false;
    }
    switch (addr) {
    case 0xfed00090:
        *value = (v.flags & 4) && gvm_hpet_local_counter_read(&c) &&
                 hpet_tcache_mono(&v, c, &ns) ? ns : UINT64_MAX;
        return true;
    case 0xfed00098:
        *value = (v.flags & 4) ? v.clock_seq : UINT64_MAX;
        return true;
    case 0xfed000a0:
        *value = (v.flags & 4) ? v.time_generation : UINT64_MAX;
        return true;
    default:
        *value = v.timekeeper[6 + (addr - 0xfed000d0) / 8];
        return true;
    }
}

static bool __attribute__((noinline)) gvm_hpet_local_counter_read(uint64_t *counter)
{
    uint64_t deadline = 0;
    if (!hpet_local_enabled) {
        return false;
    }
    if (!default_ctx.local_id) {
        HpetLocalControl v;
        hpet_local_reference(&v);
        if (!v.running || !hpet_pv_snap_counter(v.generation, counter)) {
            *counter = v.counter_ns / HPET_CLK_PERIOD;
        }
    } else {
        for (;;) {
            HpetLocalModel v;
            uint64_t raw, ns;
            hpet_local_model_copy(&v);
            raw = hpet_local_raw_ns();
            if (v.clock_valid && v.control_valid) {
                ns = hpet_local_counter_at(&v, raw);
                smp_rmb();
                if (qatomic_read(&hpet_local_model.sequence) != v.sequence) {
                    continue;
                }
                if (!v.control.running ||
                    !hpet_pv_snap_counter(v.control.generation, counter)) {
                    *counter = ns / HPET_CLK_PERIOD;
                }
                break;
            }
            if (!deadline) {
                deadline = raw + 5000000000ULL;
            } else if (raw > deadline) {
                fprintf(stderr, "GVM HPET: local control initialization timed out\n");
                abort();
            }
            cpu_relax();
        }
    }
    unsigned i = current_cpu && current_cpu->cpu_index < 1024 ?
                 current_cpu->cpu_index : 1024;
    qatomic_set(&hpet_local_read_counts[i].count,
                qatomic_read(&hpet_local_read_counts[i].count)+1);
    return true;
}

static int hpet_local_call(int peer, uint16_t op, const void *data, size_t len,
                          void *reply, size_t capacity)
{
    RdmaRouterContext *saved = router_ctx;
    size_t size = 0;
    int ret;
    router_ctx = &hpet_local_ctx;
    ret = rdma_router_call(peer, op, data, len, reply, capacity, &size, 5000);
    router_ctx = saved;
    return ret < 0 ? ret : size != capacity ? -EPROTO : 0;
}


/* Serialized by the master's hpet_publish_lock. Readers never send RPCs.
 * Both page copies stay odd until the peer has acknowledged PREPARE; the
 * peer becomes readable first and the master becomes readable after its ACK. */
static bool hpet_data_enabled, hpet_data_prepared, hpet_data_remote_prepared;

static uint64_t hpet_data_remote_mask;
static void hpet_data_remote(const struct kvm_gvm_time_data *p)
{
    for (int i = 1; i < 64; i++) {
        HpetLocalReply r;
        if (!(hpet_data_remote_mask & (1ULL << i))) {
            continue;
        }
        if (hpet_local_call(i, HPET_LOCAL_TIME_DATA, p, sizeof(*p),
                            &r, sizeof(r)) || r.status) {
            fprintf(stderr, "GVM time page: remote publication to node %d failed\n", i);
            abort();
        }
    }
}

static void hpet_data_prepare(void)
{
    struct kvm_gvm_time_data p = { .command = GVM_TIME_DATA_PREPARE };
    if (!hpet_data_enabled || default_ctx.local_id) {
        return;
    }
    if (hpet_data_prepared || kvm_gvm_time_data_publish(&p)) {
        fprintf(stderr, "GVM time page: local invalidation failed\n");
        abort();
    }
    hpet_data_prepared = true;
    hpet_data_remote_mask = qatomic_read(&hpet_local_ready) ?
                            qatomic_read(&hpet_local_peers) : 0;
    hpet_data_remote_prepared = hpet_data_remote_mask != 0;
    if (hpet_data_remote_prepared) {
        hpet_data_remote(&p);
    }
}

static void hpet_data_commit(void)
{
    struct kvm_gvm_time_data p = {
        .command = GVM_TIME_DATA_COMMIT,
        .flags = hpet_time_enabled ? 1 : 0,
        .hpet_generation = hpet_generation,
        .time_generation = hpet_time_generation,
        .clock_seq = hpet_time_clock_seq,
        .jiffies = hpet_jiffies,
        .tick_generation = hpet_tick.generation,
        .tick_jiffies = hpet_tick.active[0],
        .tick_base = hpet_tick.active[1],
        .next_period = hpet_next_period,
    };
    if (!hpet_data_enabled || default_ctx.local_id) {
        return;
    }
    if (!hpet_data_prepared) {
        abort();
    }
    memcpy(p.timekeeper, hpet_time_active, sizeof(p.timekeeper));
    if (hpet_time_enabled && hpet_jiffies_valid) {
        p.flags |= 2;
    }
    if (hpet_time_enabled && hpet_time_valid && hpet_shadow_enabled) {
        p.flags |= 4;
    }
    if (hpet_time_enabled && hpet_next_period_enabled &&
        hpet_next_period_valid && hpet_shadow_enabled) {
        p.flags |= 8;
    }
    if (hpet_time_enabled && hpet_tick.valid && hpet_shadow_enabled) {
        p.flags |= 16;
    }
    if (hpet_data_remote_prepared) {
        hpet_data_remote(&p);
    }
    hpet_tcache_set(&p);
    if (kvm_gvm_time_data_publish(&p)) {
        fprintf(stderr, "GVM time page: local commit failed\n");
        abort();
    }
    hpet_data_prepared = hpet_data_remote_prepared = false;
}

static bool hpet_local_message(int peer, rdma_msg_header_t *hdr, void *data)
{
    HpetLocalReply r = { .status = -EPROTO };
    if (hdr->msg_type < HPET_LOCAL_HELLO ||
        hdr->msg_type > HPET_LOCAL_TIME_DATA) {
        return false;
    }
    if (hpet_local_enabled && router_ctx == &hpet_local_ctx && !hdr->flags) {
        if (!g_ctx.local_id && peer >= 1 && peer < 64 && !hdr->data_len) {
            if (hdr->msg_type == HPET_LOCAL_HELLO) {
                qatomic_or(&hpet_local_peers, 1ULL << peer);
                r.status = 0;
            } else if (hdr->msg_type == HPET_LOCAL_SYNC) {
                HpetLocalControl end;
                uint64_t seq = qatomic_read(&hpet_local_ref_sequence);
                r.t2 = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
                hpet_local_reference(&r.control);
                r.h2 = r.control.counter_ns;
                hpet_local_reference(&end);
                r.h3 = end.counter_ns;
                r.t3 = qemu_clock_get_ns(QEMU_CLOCK_REALTIME);
                r.status = seq == qatomic_read(&hpet_local_ref_sequence) &&
                           r.control.generation == end.generation ? 0 : -EAGAIN;
            }
        } else if (g_ctx.local_id >= 1 && peer == 0 &&
                   hdr->msg_type == HPET_LOCAL_TIME_DATA &&
                   hdr->data_len == sizeof(struct kvm_gvm_time_data)) {
            struct kvm_gvm_time_data p;
            memcpy(&p, data, sizeof(p));
            if (p.command == GVM_TIME_DATA_COMMIT) {
                hpet_tcache_set(&p);
            }
            r.status = kvm_gvm_time_data_publish(&p);
        } else if (g_ctx.local_id >= 1 && peer == 0 &&
                   hdr->msg_type == HPET_LOCAL_CONTROL &&
                   hdr->data_len == sizeof(HpetLocalControl)) {
            HpetLocalControl c;
            HpetLocalModel v;
            memcpy(&c, data, sizeof(c));
            pthread_mutex_lock(&hpet_local_lock);
            hpet_local_model_copy(&v);
            if (c.prepare) {
                v.control_valid = 0;
            } else {
                v.control = c;
                v.control_valid = 1;
            }
            hpet_local_model_store(&v);
            if (c.prepare) {
                hpet_pv_invalidate();
            }
            pthread_mutex_unlock(&hpet_local_lock);
            r.status = 0;
        }
    }
    if (!hdr->flags) {
        rdma_router_send_response(peer, hdr->msg_type, hdr->sequence, &r, sizeof(r));
    }
    return true;
}

/* Control changes retain synchronous invalidation/ACK. No periodic counter
 * updates or clock calibrations pass through this device/control path. */
static uint64_t hpet_local_control_mask;
static void hpet_local_control_prepare(void)
{
    HpetLocalControl c = { .prepare = 1 };
    HpetLocalReply r;
    if (!hpet_local_enabled || default_ctx.local_id) {
        return;
    }
    qatomic_set(&hpet_local_ref_sequence,
                qatomic_read(&hpet_local_ref_sequence)+1);
    smp_wmb();
    hpet_pv_invalidate();
    hpet_data_prepare();
    hpet_local_control_mask = qatomic_read(&hpet_local_ready) ?
                              qatomic_read(&hpet_local_peers) : 0;
    for (int i = 1; i < 64; i++) {
        if ((hpet_local_control_mask & (1ULL << i)) &&
            (hpet_local_call(i, HPET_LOCAL_CONTROL, &c, sizeof(c), &r, sizeof(r)) ||
             r.status)) {
            fprintf(stderr, "GVM HPET: local control invalidation of node %d failed\n", i);
            abort();
        }
    }
}
static void hpet_local_control_commit(void)
{
    HpetLocalControl c;
    HpetLocalReply r;
    if (!hpet_local_enabled || default_ctx.local_id) {
        return;
    }
    smp_wmb();
    qatomic_store_release(&hpet_local_ref_sequence,
                          qatomic_read(&hpet_local_ref_sequence)+1);
    hpet_data_commit();
    /* Commit to exactly the peers that saw PREPARE; a peer that joins in
     * between receives its first control state on the next update. */
    if (!qatomic_read(&hpet_local_ready) || !hpet_local_control_mask) {
        return;
    }
    hpet_local_reference(&c);
    for (int i = 1; i < 64; i++) {
        if ((hpet_local_control_mask & (1ULL << i)) &&
            (hpet_local_call(i, HPET_LOCAL_CONTROL, &c, sizeof(c), &r, sizeof(r)) ||
             r.status)) {
            fprintf(stderr, "GVM HPET: local control commit to node %d failed\n", i);
            abort();
        }
    }
}

typedef struct HpetLocalSample {
    HpetLocalReply reply;
    uint64_t t1, t4, rtt;
} HpetLocalSample;
static int hpet_local_probe(HpetLocalSample *s)
{
    int ret;
    s->t1 = hpet_local_raw_ns();
    ret = hpet_local_call(0, HPET_LOCAL_SYNC, NULL, 0,
                          &s->reply, sizeof(s->reply));
    s->t4 = hpet_local_raw_ns();
    if (ret || s->reply.status || s->reply.t3 < s->reply.t2 ||
        s->t4-s->t1 < s->reply.t3-s->reply.t2) {
        return ret ? ret : -EAGAIN;
    }
    s->rtt = (s->t4-s->t1) - (s->reply.t3-s->reply.t2);
    return 0;
}
char **get_cluster_iplist(uint32_t *len);
#include "gvm-hwsync.inc.c"
static int hpet_local_calibrate(unsigned probes)
{
    HpetLocalSample best = { .rtt = UINT64_MAX }, s;
    HpetLocalModel v;
    uint64_t mid, master, now;
    static uint64_t fit_raw, fit_master;
    for (unsigned i=0; i<probes; i++) {
        if (!hpet_local_probe(&s) && s.rtt < best.rtt) {
            best = s;
        }
    }
    if (best.rtt == UINT64_MAX) {
        return -EIO;
    }
    mid = best.t1 + (best.t4-best.t1)/2;
    master = best.reply.t2 + (best.reply.t3-best.reply.t2)/2;
    now = hpet_local_raw_ns();
    hpet_hwsync_pair(now, &mid, &master);
    pthread_mutex_lock(&hpet_local_lock);
    hpet_local_model_copy(&v);
    if (fit_raw && mid-fit_raw >= 1000000000ULL) {
        uint64_t rate = hpet_local_muldiv(master-fit_master, 1ULL<<32, mid-fit_raw);
        if (rate > (1ULL<<32)-(1ULL<<32)/1000 &&
            rate < (1ULL<<32)+(1ULL<<32)/1000) {
            hpet_local_frequency = (hpet_local_frequency*3+rate)/4;
        }
        fit_raw = mid; fit_master = master;
    } else if (!fit_raw) {
        fit_raw = mid; fit_master = master;
    }
    uint64_t target = master + hpet_local_muldiv(now-mid, hpet_local_frequency, 1ULL<<32);
    if (!v.clock_valid) {
        v.master_ns = target;
        v.rate = hpet_local_frequency;
        if (!v.control_valid || v.control.generation <= best.reply.control.generation) {
            v.control = best.reply.control;
            v.control_valid = 1;
        }
        v.clock_valid = 1;
        hpet_local_last_phase = 0;
    } else {
        /* Keep the mapping continuous. Correct phase over the configured
         * interval, capped at 500 ppm. The rate always remains positive. */
        uint64_t old = hpet_local_master_at(&v, now);
        int64_t phase = target-old;
        uint64_t horizon = hpet_local_period_ns ? hpet_local_period_ns :
                           1000000000ULL;
        int64_t adjust = (__int128)phase*(1ULL<<32)/horizon;
        int64_t limit = (1ULL<<32)/2000;
        adjust = MAX(-limit, MIN(limit, adjust));
        v.master_ns = old;
        v.rate = hpet_local_frequency + adjust;
        hpet_local_last_phase = phase;
    }
    v.raw_ns = now;
    hpet_local_model_store(&v);
    hpet_local_calibrations++;
    hpet_local_best_rtt = best.rtt;
    qatomic_set(&hpet_local_last_sync_raw, now);
    hpet_local_last_offset = master-mid;
    pthread_mutex_unlock(&hpet_local_lock);
    return 0;
}
/* Estimate offset AND frequency before the guest starts. For each epoch,
 * select the minimum-delay four-timestamp sample. Fit offset drift over
 * separated epochs; runtime reads never communicate or update this fit.
 */
static int hpet_local_startup_calibrate(void)
{
    enum { EPOCHS = 25, PROBES = 32 };
    HpetLocalSample samples[EPOCHS], probe;
    HpetLocalModel v;
    uint64_t raw0, master0, min_rtt = UINT64_MAX;
    long double sw = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
    long double slope, intercept, residual = 0;
    for (unsigned i = 0; i < EPOCHS; i++) {
        if (i) {
            g_usleep(500000);
        }
        samples[i].rtt = UINT64_MAX;
        for (unsigned j = 0; j < PROBES; j++) {
            if (!hpet_local_probe(&probe) && probe.rtt < samples[i].rtt) {
                samples[i] = probe;
            }
        }
        if (samples[i].rtt == UINT64_MAX) {
            return -EIO;
        }
        min_rtt = MIN(min_rtt, samples[i].rtt);
    }
    raw0 = samples[0].t1 + (samples[0].t4 - samples[0].t1) / 2;
    master0 = samples[0].reply.t2 +
              (samples[0].reply.t3 - samples[0].reply.t2) / 2;
    for (unsigned i = 0; i < EPOCHS; i++) {
        HpetLocalSample *s = &samples[i];
        uint64_t raw = s->t1 + (s->t4 - s->t1) / 2;
        uint64_t master = s->reply.t2 + (s->reply.t3 - s->reply.t2) / 2;
        long double x = raw - raw0;
        long double y = (int64_t)(master - master0) - (int64_t)(raw - raw0);
        long double w = (long double)min_rtt / MAX(s->rtt, 1);
        w *= w;
        sw += w; sx += w*x; sy += w*y;
        sxx += w*x*x; sxy += w*x*y;
    }
    if (sw*sxx <= sx*sx) {
        return -ERANGE;
    }
    slope = (sw*sxy - sx*sy) / (sw*sxx - sx*sx);
    intercept = (sy - slope*sx) / sw;
    if (slope < -0.001L || slope > 0.001L) {
        return -ERANGE;
    }
    for (unsigned i = 0; i < EPOCHS; i++) {
        HpetLocalSample *s = &samples[i];
        uint64_t raw = s->t1 + (s->t4 - s->t1) / 2;
        uint64_t master = s->reply.t2 + (s->reply.t3 - s->reply.t2) / 2;
        long double y = (int64_t)(master - master0) - (int64_t)(raw - raw0);
        long double r = y - intercept - slope*(raw - raw0);
        residual = MAX(residual, r < 0 ? -r : r);
    }
    uint64_t now = hpet_local_raw_ns();
    uint64_t rate = (uint64_t)((1.0L + slope)*(1ULL << 32) + 0.5L);
    long double phase = intercept + slope*(now - raw0);
    pthread_mutex_lock(&hpet_local_lock);
    hpet_local_model_copy(&v);
    v.raw_ns = now;
    v.master_ns = master0 + (now - raw0) + (int64_t)phase;
    v.rate = rate;
    if (!v.control_valid ||
        v.control.generation <= samples[EPOCHS-1].reply.control.generation) {
        v.control = samples[EPOCHS-1].reply.control;
        v.control_valid = 1;
    }
    v.clock_valid = 1;
    hpet_local_frequency = rate;
    hpet_local_calibrations++;
    hpet_local_best_rtt = min_rtt;
    qatomic_set(&hpet_local_last_sync_raw, now);
    hpet_local_last_offset = v.master_ns - now;
    hpet_local_startup_span_ns = now - raw0;
    hpet_local_startup_residual_ns = residual;
    hpet_local_startup_ppb = slope * 1000000000.0L;
    hpet_local_model_store(&v);
    pthread_mutex_unlock(&hpet_local_lock);
    fprintf(stderr, "GVM HPET: startup frequency=%"PRId64
            " ppb, span=%"PRIu64" ns, max fit residual=%"PRIu64" ns\n",
            hpet_local_startup_ppb, hpet_local_startup_span_ns,
            hpet_local_startup_residual_ns);
    return 0;
}

static void *hpet_local_synchronizer(void *opaque)
{
    const char *cpu = getenv("GVM_HPET_LOCAL_CPU");
    if (cpu) {
        char *end;
        unsigned long n = strtoul(cpu, &end, 10);
        cpu_set_t set;
        if (!*cpu || *end || n >= CPU_SETSIZE) {
            abort();
        }
        CPU_ZERO(&set); CPU_SET(n, &set);
        if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set)) {
            abort();
        }
    }
    pthread_setname_np(pthread_self(), "gvm-hpet-sync");
    while (qatomic_read(&hpet_local_sync_running)) {
        uint64_t deadline = hpet_local_raw_ns()+hpet_local_period_ns;
        while (qatomic_read(&hpet_local_sync_running) &&
               hpet_local_raw_ns()<deadline) {
            g_usleep(1000);
        }
        if (qatomic_read(&hpet_local_sync_running) && hpet_local_calibrate(8)) {
            fprintf(stderr, "GVM HPET: periodic calibration failed\n");
        }
    }
    return NULL;
}
static void hpet_local_vm_change(void *opaque, bool running, RunState state)
{
    pthread_mutex_lock(&hpet_publish_lock);
    hpet_local_control_prepare();
    qatomic_set(&hpet_local_vm_running, running);
    hpet_generation++;
    hpet_local_control_commit();
    pthread_mutex_unlock(&hpet_publish_lock);
}
static int hpet_local_start(int local_id)
{
    if (!hpet_local_enabled) {
        return 0;
    }
    if (!local_id) {
        qatomic_set(&hpet_local_vm_running, runstate_is_running());
        qatomic_set(&hpet_local_ready, true);
        hpet_local_vm_handler = qemu_add_vm_change_state_handler(
            hpet_local_vm_change, NULL);
    } else {
        HpetLocalReply r;
        if (hpet_local_call(0, HPET_LOCAL_HELLO, NULL, 0, &r, sizeof(r)) ||
            r.status || hpet_local_startup_calibrate()) {
            return -EIO;
        }
        if (hpet_local_period_ns) {
            qatomic_set(&hpet_local_sync_running, true);
            if (pthread_create(&hpet_local_sync_thread, NULL,
                               hpet_local_synchronizer, NULL)) {
                return -EIO;
            }
            hpet_local_sync_started = true;
        }
    }
    fprintf(stderr, "GVM HPET: local interpolation, sync period=%"PRIu64" ns\n",
            hpet_local_period_ns);
    hws_start(local_id);
    return hpet_pv_start();
}
char *rdma_router_hpet_local_state(void)
{
    HpetLocalModel v;
    uint64_t reads = 0;
    pthread_mutex_lock(&hpet_local_lock);
    hpet_local_model_copy(&v);
    for (unsigned i=0; i<G_N_ELEMENTS(hpet_local_read_counts); i++) {
        reads += qatomic_read(&hpet_local_read_counts[i].count);
    }
    char *result = g_strdup_printf(
        "{\"enabled\":%d,\"node\":%d,\"period_ns\":%"PRIu64
        ",\"calibrations\":%"PRIu64",\"reads_approx\":%"PRIu64
        ",\"rtt_ns\":%"PRIu64",\"offset_ns\":%"PRId64
        ",\"phase_ns\":%"PRId64",\"rate_q32\":%"PRIu64
        ",\"generation\":%"PRIu64",\"clock_valid\":%"PRIu64
        ",\"control_valid\":%"PRIu64",\"age_ns\":%"PRIu64
        ",\"startup_span_ns\":%"PRIu64",\"startup_ppb\":%"PRId64
        ",\"startup_residual_ns\":%"PRIu64",\"hwsync\":%d,\"hwsync_used\":%"PRIu64
        ",\"hwsync_stale\":%"PRIu64",\"hwsync_updates\":%"PRIu64",\"hwsync_exchanges\":%"PRIu64
        ",\"hwsync_delay_ns\":%"PRIu64",\"hwsync_offset_ns\":%"PRId64"}",
        hpet_local_enabled, default_ctx.local_id, hpet_local_period_ns,
        hpet_local_calibrations, reads, hpet_local_best_rtt,
        hpet_local_last_offset, hpet_local_last_phase, v.rate,
        default_ctx.local_id ? v.control.generation : hpet_generation,
        v.clock_valid, v.control_valid,
        hpet_local_last_sync_raw ? hpet_local_raw_ns()-hpet_local_last_sync_raw : 0,
        hpet_local_startup_span_ns, hpet_local_startup_ppb,
        hpet_local_startup_residual_ns, hws_enabled, hpet_hwsync_used, hpet_hwsync_stale,
        qatomic_read(&hws_updates), qatomic_read(&hws_exchanges), qatomic_read(&hws_delay),
        (int64_t)(qatomic_read(&hws_master) - qatomic_read(&hws_raw)));
    pthread_mutex_unlock(&hpet_local_lock);
    return result;
}
/* Hold-out probes measure but never calibrate or modify the clock. Bounds are
 * causal brackets, not a claim that RTT/2 is the true one-way network delay. */
char *rdma_router_hpet_local_check(void)
{
    GString *out = g_string_new("[");
    if (!hpet_local_enabled || !default_ctx.local_id) {
        g_string_append_c(out, ']');
        return g_string_free(out, false);
    }
    for (unsigned i=0; i<32; i++) {
        HpetLocalSample s;
        HpetLocalModel v;
        if (hpet_local_probe(&s)) {
            continue;
        }
        hpet_local_model_copy(&v);
        if (!v.clock_valid || !v.control_valid ||
            v.control.generation != s.reply.control.generation) {
            continue;
        }
        uint64_t last_sync = qatomic_read(&hpet_local_last_sync_raw);
        int64_t lo = hpet_local_counter_at(&v,s.t1)-s.reply.h2;
        int64_t hi = hpet_local_counter_at(&v,s.t4)-s.reply.h3;
        if (out->len > 1) {
            g_string_append_c(out, ',');
        }
        g_string_append_printf(out,
            "{\"rtt_ns\":%"PRIu64",\"lo_ns\":%"PRId64",\"hi_ns\":%"PRId64
            ",\"mid_ns\":%"PRId64",\"age_ns\":%"PRIu64"}",
            s.rtt, lo, hi, lo+(hi-lo)/2,
            s.t4 > last_sync ? s.t4-last_sync : 0);
    }
    g_string_append_c(out, ']');
    return g_string_free(out, false);
}

/* Guest-direct affine HPET. No new network channel: this publishes the
 * already calibrated node-local model into the KVM private time page.
 * The reader uses guest TSC minus the offset refreshed at vCPU entry.
 * This first ABI deliberately refuses scaled/nested TSC and APIC IDs >=448.
 */
static pthread_t hpet_pv_thread;
static bool hpet_pv_running, hpet_pv_started;
static struct kvm_gvm_pvtime hpet_pv_last;
static uint64_t hpet_pv_nominal_mult;

static uint64_t hpet_pv_tsc(void)
{
    uint32_t lo, hi;
    asm volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
    return ((uint64_t)hi << 32) | lo;
}
static int hpet_pv_store(const struct kvm_gvm_pvtime *p)
{
    return kvm_gvm_pvtime_publish(p);
}
static void hpet_pv_invalidate(void)
{
    struct kvm_gvm_pvtime p = { 0 };
    if (qatomic_read(&hpet_pv_started)) {
        if (hpet_pv_store(&p)) {
            fprintf(stderr, "GVM PV HPET: invalidation failed\n");
            abort();
        }
        hpet_pv_last.valid = 0;
        hpet_pv_snap_set(NULL);
    }
}
static void hpet_pv_publish(void)
{
    HpetLocalControl c;
    HpetLocalModel v;
    uint64_t a, b, raw, ns, generation, tsc;
    struct kvm_gvm_pvtime p = { 0 };
    pthread_mutex_t *lock = default_ctx.local_id ?
                           &hpet_local_lock : &hpet_publish_lock;
    pthread_mutex_lock(lock);
    a = hpet_pv_tsc();
    if (!default_ctx.local_id) {
        hpet_local_reference(&c);
        ns = c.counter_ns;
        generation = c.generation;
        p.valid = c.running;
    } else {
        hpet_local_model_copy(&v);
        raw = hpet_local_raw_ns();
        ns = hpet_local_counter_at(&v, raw);
        generation = v.control.generation;
        p.valid = v.clock_valid && v.control_valid && v.control.running;
    }
    b = hpet_pv_tsc();
    tsc = a + (b-a)/2;
    p.tsc_base = tsc;
    p.generation = generation;
    p.period_ns = HPET_CLK_PERIOD;
    p.ns_base = ns;
    p.mult = hpet_pv_nominal_mult;
    if (p.valid && hpet_pv_last.valid &&
        p.generation == hpet_pv_last.generation) {
        /* Continuous phase: never step back on a background publication.
         * Gradually follow QEMU's calibrated reference over 100ms. */
        uint64_t predicted = hpet_pv_last.ns_base +
            hpet_local_muldiv(tsc-hpet_pv_last.tsc_base,
                              hpet_pv_last.mult, 1ULL << 32);
        int64_t error = (int64_t)ns - (int64_t)predicted;
        long double correction = (long double)error / 100000000.0L;
        correction = MAX(-0.0005L, MIN(0.0005L, correction));
        p.ns_base = predicted;
        p.mult = hpet_pv_nominal_mult * (1.0L + correction);
    }
    if (hpet_pv_store(&p)) {
        fprintf(stderr, "GVM PV HPET: publication failed\n");
        abort();
    }
    hpet_pv_last = p;
    hpet_pv_snap_set(&p);
    pthread_mutex_unlock(lock);
}
static void *hpet_pv_publisher(void *unused)
{
    const char *cpu = getenv("GVM_HPET_PVTIME_CPU");
    cpu_set_t set;
    unsigned long n;
    char *end;
    pthread_setname_np(pthread_self(), "gvm-pv-hpet");
    if (cpu) {
        n = strtoul(cpu, &end, 10);
        if (!*cpu || *end || n >= CPU_SETSIZE) {
            abort();
        }
        CPU_ZERO(&set); CPU_SET(n, &set);
        if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set)) {
            abort();
        }
    }
    /* Estimate host-TSC to CLOCK_MONOTONIC_RAW ratio once. The ongoing
     * phase servo follows master HPET and host clock discipline. */
    uint64_t t0 = hpet_pv_tsc(), r0 = hpet_local_raw_ns();
    g_usleep(200000);
    uint64_t t1 = hpet_pv_tsc(), r1 = hpet_local_raw_ns();
    hpet_pv_nominal_mult = hpet_local_muldiv(r1-r0, 1ULL << 32, t1-t0);
    if (!hpet_pv_nominal_mult) {
        abort();
    }
    fprintf(stderr, "GVM PV HPET: local TSC mult=%"PRIu64
            "/2^32, publication=10ms\n", hpet_pv_nominal_mult);
    while (qatomic_read(&hpet_pv_running)) {
        hpet_pv_publish();
        g_usleep(10000);
    }
    return NULL;
}
static int hpet_pv_start(void)
{
    const char *enable = getenv("GVM_HPET_PVTIME");
    struct kvm_gvm_pvtime p = { 0 };
    if (!enable || strcmp(enable, "1")) {
        return 0;
    }
    if (hpet_pv_store(&p)) {
        fprintf(stderr, "GVM PV HPET: KVM private time page unavailable\n");
        return -ENODEV;
    }
    if (g_strcmp0(getenv("GVM_TIME_PAGE"), "1") == 0) {
        hpet_data_enabled = true;
        if (!default_ctx.local_id) {
            pthread_mutex_lock(&hpet_publish_lock);
            hpet_data_prepare();
            hpet_data_commit();
            pthread_mutex_unlock(&hpet_publish_lock);
        }
        fprintf(stderr, "GVM time page: local read replicas enabled\n");
    }
    qatomic_set(&hpet_pv_started, true);
    qatomic_set(&hpet_pv_running, true);
    if (pthread_create(&hpet_pv_thread, NULL, hpet_pv_publisher, NULL)) {
        qatomic_set(&hpet_pv_started, false);
        return -EIO;
    }
    return 0;
}
static void hpet_pv_stop(void)
{
    if (qatomic_read(&hpet_pv_started)) {
        qatomic_set(&hpet_pv_running, false);
        pthread_join(hpet_pv_thread, NULL);
        qatomic_set(&hpet_pv_started, false);
    }
}
