/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Cross-host calibration only. No guest read takes this path. */
#include "qemu/osdep.h"
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include "clock.h"
#include "qemu/error-report.h"
#include "qemu/thread.h"
#include "gvm/router.h"
#include "gvm/transport/transport.h"
#ifdef CONFIG_RDMA
#include <rdma/rdma_cma.h>
#include "verbs.h"
#endif

#define CLOCK_PORT 47852
#define BURST 16
#define WINDOW 32
#define HELLO 0x47544301

/* Private channel between same-architecture owners. */
typedef struct ClockHello {
    uint32_t magic, khz, qpn, lid, software, hz_remainder;
    uint64_t epoch;
} ClockHello;

static uint32_t khz, hz_remainder;
#ifdef CONFIG_RDMA
static bool allow_ib;
#endif
static uint64_t epoch;
static QemuSemaphore ready;
static bool active;
static GvmClockApply apply_sample;

static bool transfer(int fd, void *data, size_t len, bool write_data)
{
    char *p = data;

    while (len) {
        ssize_t n = write_data ? send(fd, p, len, MSG_NOSIGNAL) :
                                 recv(fd, p, len, 0);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= n;
    }
    return true;
}

#ifdef CONFIG_RDMA
/* Only use the local IB port carrying this connection. */
static void clock_ib(int fd, ClockHello *hello)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    struct rdma_cm_id *id;
    struct ibv_port_attr port;

    if (getsockname(fd, (struct sockaddr *)&addr, &len) ||
        rdma_create_id(NULL, &id, NULL, RDMA_PS_UDP)) {
        return;
    }
    addr.sin_port = 0;
    if (!rdma_bind_addr(id, (struct sockaddr *)&addr) && id->verbs &&
        id->port_num == 1 && !ibv_query_port(id->verbs, 1, &port) &&
        port.link_layer == IBV_LINK_LAYER_INFINIBAND && port.lid &&
        !hws_setup(ibv_get_device_name(id->verbs->device))) {
        hello->lid = port.lid;
        hello->qpn = hws.qp->qp_num;
        hello->software = hws.sw;
    }
    rdma_destroy_id(id);
}
#endif

static bool handshake(int fd, bool leader, bool *ib)
{
    ClockHello self = {
        .magic = HELLO, .khz = khz, .epoch = epoch,
        .hz_remainder = hz_remainder,
    }, peer;
    int one = 1;
    struct timeval timeout = { .tv_sec = 5 };
    uint8_t ok = 0, other;

    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
#ifdef CONFIG_RDMA
    if (allow_ib) {
        clock_ib(fd, &self);
    }
#endif
    if (!transfer(fd, &self, sizeof(self), true) ||
        !transfer(fd, &peer, sizeof(peer), false) ||
        peer.magic != HELLO || peer.khz != khz ||
        peer.hz_remainder != hz_remainder) {
        return false;
    }
    if (!leader) {
        epoch = peer.epoch;
    }
#ifdef CONFIG_RDMA
    ok = self.qpn && peer.qpn && (hws.ah = hws_ah(peer.lid));
#endif
    if (!transfer(fd, &ok, 1, true) || !transfer(fd, &other, 1, false)) {
        return false;
    }
    *ib = ok && other;
#ifdef CONFIG_RDMA
    hws.rqpn = peer.qpn;
    hws.sw = self.software || peer.software;
    /* Collect a long enough baseline for NIC cycles -> local counter. */
    if (*ib && !hws.sw) {
        g_usleep(250000);
    }
#endif
    return true;
}

#ifdef CONFIG_RDMA
static uint64_t stamp(uint64_t t)
{
    return hws.sw ? t : hws_cyc_to_ns(t);
}

static int completion(uint64_t *t, struct hws_msg *m)
{
    return hws_poll(t, m, 20000000);
}

static bool reply_ib(void)
{
    for (int i = 0; i < BURST; i++) {
        struct hws_msg m;
        uint64_t t2, t3, ignored;

        if (completion(&t2, &m) != 2 || m.type != 1) {
            return false;
        }
        m.type = 2;
        t3 = gvm_clock_read();
        if (hws_send(&m, i * 2, hws.ah, hws.rqpn) ||
            completion(&ignored, &m) != 1) {
            return false;
        }
        m.type = 3;
        m.t2 = stamp(t2);
        m.t3 = hws.sw ? t3 : stamp(ignored);
        if (hws_send(&m, i * 2 + 1, hws.ah, hws.rqpn) ||
            completion(&ignored, &m) != 1) {
            return false;
        }
    }
    return true;
}
#endif

static bool reply_once(int fd, bool *ib)
{
    uint8_t cmd;

    if (!transfer(fd, &cmd, 1, false) || (cmd && !*ib)) {
        return false;
    }
    uint64_t reply[2] = { gvm_clock_read(), 0 };

#ifdef CONFIG_RDMA
    if (cmd && *ib && !hws.sw) {
        hws_map_sample();
    }
#endif
    reply[1] = gvm_clock_read();
    if (!transfer(fd, reply, sizeof(reply), true)) {
        return false;
    }
#ifdef CONFIG_RDMA
    if (cmd && *ib && !reply_ib()) {
        *ib = false;
    }
#endif
    return true;
}

static void *respond(void *opaque)
{
    int fd = GPOINTER_TO_INT(opaque);
    bool ib;

    if (!handshake(fd, true, &ib)) {
        goto out;
    }
    while (reply_once(fd, &ib)) {
        /* One request per sample, until the peer closes the link. */
    }
out:
    close(fd);
    return NULL;
}

static void *serve(void *opaque)
{
    int ls = GPOINTER_TO_INT(opaque);
    uint32_t n;
    char **ips = get_cluster_iplist(&n);
    g_autofree uint32_t *allowed = g_new0(uint32_t, n);

    for (unsigned i = 1; i < n; i++) {
        allowed[i] = inet_addr(ips[i]);
    }
    for (unsigned left = n - 1; left; ) {
        struct sockaddr_in addr;
        socklen_t size = sizeof(addr);
        int fd = accept(ls, (struct sockaddr *)&addr, &size);
        QemuThread thread;

        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (unsigned i = 1; i < n; i++) {
            if (allowed[i] && allowed[i] == addr.sin_addr.s_addr) {
                allowed[i] = 0;
                left--;
                qemu_thread_create(&thread, "gvm-clock-reply", respond,
                                   GINT_TO_POINTER(fd), QEMU_THREAD_DETACHED);
                fd = -1;
                break;
            }
        }
        if (fd >= 0) {
            close(fd);
        }
    }
    close(ls);
    return NULL;
}

#ifdef CONFIG_RDMA
static bool probe_ib(uint32_t seq, uint64_t t[4])
{
    struct hws_msg m = { .type = 1, .seq = seq };
    unsigned seen = 0;

    t[0] = gvm_clock_read();
    if (hws_send(&m, seq, hws.ah, hws.rqpn)) {
        return false;
    }
    for (int i = 0; i < 3; i++) {
        uint64_t ts;
        int kind = completion(&ts, &m);
        if (kind == 1) {
            if (!hws.sw) {
                t[0] = stamp(ts);
            }
            seen |= 1;
        } else if (kind == 2 && m.seq == seq && m.type == 2) {
            t[3] = stamp(ts);
            seen |= 2;
        } else if (kind == 2 && m.seq == seq && m.type == 3) {
            t[1] = m.t2;
            t[2] = m.t3;
            seen |= 4;
        } else {
            return false;
        }
    }
    return seen == 7;
}
#endif

static bool ping(int fd, uint8_t cmd, uint64_t t[4])
{
    t[0] = gvm_clock_read();
    if (!transfer(fd, &cmd, 1, true) ||
        !transfer(fd, t + 1, 2 * sizeof(*t), false)) {
        return false;
    }
    t[3] = gvm_clock_read();
    return true;
}

static bool measure(int fd, bool *ib, ClockPoint *p)
{
    uint64_t best = UINT64_MAX, t[4] = { 0 };

#ifdef CONFIG_RDMA
    if (*ib) {
        if (!hws.sw) {
            hws_map_sample();
        }
        if (!ping(fd, 1, t)) {
            return false;
        }
    }
#endif
    for (unsigned i = 0; i < BURST; i++) {
        uint64_t delay;

#ifdef CONFIG_RDMA
        if (*ib && !probe_ib(i, t)) {
            warn_report("GVM clock: IB exchange lost, using TCP");
            *ib = false;
            return measure(fd, ib, p);
        }
#endif
        if (!*ib && !ping(fd, 0, t)) {
            return false;
        }
        delay = (t[3] - t[0]) - (t[2] - t[1]);
        if (delay && delay < best && t[3] >= t[0] && t[2] >= t[1]) {
            p->local = t[0] + (t[3] - t[0]) / 2;
            p->remote = t[1] + (t[2] - t[1]) / 2;
            best = delay;
        }
    }
    return best != UINT64_MAX;
}

static void *calibrate(void *opaque)
{
    int fd = GPOINTER_TO_INT(opaque);
    ClockPoint points[WINDOW];
    int n = 0;
    bool started = false;
    bool ib;

    if (handshake(fd, false, &ib)) {
        for (;;) {
            GvmClockSample sample;

            if (n == WINDOW) {
                memmove(points, points + 1, (--n) * sizeof(*points));
            }
            if (!measure(fd, &ib, &points[n])) {
                break;
            }
            /* A stalled connection invalidates the previous fit. */
            if (n && points[n].local - points[n - 1].local > khz * 500ULL) {
                points[0] = points[n];
                n = 0;
            }
            if (++n >= 10 && gvm_clock_fit(points, n, epoch, &sample)) {
                int ret = apply_sample(&sample, khz);
                if (ret < 0) {
                    error_report("GVM clock update: %s", strerror(-ret));
                    break;
                }
                if (!started) {
                    started = true;
                    active = true;
                    qemu_sem_post(&ready);
                }
            } else if (!started && n == WINDOW) {
                break;
            }
            g_usleep(100000);
        }
    }
    close(fd);
    if (!started) {
        qemu_sem_post(&ready);
    } else {
        info_report("GVM clock: calibration ended, retaining last calibration");
    }
    return NULL;
}

void gvm_clock_start(unsigned node, uint64_t hz, GvmClockApply apply,
                     bool use_ib)
{
    uint32_t n;
    char **ips = get_cluster_iplist(&n);
    struct sockaddr_in addr = { .sin_family = AF_INET,
                                .sin_port = htons(CLOCK_PORT) };
    QemuThread thread;
    int one = 1, fd;

    apply_sample = apply;
#ifdef CONFIG_RDMA
    allow_ib = use_ib;
#endif
    khz = hz / 1000;
    hz_remainder = hz % 1000;
    fd = socket(AF_INET, SOCK_STREAM, 0);
    addr.sin_addr.s_addr = inet_addr(ips[0]);
    if (fd < 0 || node >= n) {
        goto fail;
    }
    if (!node) {
        GvmClockSample sample = { 0 };

        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) ||
            listen(fd, n)) {
            goto fail;
        }
        sample.local_ticks = epoch = gvm_clock_read();
        if (apply_sample(&sample, khz) < 0) {
            goto fail;
        }
        active = true;
        qemu_thread_create(&thread, "gvm-clock", serve,
                           GINT_TO_POINTER(fd), QEMU_THREAD_DETACHED);
    } else {
        struct sockaddr_in local = { .sin_family = AF_INET,
                                     .sin_addr.s_addr = inet_addr(ips[node]) };
        if (bind(fd, (struct sockaddr *)&local, sizeof(local))) {
            goto fail;
        }
        for (int i = 0; connect(fd, (struct sockaddr *)&addr, sizeof(addr)); i++) {
            if (i >= 100 || errno != ECONNREFUSED) {
                goto fail;
            }
            g_usleep(100000);
        }
        qemu_sem_init(&ready, 0);
        qemu_thread_create(&thread, "gvm-clock", calibrate,
                           GINT_TO_POINTER(fd), QEMU_THREAD_DETACHED);
        qemu_sem_wait(&ready);
        qemu_sem_destroy(&ready);
        if (!active) {
            goto fail;
        }
    }
    return;
fail:
    error_report("GVM clock: cannot establish common clock (port %d, %u kHz)",
                 CLOCK_PORT, khz);
    exit(EXIT_FAILURE);
}
