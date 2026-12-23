#ifndef GVM_RPC_BACKEND_H
#define GVM_RPC_BACKEND_H

#include "rpc.h"

typedef struct GvmRdma GvmRdma;
typedef struct GvmLink {
    union {
        int fd;
        GvmRdma *rdma;
    };
    bool opened;
    bool failed;
    pthread_mutex_t send_lock;
    pthread_mutex_t response_lock;
    uint64_t next_seq;
} GvmLink;

typedef struct GvmEndpoint {
    const char *host;
    int port, local, peer, nodes, lane;
} GvmEndpoint;

typedef struct GvmBackend {
    int (*listen)(GvmLink *link, const GvmEndpoint *ep);
    /* A NULL listener selects the active side of a unidirectional link. */
    int (*open)(GvmLink *link, const GvmEndpoint *ep, GvmLink *listener);
    int (*send)(GvmLink *link, const GvmRpcHeader *hdr, const void *data);
    /* Zero timeout selects the interruptible request loop. */
    int (*recv)(GvmLink *link, void *frame, unsigned timeout_ms);
    void (*shutdown)(GvmLink *link);
    void (*close)(GvmLink *link);
} GvmBackend;

extern const GvmBackend gvm_tcp_backend;
extern const GvmBackend gvm_rdma_backend;
#endif
