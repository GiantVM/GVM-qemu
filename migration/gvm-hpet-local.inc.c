/* Local HPET interpolation. Included only by rdma-gvm.c.
 * Host-private state: never guest RAM/DSM. SYNC and CHECK use a dedicated
 * connection; counter reads do not acquire its locks or send messages.
 */
#define HPET_LOCAL_HELLO 0x7ff1
#define HPET_LOCAL_SYNC 0x7ff2
#define HPET_LOCAL_CONTROL 0x7ff3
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

static bool __attribute__((noinline)) gvm_hpet_local_counter_read(uint64_t *counter)
{
    uint64_t deadline = 0;
    if (!hpet_local_enabled) {
        return false;
    }
    if (!default_ctx.local_id) {
        HpetLocalControl v;
        hpet_local_reference(&v);
        *counter = v.counter_ns / HPET_CLK_PERIOD;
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
                *counter = ns / HPET_CLK_PERIOD;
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

static bool hpet_local_message(int peer, rdma_msg_header_t *hdr, void *data)
{
    HpetLocalReply r = { .status = -EPROTO };
    if (hdr->msg_type < HPET_LOCAL_HELLO ||
        hdr->msg_type > HPET_LOCAL_CONTROL) {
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
    return 0;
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
