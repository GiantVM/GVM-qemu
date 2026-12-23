/* NIC hardware-timestamp clock sync, inside QEMU. Included only by gvm-hpet-local.inc.c.
 *
 * Enabled with GVM_HPET_HWSYNC=1 on every owner (default off).  The master (local_id 0) runs a responder
 * thread; every other owner runs a prober thread.  Both use their own UD QP on the RDMA NIC
 * (GVM_HPET_HWSYNC_DEV, default mlx5_0, port 1) with a CQ created with completion timestamps.  An exchange
 * yields four NIC timestamps: t1 client TX, t2 master RX, t3 master TX, t4 client RX.  Each side maps its NIC
 * cycle counter to its own clock (min-window sandwiches of ibv_query_rt_values_ex between clock reads plus a
 * long-baseline rate fit): CLOCK_MONOTONIC on the master (= QEMU_CLOCK_REALTIME, the master reference),
 * CLOCK_MONOTONIC_RAW on the client (= hpet_local_raw_ns).  The minimum-delay exchange of a burst gives one
 * (client raw ns, master ns) pair that hpet_local_calibrate() uses instead of the midpoint of the software
 * RPC probe, whose error is the asymmetry of the RPC round trip.  Calibration only: guest readers and the
 * PV-time publication are unchanged.  If the NIC lacks completion timestamps, the threads are not started and
 * the software calibration is used.  Bootstrap (master QPN/LID) uses one TCP connection to the master's
 * cluster IP, GVM_HPET_HWSYNC_PORT (default 47610).  The threads busy-poll; pin them with
 * GVM_HPET_HWSYNC_CPU. */
#include "gvm-clock-verbs.h"

static bool hws_enabled;
static pthread_t hws_thread;
/* newest pair, seqlock (prober thread writes, calibration reads) */
static uint64_t hws_seq, hws_raw, hws_master, hws_delay;
static uint64_t hpet_hwsync_used, hpet_hwsync_stale, hws_exchanges, hws_updates;

static void hws_pin(void)
{
    const char *cpu = getenv("GVM_HPET_HWSYNC_CPU");
    if (cpu && *cpu) {
        char *end;
        unsigned long n = strtoul(cpu, &end, 10);
        cpu_set_t set;
        if (!*end && n < CPU_SETSIZE) {
            CPU_ZERO(&set); CPU_SET(n, &set);
            pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
        }
    }
}
static int hws_port(void)
{
    const char *p = getenv("GVM_HPET_HWSYNC_PORT");
    return p && *p ? atoi(p) : 47610;
}

/* master: answer pings from any owner, reply to the WC source; bootstrap listener in the same thread */
static void *hws_responder(void *unused)
{
    int ls = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0), one = 1;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(hws_port()), .sin_addr.s_addr = INADDR_ANY };
    struct ibv_port_attr pattr;
    uint64_t last_map = hws_clk(CLOCK_MONOTONIC), id = 0, t2 = 0;
    uint32_t pseq = 0, psrc = 0;
    struct ibv_ah *pah = NULL;
    pthread_setname_np(pthread_self(), "gvm-hwsync");
    hws_pin();
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(ls, (void *)&a, sizeof(a)) || listen(ls, 64) || ibv_query_port(hws.ctx, 1, &pattr)) {
        fprintf(stderr, "GVM HPET: hwsync responder bootstrap failed: %s\n", strerror(errno));
        return NULL;
    }
    struct hws_conn me = { hws.qp->qp_num, pattr.lid };
    for (;;) {
        int c = accept(ls, NULL, NULL);
        if (c >= 0) {
            if (write(c, &me, sizeof(me)) != sizeof(me)) {
                /* the client retries */
            }
            close(c);
        }
        uint64_t ts; struct hws_msg in; uint32_t src = 0; uint16_t slid = 0;
        int k = hws_poll(&ts, &in, &src, &slid, 1000000ULL);
        if (hws_clk(CLOCK_MONOTONIC) - last_map > 20000000ULL) {
            hws_map_sample();
            last_map = hws_clk(CLOCK_MONOTONIC);
        }
        if (k == 2 && in.type == 1) {                 /* ping: NIC RX time, answer at once */
            struct ibv_ah *ah = hws_ah(slid);
            if (!ah) {
                continue;
            }
            t2 = ts; pseq = in.seq; psrc = src; pah = ah;
            struct hws_msg pong = { 2, in.seq, 0, 0 };
            hws_send(&pong, (1ULL << 62) | (id++ & 0xffffffff), ah, src);
        } else if (k == 1 && (hws.last_id >> 62 & 1) && t2) {  /* pong left the NIC: send t2/t3 */
            struct hws_msg fu = { 3, pseq, hws_cyc_to_ns(t2), hws_cyc_to_ns(ts) };
            hws_send(&fu, id++ & 0xffffffff, pah, psrc);
            t2 = 0;
        }
    }
    return NULL;
}

/* other owners: periodic bursts, keep the minimum-delay exchange */
static void *hws_prober(void *unused)
{
    uint32_t len = 0, seq = 0;
    char **ips = get_cluster_iplist(&len);
    uint64_t id = 0, period = hpet_local_period_ns ? hpet_local_period_ns / 2 : 50000000ULL;
    struct hws_conn m;
    pthread_setname_np(pthread_self(), "gvm-hwsync");
    hws_pin();
    for (int attempt = 0;; attempt++) {                /* bootstrap: master QPN/LID */
        int s = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(hws_port()) };
        if (len && inet_pton(AF_INET, ips[0], &a.sin_addr) == 1 && !connect(s, (void *)&a, sizeof(a)) &&
            read(s, &m, sizeof(m)) == sizeof(m)) {
            close(s);
            break;
        }
        close(s);
        if (attempt == 600) {
            fprintf(stderr, "GVM HPET: hwsync bootstrap to %s failed; software calibration\n", len ? ips[0] : "?");
            return NULL;
        }
        g_usleep(100000);
    }
    if (!(hws.ah = hws_ah(m.lid))) {
        return NULL;
    }
    hws.rqpn = m.qpn;
    fprintf(stderr, "GVM HPET: hwsync prober: master qpn %u lid %u\n", m.qpn, m.lid);
    for (;;) {
        hws_map_sample();
        uint64_t bd = UINT64_MAX, braw = 0, bmaster = 0;
        for (int i = 0; i < 32; i++) {
            struct hws_msg ping = { 1, ++seq, 0, 0 }, in;
            uint64_t ts, t1 = 0, t4 = 0, t2m = 0, t3m = 0;
            hws_send(&ping, id++, hws.ah, hws.rqpn);
            while (!(t1 && t4 && t2m)) {
                int k = hws_poll(&ts, &in, NULL, NULL, 50000000ULL);
                if (k <= 0) {
                    break;
                }
                if (k == 1) {
                    t1 = t1 ? t1 : ts;
                } else if (in.seq == seq && in.type == 2) {
                    t4 = ts;
                } else if (in.seq == seq && in.type == 3) {
                    t2m = in.t2; t3m = in.t3;
                }
            }
            if (!(t1 && t4 && t2m)) {
                continue;
            }
            uint64_t r1 = hws_cyc_to_ns(t1), r4 = hws_cyc_to_ns(t4), d = (r4 - r1) - (t3m - t2m);
            qatomic_inc(&hws_exchanges);
            if ((int64_t)d > 0 && d < bd) {
                bd = d; braw = r1 + (r4 - r1) / 2; bmaster = t2m + (t3m - t2m) / 2;
            }
        }
        if (bd != UINT64_MAX) {
            qatomic_set(&hws_seq, hws_seq + 1);
            smp_wmb();
            qatomic_set(&hws_raw, braw); qatomic_set(&hws_master, bmaster); qatomic_set(&hws_delay, bd);
            smp_wmb();
            qatomic_set(&hws_seq, hws_seq + 1);
            qatomic_inc(&hws_updates);
        }
        g_usleep(period / 1000);
    }
    return NULL;
}

static void hws_start(int local_id)
{
    const char *on = getenv("GVM_HPET_HWSYNC");
    const char *dev = getenv("GVM_HPET_HWSYNC_DEV");
    int ret;
    if (!on || strcmp(on, "1")) {
        return;
    }
    /* master reference = QEMU_CLOCK_REALTIME (CLOCK_MONOTONIC); clients = hpet_local_raw_ns() */
    hws.clk = local_id ? CLOCK_MONOTONIC_RAW : CLOCK_MONOTONIC;
    ret = hws_setup(dev && *dev ? dev : "mlx5_0");
    if (ret) {
        fprintf(stderr, "GVM HPET: NIC hardware timestamps unavailable (%s); software calibration\n",
                strerror(-ret));
        return;
    }
    if (pthread_create(&hws_thread, NULL, local_id ? hws_prober : hws_responder, NULL)) {
        fprintf(stderr, "GVM HPET: hwsync thread failed; software calibration\n");
        return;
    }
    hws_enabled = true;
    fprintf(stderr, "GVM HPET: hardware-timestamp sync enabled (%s, %s)\n",
            dev && *dev ? dev : "mlx5_0", local_id ? "prober" : "responder");
}

/* calibration hook: replace the software midpoint by the newest hardware pair, if fresh */
static bool hpet_hwsync_pair(uint64_t now, uint64_t *mid, uint64_t *master)
{
    if (!hws_enabled || !qatomic_read(&hws_updates)) {
        return false;
    }
    for (int i = 0; i < 16; i++) {
        uint64_t s1 = qatomic_load_acquire(&hws_seq), r, m;
        if (s1 & 1) {
            continue;
        }
        r = qatomic_read(&hws_raw);
        m = qatomic_read(&hws_master);
        smp_rmb();
        if (qatomic_read(&hws_seq) != s1) {
            continue;
        }
        if (!r || r > now || now - r > 300000000ULL) {   /* older than 300 ms: software probe */
            hpet_hwsync_stale++;
            return false;
        }
        *mid = r;
        *master = m;
        hpet_hwsync_used++;
        return true;
    }
    return false;
}
