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
#include <infiniband/verbs.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#define HWS_QKEY 0x47564d53
#define HWS_NBUF 64
#define HWS_BUFSZ 256
#define HWS_GRH 40

struct hws_msg { uint32_t type, seq; uint64_t t2, t3; };   /* 1 ping, 2 pong, 3 follow-up */
struct hws_conn { uint32_t qpn, lid; };

static struct {
    struct ibv_context *ctx; struct ibv_pd *pd; struct ibv_cq_ex *cq; struct ibv_qp *qp;
    struct ibv_mr *mr; char *buf; struct ibv_ah *ah; uint32_t rqpn; clockid_t clk;
    uint64_t c1, n1, c0, n0; double ns_per_cyc; bool have_map; uint64_t last_id;
    struct ibv_ah *ah_cache[64]; uint16_t ah_lid[64];
} hws;
static bool hws_enabled;
static pthread_t hws_thread;
/* newest pair, seqlock (prober thread writes, calibration reads) */
static uint64_t hws_seq, hws_raw, hws_master, hws_delay;
static uint64_t hpet_hwsync_used, hpet_hwsync_stale, hws_exchanges, hws_updates;

static uint64_t hws_clk(clockid_t c)
{
    struct timespec t;
    clock_gettime(c, &t);
    return (uint64_t)t.tv_sec * 1000000000ULL + t.tv_nsec;
}
static uint64_t hws_cycles(void)
{
    struct ibv_values_ex v = { .comp_mask = IBV_VALUES_MASK_RAW_CLOCK };
    if (ibv_query_rt_values_ex(hws.ctx, &v)) {
        return 0;
    }
    return v.raw_clock.tv_sec * 1000000000ULL + v.raw_clock.tv_nsec;   /* mlx5: cycles */
}
static void hws_map_sample(void)
{
    uint64_t best = UINT64_MAX, bc = 0, bn = 0;
    for (int i = 0; i < 16; i++) {
        uint64_t a = hws_clk(hws.clk), c = hws_cycles(), b = hws_clk(hws.clk);
        if (b - a < best) {
            best = b - a; bc = c; bn = a + (b - a) / 2;
        }
    }
    if (!hws.have_map) {
        hws.c0 = bc; hws.n0 = bn; hws.ns_per_cyc = 12.8; hws.have_map = true;
    } else if (bn - hws.n0 > 200000000ULL && bc != hws.c0) {
        hws.ns_per_cyc = (double)(bn - hws.n0) / (double)(bc - hws.c0);
    }
    hws.c1 = bc; hws.n1 = bn;
}
static uint64_t hws_cyc_to_ns(uint64_t c)
{
    return hws.n1 + (int64_t)((double)(int64_t)(c - hws.c1) * hws.ns_per_cyc);
}

static int hws_setup(const char *dev)
{
    int n;
    struct ibv_device **l = ibv_get_device_list(&n), *d = NULL;
    for (int i = 0; l && i < n; i++) {
        if (!strcmp(ibv_get_device_name(l[i]), dev)) {
            d = l[i];
        }
    }
    if (!d || !(hws.ctx = ibv_open_device(d)) || !(hws.pd = ibv_alloc_pd(hws.ctx))) {
        return -ENODEV;
    }
    struct ibv_cq_init_attr_ex ca = {
        .cqe = 4 * HWS_NBUF,
        .wc_flags = IBV_WC_EX_WITH_COMPLETION_TIMESTAMP | IBV_WC_EX_WITH_BYTE_LEN |
                    IBV_WC_EX_WITH_SRC_QP | IBV_WC_EX_WITH_SLID,
    };
    if (!(hws.cq = ibv_create_cq_ex(hws.ctx, &ca))) {
        return -EOPNOTSUPP;              /* no completion timestamps: software calibration */
    }
    struct ibv_qp_init_attr qa = {
        .send_cq = ibv_cq_ex_to_cq(hws.cq), .recv_cq = ibv_cq_ex_to_cq(hws.cq), .qp_type = IBV_QPT_UD,
        .cap = { .max_send_wr = HWS_NBUF, .max_recv_wr = HWS_NBUF, .max_send_sge = 1, .max_recv_sge = 1 },
    };
    if (!(hws.qp = ibv_create_qp(hws.pd, &qa))) {
        return -EIO;
    }
    struct ibv_qp_attr a = { .qp_state = IBV_QPS_INIT, .pkey_index = 0, .port_num = 1, .qkey = HWS_QKEY };
    if (ibv_modify_qp(hws.qp, &a, IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_QKEY)) {
        return -EIO;
    }
    a.qp_state = IBV_QPS_RTR;
    if (ibv_modify_qp(hws.qp, &a, IBV_QP_STATE)) {
        return -EIO;
    }
    a.qp_state = IBV_QPS_RTS; a.sq_psn = 0;
    if (ibv_modify_qp(hws.qp, &a, IBV_QP_STATE | IBV_QP_SQ_PSN)) {
        return -EIO;
    }
    if (posix_memalign((void **)&hws.buf, 4096, 2 * HWS_NBUF * HWS_BUFSZ)) {
        return -ENOMEM;
    }
    if (!(hws.mr = ibv_reg_mr(hws.pd, hws.buf, 2 * HWS_NBUF * HWS_BUFSZ, IBV_ACCESS_LOCAL_WRITE))) {
        return -EIO;
    }
    for (int i = 0; i < HWS_NBUF; i++) {
        struct ibv_sge s = { (uintptr_t)(hws.buf + i * HWS_BUFSZ), HWS_BUFSZ, hws.mr->lkey };
        struct ibv_recv_wr w = { .wr_id = i, .sg_list = &s, .num_sge = 1 }, *bad;
        if (ibv_post_recv(hws.qp, &w, &bad)) {
            return -EIO;
        }
    }
    if (!hws_cycles()) {
        return -EOPNOTSUPP;
    }
    hws_map_sample();
    return 0;
}
static struct ibv_ah *hws_ah(uint16_t lid)
{
    for (int i = 0; i < 64; i++) {
        if (hws.ah_cache[i] && hws.ah_lid[i] == lid) {
            return hws.ah_cache[i];
        }
    }
    for (int i = 0; i < 64; i++) {
        if (!hws.ah_cache[i]) {
            struct ibv_ah_attr aa = { .dlid = lid, .port_num = 1 };
            hws.ah_cache[i] = ibv_create_ah(hws.pd, &aa);
            hws.ah_lid[i] = lid;
            return hws.ah_cache[i];
        }
    }
    return NULL;
}
static int hws_send(const struct hws_msg *m, uint64_t id, struct ibv_ah *ah, uint32_t qpn)
{
    char *p = hws.buf + (HWS_NBUF + (id % HWS_NBUF)) * HWS_BUFSZ;
    memcpy(p, m, sizeof(*m));
    struct ibv_sge s = { (uintptr_t)p, sizeof(*m), hws.mr->lkey };
    struct ibv_send_wr w = {
        .wr_id = (1ULL << 63) | id, .sg_list = &s, .num_sge = 1, .opcode = IBV_WR_SEND,
        .send_flags = IBV_SEND_SIGNALED, .wr.ud = { .ah = ah, .remote_qpn = qpn, .remote_qkey = HWS_QKEY },
    }, *bad;
    return ibv_post_send(hws.qp, &w, &bad);
}
/* one completion: 1 send / 2 recv / 0 timeout / -1 error; ts in NIC cycles */
static int hws_poll(uint64_t *ts, struct hws_msg *m, uint32_t *src_qp, uint16_t *slid, uint64_t timeout_ns)
{
    uint64_t end = hws_clk(CLOCK_MONOTONIC) + timeout_ns;
    struct ibv_poll_cq_attr pa = {};
    for (;;) {
        int r = ibv_start_poll(hws.cq, &pa);
        if (r == ENOENT) {
            if (hws_clk(CLOCK_MONOTONIC) > end) {
                return 0;
            }
            continue;
        }
        if (r) {
            return -1;
        }
        uint64_t id = hws.cq->wr_id;
        hws.last_id = id;
        if (hws.cq->status != IBV_WC_SUCCESS) {
            ibv_end_poll(hws.cq);
            return -1;
        }
        *ts = ibv_wc_read_completion_ts(hws.cq);
        if (id >> 63) {
            ibv_end_poll(hws.cq);
            return 1;
        }
        memcpy(m, hws.buf + id * HWS_BUFSZ + HWS_GRH, sizeof(*m));
        if (src_qp) {
            *src_qp = ibv_wc_read_src_qp(hws.cq);
        }
        if (slid) {
            *slid = ibv_wc_read_slid(hws.cq);
        }
        ibv_end_poll(hws.cq);
        struct ibv_sge s = { (uintptr_t)(hws.buf + id * HWS_BUFSZ), HWS_BUFSZ, hws.mr->lkey };
        struct ibv_recv_wr w = { .wr_id = id, .sg_list = &s, .num_sge = 1 }, *bad;
        return ibv_post_recv(hws.qp, &w, &bad) ? -1 : 2;
    }
}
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
