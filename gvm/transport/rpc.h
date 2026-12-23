#ifndef GVM_RPC_H
#define GVM_RPC_H

#define GVM_RPC_FRAME_SIZE 4096

typedef struct GvmRpcHeader {
    uint16_t msg_type;
    uint16_t flags;
    uint32_t data_len;
    uint64_t sequence;
} GvmRpcHeader;

#define GVM_RPC_MAX_DATA (GVM_RPC_FRAME_SIZE - sizeof(GvmRpcHeader))

int gvm_rpc_init(int local_id, int total_nodes, char **hosts, int base_port);

int gvm_rpc_send_request(int target_id, uint16_t msg_type,
                         const void *req_data, size_t req_len);

/* Bounded, serialized RPC. Timeout means outcome unknown; never retry I/O. */
int gvm_rpc_call(int target_id, uint16_t msg_type,
                 const void *req_data, size_t req_len,
                 void *resp_data, size_t resp_capacity, size_t *resp_len,
                 unsigned timeout_ms);

/* One-way control messages bypass the ordinary response-CQ lock. */
int gvm_rpc_notify(int target_id, uint16_t type, const void *data,
                   size_t len);

int gvm_rpc_send_response(int peer_id, uint16_t msg_type, uint64_t sequence,
                          const void *data, size_t len);

typedef int (*GvmRpcHandler)(int peer_id, GvmRpcHeader *hdr, void *data);

void gvm_rpc_set_handler(GvmRpcHandler handler);
/* Return 1 for a consumed control message. Must not acquire the BQL or RPC. */
void gvm_rpc_set_control_handler(GvmRpcHandler handler);

/* Runtime receive policy; enabling requires healthy pre-created channels. */
bool gvm_rpc_get_recv_cq_events(void);
int gvm_rpc_set_recv_cq_events(bool enabled);

/* Bounded synchronous CQ polling policy, 0..20000 ns, default zero. */
uint64_t gvm_rpc_get_rpc_spin_ns(void);
int gvm_rpc_set_rpc_spin_ns(uint64_t budget);

void gvm_rpc_cleanup(void);

#endif
