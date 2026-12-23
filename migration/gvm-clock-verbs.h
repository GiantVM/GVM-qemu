/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <infiniband/verbs.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#define HWS_QKEY 0x47564d53
#define HWS_NBUF 64
#define HWS_BUFSZ 256
#define HWS_GRH 40

struct hws_msg { uint32_t type, seq; uint64_t t2, t3; };   /* 1 ping, 2 pong, 3 follow-up */

struct HwsContext {
    struct ibv_context *ctx; struct ibv_pd *pd; struct ibv_cq_ex *cq; struct ibv_qp *qp;
    struct ibv_mr *mr; char *buf; struct ibv_ah *ah; uint32_t rqpn;
    uint64_t c1, n1, c0, n0; double ns_per_cyc; bool have_map;
    bool sw;
};
static __thread struct HwsContext hws;

static uint64_t cycles(void)
{
    uint32_t lo, hi;

    asm volatile("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

static uint64_t hws_monotonic_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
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
        uint64_t a = cycles(), c = hws_cycles(), b = cycles();
        if (c && b - a < best) {
            best = b - a; bc = c; bn = a + (b - a) / 2;
        }
    }
    if (!bc) {
        return;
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
    hws.ctx = d ? ibv_open_device(d) : NULL;
    if (l) {
        ibv_free_device_list(l);
    }
    if (!hws.ctx || !(hws.pd = ibv_alloc_pd(hws.ctx))) {
        return -ENODEV;
    }
    struct ibv_cq_init_attr_ex ca = {
        .cqe = 4 * HWS_NBUF,
        .wc_flags = IBV_WC_EX_WITH_COMPLETION_TIMESTAMP,
    };
    if (!(hws.cq = ibv_create_cq_ex(hws.ctx, &ca))) {
        ca.wc_flags &= ~IBV_WC_EX_WITH_COMPLETION_TIMESTAMP;
        hws.cq = ibv_create_cq_ex(hws.ctx, &ca);
        if (!hws.cq) {
            return -EIO;
        }
        hws.sw = true;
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
    if (hws.sw || !hws_cycles()) {
        hws.sw = true;
        return 0;
    }
    hws_map_sample();
    return 0;
}
static struct ibv_ah *hws_ah(uint16_t lid)
{
    struct ibv_ah_attr aa = { .dlid = lid, .port_num = 1 };

    return ibv_create_ah(hws.pd, &aa);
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
static int hws_poll(uint64_t *ts, struct hws_msg *m, uint64_t timeout_ns)
{
    uint64_t end = hws_monotonic_ns() + timeout_ns;
    struct ibv_poll_cq_attr pa = {};
    for (;;) {
        int r = ibv_start_poll(hws.cq, &pa);
        if (r == ENOENT) {
            if (hws_monotonic_ns() > end) {
                return 0;
            }
            continue;
        }
        if (r) {
            return -1;
        }
        uint64_t id = hws.cq->wr_id;
        if (hws.cq->status != IBV_WC_SUCCESS) {
            ibv_end_poll(hws.cq);
            return -1;
        }
        *ts = hws.sw ? cycles() : ibv_wc_read_completion_ts(hws.cq);
        if (id >> 63) {
            ibv_end_poll(hws.cq);
            return 1;
        }
        memcpy(m, hws.buf + id * HWS_BUFSZ + HWS_GRH, sizeof(*m));
        ibv_end_poll(hws.cq);
        struct ibv_sge s = { (uintptr_t)(hws.buf + id * HWS_BUFSZ), HWS_BUFSZ, hws.mr->lkey };
        struct ibv_recv_wr w = { .wr_id = id, .sg_list = &s, .num_sge = 1 }, *bad;
        return ibv_post_recv(hws.qp, &w, &bad) ? -1 : 2;
    }
}
