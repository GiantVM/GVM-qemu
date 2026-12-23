#include "qemu/osdep.h"
#include <poll.h>
#include "qemu/atomic.h"
#include "backend.h"
#include "transport.h"

#include "qemu/processor.h"
#include <rdma/rdma_cma.h>
#include <infiniband/verbs.h>
#include <arpa/inet.h>

#define RDMA_BUFFER_COUNT 1024

struct GvmRdma {
    struct rdma_event_channel *channel;
    struct rdma_cm_id *id;
    struct ibv_pd *pd;
    struct ibv_cq *cq;
    struct ibv_comp_channel *cq_channel;
    struct ibv_mr *mr;
    uint8_t *buffer;
    bool cq_wait_enabled, cq_armed, stopped;
};

static bool events_enabled;
static bool events_unavailable;
static uint32_t spin_ns;

bool gvm_rpc_get_recv_cq_events(void)
{
    return qatomic_read(&events_enabled) && !qatomic_read(&events_unavailable);
}

int gvm_rpc_set_recv_cq_events(bool enabled)
{
    if (enabled && (gvm_transport_tcp || qatomic_read(&events_unavailable) ||
        g_strcmp0(getenv("GVM_DDEV_RDMA_RECV_CQ_EVENTS"), "1"))) {
        return -ENOTSUP;
    }
    qatomic_set(&events_enabled, enabled);
    return 0;
}

/* A live policy change affects new waits, never CQ ownership or DMA state. */
uint64_t gvm_rpc_get_rpc_spin_ns(void)
{
    return qatomic_read(&spin_ns);
}

int gvm_rpc_set_rpc_spin_ns(uint64_t budget)
{
    if (budget > 20000) {
        return -EINVAL;
    }
    qatomic_set(&spin_ns, (uint32_t)budget);
    return 0;
}

typedef struct RdmaRpcWait {
    uint64_t start_ns;
    uint32_t budget_ns;
    bool started;
} RdmaRpcWait;

static RdmaRpcWait rdma_rpc_wait_init(void)
{
    return (RdmaRpcWait) {
        .budget_ns = qatomic_read(&spin_ns),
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


static int cm_wait(GvmRdma *c, enum rdma_cm_event_type expected,
                   struct rdma_cm_id **child)
{
    struct pollfd p = { .fd = c->channel->fd, .events = POLLIN };
    struct rdma_cm_event *event;
    int ret;

    do {
        ret = poll(&p, 1, 30000);
    } while (ret < 0 && errno == EINTR);
    if (ret <= 0) {
        return ret ? -errno : -ETIMEDOUT;
    }
    if (rdma_get_cm_event(c->channel, &event)) {
        return -errno;
    }
    ret = event->event == expected && !event->status ? 0 : -ECONNREFUSED;
    if (!ret && child) {
        *child = event->id;
    }
    rdma_ack_cm_event(event);
    return ret;
}

static void rdma_close_link(GvmLink *link)
{
    GvmRdma *c = link->rdma;

    if (c->id && c->id->qp) {
        rdma_destroy_qp(c->id);
    }
    if (c->mr) {
        ibv_dereg_mr(c->mr);
    }
    g_free(c->buffer);
    if (c->cq_channel) {
        struct ibv_cq *cq;
        void *ctx;

        for (;;) {
            if (!ibv_get_cq_event(c->cq_channel, &cq, &ctx)) {
                ibv_ack_cq_events(cq, 1);
            } else if (errno != EINTR) {
                break;
            }
        }
    }
    if (c->cq) {
        ibv_destroy_cq(c->cq);
    }
    if (c->cq_channel) {
        ibv_destroy_comp_channel(c->cq_channel);
    }
    if (c->pd) {
        ibv_dealloc_pd(c->pd);
    }
    if (c->id) {
        rdma_destroy_id(c->id);
    }
    if (c->channel) {
        rdma_destroy_event_channel(c->channel);
    }
    g_free(c);
    link->rdma = NULL;
}

static int rdma_endpoint(GvmRdma *c, const GvmEndpoint *ep, bool listen)
{
    struct sockaddr_in addr = { .sin_family = AF_INET,
                                .sin_port = htons(ep->port) };
    int ret;

    if (inet_pton(AF_INET, ep->host, &addr.sin_addr) != 1) {
        return -EINVAL;
    }
    c->channel = rdma_create_event_channel();
    if (!c->channel || rdma_create_id(c->channel, &c->id, NULL, RDMA_PS_TCP)) {
        return -errno;
    }
    if (listen) {
        if (rdma_bind_addr(c->id, (struct sockaddr *)&addr) ||
            rdma_listen(c->id, 1)) {
            return -errno;
        }
        return 0;
    }
    if (rdma_resolve_addr(c->id, NULL, (struct sockaddr *)&addr, 5000)) {
        return -errno;
    }
    ret = cm_wait(c, RDMA_CM_EVENT_ADDR_RESOLVED, NULL);
    if (ret < 0) {
        return ret;
    }
    if (rdma_resolve_route(c->id, 5000)) {
        return -errno;
    }
    return cm_wait(c, RDMA_CM_EVENT_ROUTE_RESOLVED, NULL);
}

static int rdma_listen_link(GvmLink *link, const GvmEndpoint *ep)
{
    int ret;

    link->rdma = g_new0(GvmRdma, 1);
    ret = rdma_endpoint(link->rdma, ep, true);
    if (ret < 0) {
        rdma_close_link(link);
    }
    return ret;
}

static int post_recv(GvmRdma *c, unsigned index)
{
    struct ibv_sge sge = {
        .addr = (uintptr_t)(c->buffer + index * GVM_RPC_FRAME_SIZE),
        .length = GVM_RPC_FRAME_SIZE,
        .lkey = c->mr->lkey,
    };
    struct ibv_recv_wr wr = { .wr_id = index, .sg_list = &sge, .num_sge = 1 };
    struct ibv_recv_wr *bad;

    return ibv_post_recv(c->id->qp, &wr, &bad) ? -EIO : 0;
}

static int setup_qp(GvmRdma *c, bool rx, bool requests)
{
    struct ibv_context *verbs = c->id->verbs;
    int count = rx ? RDMA_BUFFER_COUNT : 1;
    size_t size = count * GVM_RPC_FRAME_SIZE;
    struct ibv_qp_init_attr attr = {
        .qp_type = IBV_QPT_RC,
        .cap = { .max_recv_wr = count, .max_send_wr = 1,
                 .max_recv_sge = 1, .max_send_sge = 1 },
    };

    if (rx && requests &&
        !g_strcmp0(getenv("GVM_DDEV_RDMA_RECV_CQ_EVENTS"), "1")) {
        c->cq_channel = ibv_create_comp_channel(verbs);
        if (c->cq_channel) {
            int fd = c->cq_channel->fd;
            int flags = fcntl(fd, F_GETFL);

            if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
                ibv_destroy_comp_channel(c->cq_channel);
                c->cq_channel = NULL;
            }
        }
        c->cq_wait_enabled = c->cq_channel != NULL;
        if (!c->cq_wait_enabled) {
            qatomic_set(&events_unavailable, true);
        }
        qatomic_set(&events_enabled, true);
    }
    c->pd = ibv_alloc_pd(verbs);
    c->cq = ibv_create_cq(verbs, 2 * count, NULL, c->cq_channel, 0);
    attr.send_cq = attr.recv_cq = c->cq;
    if (!c->pd || !c->cq || rdma_create_qp(c->id, c->pd, &attr)) {
        return -EIO;
    }
    /* One serialized send or a ring of posted receives, never both. */
    c->buffer = g_malloc(size);
    c->mr = ibv_reg_mr(c->pd, c->buffer, size, IBV_ACCESS_LOCAL_WRITE);
    if (!c->mr) {
        return -ENOMEM;
    }
    for (int i = 0; rx && i < count; i++) {
        if (post_recv(c, i)) {
            return -EIO;
        }
    }
    return 0;
}

static int rdma_open_once(GvmRdma *c, const GvmEndpoint *ep, GvmLink *listener)
{
    struct rdma_conn_param params = {
        .responder_resources = 1, .initiator_depth = 1,
        .retry_count = 7, .rnr_retry_count = 7,
    };
    int ret;

    if (listener) {
        GvmRdma *server = listener->rdma;

        ret = cm_wait(server, RDMA_CM_EVENT_CONNECT_REQUEST, &c->id);
        if (!ret) {
            /* Each listener accepts one child, which inherits its channel. */
            rdma_destroy_id(server->id);
            server->id = NULL;
            c->channel = server->channel;
            server->channel = NULL;
        }
    } else {
        ret = rdma_endpoint(c, ep, false);
    }
    if (ret < 0) {
        return ret;
    }
    ret = setup_qp(c, listener != NULL, ep->lane == 0);
    if (ret < 0) {
        return ret;
    }
    if (listener ? rdma_accept(c->id, &params) : rdma_connect(c->id, &params)) {
        return -errno;
    }
    return cm_wait(c, RDMA_CM_EVENT_ESTABLISHED, NULL);
}

static int rdma_open_link(GvmLink *link, const GvmEndpoint *ep, GvmLink *listener)
{
    int64_t deadline = g_get_monotonic_time() + 30000000;
    int ret;

    do {
        link->rdma = g_new0(GvmRdma, 1);
        ret = rdma_open_once(link->rdma, ep, listener);
        if (!ret) {
            return 0;
        }
        rdma_close_link(link);
        if (listener || ret != -ECONNREFUSED) {
            break;
        }
        g_usleep(200000);
    } while (g_get_monotonic_time() < deadline);
    return ret;
}

static int wait_completion(GvmRdma *c, struct ibv_wc *wc, unsigned timeout)
{
    RdmaRpcWait wait = rdma_rpc_wait_init();
    int64_t deadline = g_get_monotonic_time() + (int64_t)timeout * 1000;

    while (!qatomic_read(&c->stopped)) {
        int n = ibv_poll_cq(c->cq, 1, wc);

        if (n) {
            return n < 0 || wc->status != IBV_WC_SUCCESS ? -EIO : 1;
        }
        if (g_get_monotonic_time() >= deadline) {
            return -ETIMEDOUT;
        }
        rdma_rpc_wait_pause(&wait);
    }
    return -ESHUTDOWN;
}

static int rdma_send_frame(GvmLink *link, const GvmRpcHeader *hdr,
                           const void *data)
{
    GvmRdma *c = link->rdma;
    struct ibv_sge sge = {
        .addr = (uintptr_t)c->buffer,
        .length = sizeof(*hdr) + hdr->data_len,
        .lkey = c->mr->lkey,
    };
    struct ibv_send_wr wr = {
        .sg_list = &sge, .num_sge = 1, .opcode = IBV_WR_SEND,
        .send_flags = IBV_SEND_SIGNALED,
    };
    struct ibv_send_wr *bad;
    struct ibv_wc wc;

    memcpy(c->buffer, hdr, sizeof(*hdr));
    if (hdr->data_len) {
        memcpy(c->buffer + sizeof(*hdr), data, hdr->data_len);
    }
    if (ibv_post_send(c->id->qp, &wr, &bad)) {
        return -EIO;
    }
    return wait_completion(c, &wc, 5000);
}

/* Arm before draining. Only the request receiver consumes CQ events. */
static int rdma_recv_completion(GvmRdma *conn, struct ibv_wc *wc)
{
    while (!qatomic_read(&conn->stopped)) {
        int n;
        bool wait_events = qatomic_read(&events_enabled) &&
                           qatomic_read(&conn->cq_wait_enabled);

        if (wait_events && !conn->cq_armed) {
            if (ibv_req_notify_cq(conn->cq, 0)) {
                fprintf(stderr, "[RDMA] CQ notify failed; using polling\n");
                qatomic_set(&events_unavailable, true);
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

        struct pollfd fd = {
            .fd = conn->cq_channel->fd, .events = POLLIN,
        };
        int ret = poll(&fd, 1, 100);

        if (ret < 0 && errno == EINTR) {
            continue;
        }
        if (ret < 0 || (fd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            fprintf(stderr, "[RDMA] CQ event wait failed; using polling\n");
            qatomic_set(&events_unavailable, true);
            qatomic_set(&conn->cq_wait_enabled, false);
            continue;
        }
        if (fd.revents & POLLIN) {
            struct ibv_cq *cq;
            void *context;

            if (ibv_get_cq_event(conn->cq_channel, &cq, &context)) {
                if (errno != EAGAIN && errno != EINTR) {
                    fprintf(stderr, "[RDMA] CQ event read failed; using polling\n");
                    qatomic_set(&events_unavailable, true);
                    qatomic_set(&conn->cq_wait_enabled, false);
                }
                continue;
            }
            ibv_ack_cq_events(cq, 1);
            if (cq != conn->cq) {
                fprintf(stderr, "[RDMA] unexpected CQ event; using polling\n");
                qatomic_set(&events_unavailable, true);
                qatomic_set(&conn->cq_wait_enabled, false);
                continue;
            }
            conn->cq_armed = false;
        }
    }
    return 0;
}

static int rdma_recv_frame(GvmLink *link, void *frame, unsigned timeout)
{
    GvmRdma *c = link->rdma;
    struct ibv_wc wc;
    int n = timeout ? wait_completion(c, &wc, timeout) :
                      rdma_recv_completion(c, &wc);

    if (n <= 0) {
        return n;
    }
    if (wc.status != IBV_WC_SUCCESS || wc.opcode != IBV_WC_RECV ||
        wc.wr_id >= RDMA_BUFFER_COUNT || wc.byte_len > GVM_RPC_FRAME_SIZE) {
        return -EIO;
    }
    memcpy(frame, c->buffer + wc.wr_id * GVM_RPC_FRAME_SIZE, wc.byte_len);
    if (post_recv(c, wc.wr_id)) {
        return -EIO;
    }
    return wc.byte_len;
}

static void rdma_stop_link(GvmLink *link)
{
    qatomic_set(&link->rdma->stopped, true);
}

const GvmBackend gvm_rdma_backend = {
    .listen = rdma_listen_link,
    .open = rdma_open_link,
    .send = rdma_send_frame,
    .recv = rdma_recv_frame,
    .shutdown = rdma_stop_link,
    .close = rdma_close_link,
};
