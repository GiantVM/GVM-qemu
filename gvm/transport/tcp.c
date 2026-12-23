#include "qemu/osdep.h"
#include <poll.h>
#include "qemu/atomic.h"
#include "backend.h"
#include "transport.h"

static int tcp_listen_link(GvmLink *link, const GvmEndpoint *ep)
{
    link->fd = gvm_tcp_listen(ep->host, ep->port);
    return link->fd < 0 ? link->fd : 0;
}

static int tcp_open(GvmLink *link, const GvmEndpoint *ep, GvmLink *listener)
{
    int fd = listener ? gvm_tcp_accept(listener->fd) :
                        gvm_tcp_connect(ep->host, ep->port);
    uint32_t hello[] = { 0x47565431, 1, ep->local, ep->peer,
                         ep->nodes, ep->lane };
    uint32_t remote[G_N_ELEMENTS(hello)];

    if (fd < 0) {
        return fd;
    }
    if (gvm_tcp_send_frame(fd, hello, sizeof(hello), 30000) < 0 ||
        gvm_tcp_recv_frame(fd, remote, sizeof(remote), 30000) != sizeof(remote) ||
        remote[0] != hello[0] || remote[1] != hello[1] ||
        remote[2] != ep->peer || remote[3] != ep->local ||
        remote[4] != ep->nodes || remote[5] != ep->lane) {
        gvm_transport_close(fd);
        return -EPROTO;
    }
    link->fd = fd;
    return 0;
}

static int tcp_send_msg(GvmLink *link, const GvmRpcHeader *hdr, const void *data)
{
    uint8_t frame[GVM_RPC_FRAME_SIZE];

    memcpy(frame, hdr, sizeof(*hdr));
    if (hdr->data_len) {
        memcpy(frame + sizeof(*hdr), data, hdr->data_len);
    }
    return gvm_tcp_send_frame(link->fd, frame, sizeof(*hdr) + hdr->data_len,
                              30000);
}

static int tcp_recv_msg(GvmLink *link, void *frame, unsigned timeout)
{
    if (!timeout) {
        struct pollfd p = { .fd = link->fd, .events = POLLIN };
        int ret = gvm_transport_shm ? gvm_shm_wait(link->fd, 100) :
                  poll(&p, 1, 100);
        if (!ret || (!gvm_transport_shm && ret < 0 && errno == EINTR)) {
            return 0;
        }
        if (ret < 0) {
            return gvm_transport_shm ? ret : -errno;
        }
        timeout = 30000;
    }
    return gvm_tcp_recv_frame(link->fd, frame, GVM_RPC_FRAME_SIZE, timeout);
}

static void tcp_stop_link(GvmLink *link)
{
    gvm_transport_shutdown(link->fd);
}

static void tcp_close_link(GvmLink *link)
{
    gvm_transport_close(link->fd);
}

const GvmBackend gvm_tcp_backend = {
    .listen = tcp_listen_link,
    .open = tcp_open,
    .send = tcp_send_msg,
    .recv = tcp_recv_msg,
    .shutdown = tcp_stop_link,
    .close = tcp_close_link,
};
