#include "qemu/osdep.h"
#include <poll.h>
#include "qemu/atomic.h"
#include "backend.h"
#include "transport.h"

#include "qemu/rcu.h"
#include "qemu/error-report.h"

#define GVM_PEERS 16
#define GVM_PENDING 1024

typedef struct GvmFrame {
    GvmRpcHeader hdr;
    uint8_t data[GVM_RPC_MAX_DATA];
} GvmFrame;

QEMU_BUILD_BUG_ON(sizeof(GvmFrame) != GVM_RPC_FRAME_SIZE);

typedef struct router_work {
    GvmRpcHeader hdr;
    void *data;
    struct router_work *next;
} router_work_t;

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t ready;
    router_work_t *head, *tail;
    unsigned queued;
    bool initialized, started, receiving;
    pthread_t thread, receiver;
} router_worker_t;

typedef struct GvmPeer {
    GvmLink tx[2], rx[2], listeners[2];
    router_worker_t worker;
} GvmPeer;

static struct {
    GvmPeer peers[GVM_PEERS];
    const GvmBackend *ops;
    int total_nodes;
    bool running;
} g_ctx;

static GvmRpcHandler g_msg_handler = NULL;
static GvmRpcHandler g_control_handler;

static int send_msg(GvmLink *link, const GvmRpcHeader *hdr, const void *data)
{
    int ret;

    if (!link->opened || hdr->data_len > GVM_RPC_MAX_DATA ||
        (hdr->data_len && !data)) {
        return -EINVAL;
    }
    pthread_mutex_lock(&link->send_lock);
    ret = link->failed ? -EIO : g_ctx.ops->send(link, hdr, data);
    if (ret < 0) {
        link->failed = true;
    }
    pthread_mutex_unlock(&link->send_lock);
    return ret;
}

static int receive(GvmLink *link, GvmFrame *frame, unsigned timeout)
{
    int n = g_ctx.ops->recv(link, frame, timeout);

    if (n <= 0) {
        return n;
    }
    if (n < sizeof(frame->hdr) || frame->hdr.data_len != n - sizeof(frame->hdr)) {
        return -EPROTO;
    }
    return n;
}

/*
 * Keep normal requests FIFO per peer, but never block control reception on
 * a model callback, BQL acquisition, or a nested RPC in that callback.
 */
static void *request_worker_func(void *arg)
{
    int peer = GPOINTER_TO_INT(arg);
    router_worker_t *worker = &g_ctx.peers[peer].worker;

    pthread_setname_np(pthread_self(), "gvm-rpc-req");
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
        g_free(work->data);
        g_free(work);
    }
    rcu_unregister_thread();
    return NULL;
}

static void *recv_thread_func(void *arg)
{
    int peer = GPOINTER_TO_INT(arg);
    GvmPeer *p = &g_ctx.peers[peer];
    router_worker_t *worker = &p->worker;
    GvmFrame frame;

    pthread_setname_np(pthread_self(), "gvm-rpc-rx");
    while (qatomic_read(&g_ctx.running)) {
        router_work_t *work;
        int n = receive(&p->rx[0], &frame, 0);

        if (n < 0) {
            if (qatomic_read(&g_ctx.running) &&
                !qatomic_read(&gvm_transport_stopping)) {
                error_report("GVM %s receive from peer %d failed (%d)",
                             gvm_transport_method(), peer, n);
                if (gvm_transport_tcp) {
                    _exit(EXIT_FAILURE);
                }
            }
            break;
        }
        if (!n || (g_control_handler &&
                   g_control_handler(peer, &frame.hdr, frame.data))) {
            continue;
        }
        work = g_new0(router_work_t, 1);
        work->hdr = frame.hdr;
        work->data = g_memdup2(frame.data, frame.hdr.data_len);
        pthread_mutex_lock(&worker->lock);
        if (worker->queued == GVM_PENDING) {
            error_report("GVM request queue exhausted for peer %d", peer);
            _exit(EXIT_FAILURE);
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
    return NULL;
}

int gvm_rpc_call(int target_id, uint16_t msg_type,
                 const void *req_data, size_t req_len,
                 void *resp_data, size_t resp_capacity, size_t *resp_len,
                 unsigned timeout_ms)
{
    GvmLink *req, *resp;
    GvmRpcHeader hdr;
    uint64_t deadline;
    int result = -EIO;

    if (target_id < 0 || target_id >= g_ctx.total_nodes ||
        req_len > GVM_RPC_MAX_DATA || (req_len && !req_data)) {
        return -EINVAL;
    }
    req = &g_ctx.peers[target_id].tx[0];
    resp = &g_ctx.peers[target_id].rx[1];
    if (!req->opened || (resp_data && !resp->opened)) {
        return -ENOTCONN;
    }
    /* Every response CQ has one consumer, including legacy callers. */
    pthread_mutex_lock(&req->response_lock);
    hdr = (GvmRpcHeader) {
        .msg_type = msg_type, .flags = resp_data ? 0 : 1,
        .data_len = req_len,
        .sequence = __sync_fetch_and_add(&req->next_seq, 1),
    };
    deadline = g_get_monotonic_time() / 1000 + timeout_ms;
    if (send_msg(req, &hdr, req_data) < 0) {
        goto out;
    }
    if (!resp_data) {
        result = 0;
        goto out;
    }
    for (;;) {
        GvmFrame reply;
        uint64_t now = g_get_monotonic_time() / 1000;
        int n;

        if (now >= deadline) {
            result = -ETIMEDOUT;
            break;
        }
        n = receive(resp, &reply, deadline - now);
        if (n < 0) {
            result = n;
            break;
        }
        /* A late response has no live waiter. Never replay the operation. */
        if (!n || reply.hdr.sequence != hdr.sequence) {
            continue;
        }
        if (reply.hdr.msg_type != msg_type || reply.hdr.data_len > resp_capacity) {
            result = -EMSGSIZE;
            break;
        }
        memcpy(resp_data, reply.data, reply.hdr.data_len);
        if (resp_len) {
            *resp_len = reply.hdr.data_len;
        }
        result = 0;
        break;
    }
out:
    pthread_mutex_unlock(&req->response_lock);
    if (gvm_transport_tcp && result < 0 && qatomic_read(&g_ctx.running) &&
        !qatomic_read(&gvm_transport_stopping)) {
        fprintf(stderr, "GVM TCP RPC failed (%d); stopping before further I/O\n", result);
        _exit(EXIT_FAILURE);
    }
    return result;
}

int gvm_rpc_send_request(int target_id, uint16_t msg_type,
                         const void *req_data, size_t req_len)
{
    return gvm_rpc_call(target_id, msg_type, req_data, req_len,
                        NULL, 0, NULL, 30000);
}

int gvm_rpc_notify(int target_id, uint16_t type, const void *data,
                   size_t len)
{
    GvmLink *conn;
    GvmRpcHeader hdr;

    if (target_id < 0 || target_id >= g_ctx.total_nodes ||
        len > GVM_RPC_MAX_DATA || (len && !data)) {
        return -EINVAL;
    }
    conn = &g_ctx.peers[target_id].tx[0];
    if (!conn->opened) {
        return -ENOTCONN;
    }
    hdr = (GvmRpcHeader) {
        .msg_type = type, .flags = 1, .data_len = len,
        .sequence = __sync_fetch_and_add(&conn->next_seq, 1),
    };
    return send_msg(conn, &hdr, data) < 0 ? -EIO : 0;
}

int gvm_rpc_send_response(int peer_id, uint16_t msg_type, uint64_t sequence,
                          const void *data, size_t len)
{
    GvmLink *conn;

    if (peer_id < 0 || peer_id >= g_ctx.total_nodes) {
        return -EINVAL;
    }
    conn = &g_ctx.peers[peer_id].tx[1];
    if (len > GVM_RPC_MAX_DATA) {
        return -EMSGSIZE;
    }

    GvmRpcHeader hdr;
    hdr.msg_type = msg_type;
    hdr.flags = 1;
    hdr.data_len = len;
    hdr.sequence = sequence;

    return send_msg(conn, &hdr, data);
}

static void close_link(GvmLink *link)
{
    if (link->opened) {
        g_ctx.ops->close(link);
        link->opened = false;
    }
}

void gvm_rpc_cleanup(void)
{
    qatomic_set(&g_ctx.running, false);
    for (int i = 0; i < g_ctx.total_nodes; i++) {
        GvmPeer *p = &g_ctx.peers[i];
        router_worker_t *w = &p->worker;

        for (int j = 0; j < 2; j++) {
            if (p->rx[j].opened) {
                g_ctx.ops->shutdown(&p->rx[j]);
            }
            if (p->tx[j].opened) {
                g_ctx.ops->shutdown(&p->tx[j]);
            }
        }
        if (w->initialized) {
            pthread_mutex_lock(&w->lock);
            pthread_cond_broadcast(&w->ready);
            pthread_mutex_unlock(&w->lock);
        }
    }
    /* Workers can issue RPCs to other peers. Join all before freeing links. */
    for (int i = 0; i < g_ctx.total_nodes; i++) {
        router_worker_t *w = &g_ctx.peers[i].worker;

        if (w->receiving) {
            pthread_join(w->receiver, NULL);
        }
        if (w->started) {
            pthread_join(w->thread, NULL);
        }
        while (w->head) {
            router_work_t *work = w->head;
            w->head = work->next;
            g_free(work->data);
            g_free(work);
        }
        if (w->initialized) {
            pthread_cond_destroy(&w->ready);
            pthread_mutex_destroy(&w->lock);
        }
    }
    for (int i = 0; i < g_ctx.total_nodes; i++) {
        GvmPeer *p = &g_ctx.peers[i];

        for (int j = 0; j < 2; j++) {
            if (p->tx[j].opened) {
                pthread_mutex_destroy(&p->tx[j].send_lock);
                pthread_mutex_destroy(&p->tx[j].response_lock);
            }
            close_link(&p->tx[j]);
            close_link(&p->rx[j]);
            close_link(&p->listeners[j]);
        }
    }
    memset(&g_ctx, 0, sizeof(g_ctx));
}

int gvm_rpc_init(int local, int nodes, char **hosts, int base)
{
    int ret;
    GvmEndpoint ep = { .local = local, .nodes = nodes };

    if (nodes < 2 || nodes > GVM_PEERS || local < 0 || local >= nodes ||
        base < 1 || base > 65536 - 2 * nodes * nodes) {
        return -EINVAL;
    }
    g_ctx.ops = &gvm_tcp_backend;
    if (!gvm_transport_tcp) {
#ifdef CONFIG_RDMA
        g_ctx.ops = &gvm_rdma_backend;
#else
        return -EOPNOTSUPP;
#endif
    }
    g_ctx.total_nodes = nodes;
    for (int i = 0; i < nodes; i++) {
        if (i == local) {
            continue;
        }
        for (int j = 0; j < 2; j++) {
            GvmLink *link = &g_ctx.peers[i].listeners[j];

            ep.host = hosts[local];
            ep.peer = i;
            ep.lane = j;
            ep.port = base + 2 * (i * nodes + local) + j;
            ret = g_ctx.ops->listen(link, &ep);
            if (ret < 0) {
                goto fail;
            }
            link->opened = true;
        }
    }
    /* Lower ID connects first. Lane 0 carries requests, lane 1 replies. */
    for (int i = 0; i < nodes; i++) {
        GvmPeer *p = &g_ctx.peers[i];

        if (i == local) {
            continue;
        }
        for (int step = 0; step < 2; step++) {
            bool tx = (local < i) == (step == 0);

            for (int j = 0; j < 2; j++) {
                GvmLink *link = tx ? &p->tx[j] : &p->rx[j];

                ep.host = hosts[i];
                ep.peer = i;
                ep.lane = j;
                ep.port = base + 2 * (local * nodes + i) + j;
                ret = g_ctx.ops->open(link, &ep, tx ? NULL : &p->listeners[j]);
                if (ret < 0) {
                    goto fail;
                }
                link->opened = true;
                if (tx) {
                    link->next_seq = 1;
                    pthread_mutex_init(&link->send_lock, NULL);
                    pthread_mutex_init(&link->response_lock, NULL);
                } else {
                    close_link(&p->listeners[j]);
                }
            }
        }
    }
    qatomic_set(&g_ctx.running, true);
    for (int i = 0; i < nodes; i++) {
        router_worker_t *w = &g_ctx.peers[i].worker;

        if (i == local) {
            continue;
        }
        pthread_mutex_init(&w->lock, NULL);
        pthread_cond_init(&w->ready, NULL);
        w->initialized = true;
        ret = -pthread_create(&w->thread, NULL, request_worker_func,
                              GINT_TO_POINTER(i));
        if (ret < 0) {
            goto fail;
        }
        w->started = true;
        ret = -pthread_create(&w->receiver, NULL, recv_thread_func,
                              GINT_TO_POINTER(i));
        if (ret < 0) {
            goto fail;
        }
        w->receiving = true;
    }
    return 0;
fail:
    error_report("GVM RPC initialization failed for peer %d lane %d: %s",
                 ep.peer, ep.lane, strerror(-ret));
    gvm_rpc_cleanup();
    return ret;
}

void gvm_rpc_set_handler(GvmRpcHandler handler)
{
    g_msg_handler = handler;
}
void gvm_rpc_set_control_handler(GvmRpcHandler handler)
{
    g_control_handler = handler;
}
