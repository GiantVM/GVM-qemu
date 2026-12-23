#include "qemu/osdep.h"
#include "gvm/topology.h"
#include "qemu/error-report.h"
#include "hw/core/cpu.h"
#include "gvm/router.h"
#include "hw/boards.h"
#include "gvm/messages.h"
#include "gvm/transport/transport.h"
#include "gvm/device/private-io.h"
#include "hw/pci/distributed-device.h"
#include "sysemu/kvm.h"
#include "qemu/main-loop.h"

typedef struct DDevDirectoryRequest {
    uint32_t offset, size;
} DDevDirectoryRequest;
typedef struct DDevDirectoryResponse {
    int32_t status;
    uint32_t size;
    uint8_t data[DDEV_DIRECTORY_CHUNK];
} DDevDirectoryResponse;

typedef struct DDevDirectoryUpdate {
    uint64_t serial;
    uint32_t device_id, size;
    uint8_t data[DDEV_DIRECTORY_UPDATE_SIZE];
} DDevDirectoryUpdate;

typedef struct DDevDirectoryAck {
    uint64_t serial;
    int32_t status;
    uint32_t reserved;
} DDevDirectoryAck;

static int ddev_notify(unsigned peer, uint16_t type, const void *payload,
                        size_t size)
{
    uint8_t data[GVM_RPC_MAX_DATA];
    int32_t cpu = CPU_INDEX_ANY;

    if (size > sizeof(data) - sizeof(cpu)) {
        return -EMSGSIZE;
    }
    memcpy(data, &cpu, sizeof(cpu));
    memcpy(data + sizeof(cpu), payload, size);
    return gvm_rpc_notify(peer, type, data, size + sizeof(cpu));
}

/* Startup-only rendezvous, before either peer connects its private I/O lane. */
static unsigned private_io_ready_mask;

int gvm_private_io_listeners_ready(unsigned local, unsigned nodes)
{
    uint32_t version = 1;
    unsigned peers;
    int64_t deadline = g_get_monotonic_time() + 30 * G_USEC_PER_SEC;

    if (!nodes || nodes > 31 || local >= nodes) {
        return -EINVAL;
    }
    peers = ((1U << nodes) - 1) & ~(1U << local);
    for (unsigned peer = 0; peer < nodes; peer++) {
        if (peer != local) {
            int ret = ddev_notify(peer, GVM_PRIVATE_IO_READY,
                                  &version, sizeof(version));
            if (ret < 0) {
                return ret;
            }
        }
    }
    while ((qatomic_read(&private_io_ready_mask) & peers) != peers) {
        if (g_get_monotonic_time() >= deadline) {
            return -ETIMEDOUT;
        }
        g_usleep(1000);
    }
    return 0;
}

/* Runs directly in the CQ receive thread, never under the BQL. */
int gvm_device_control(int peer, GvmRpcHeader *hdr,
                                    void *data)
{
    uint8_t *payload = data;
    if (hdr->msg_type == GVM_PRIVATE_IO_READY) {
        uint32_t version;
        if (peer < 0 || peer >= 31 || hdr->flags != 1 ||
            hdr->data_len != sizeof(int32_t) + sizeof(version)) {
            error_report("GVM private I/O: malformed listener-ready message");
            exit(EXIT_FAILURE);
        }
        memcpy(&version, payload + sizeof(int32_t), sizeof(version));
        if (version != 1) {
            error_report("GVM private I/O: incompatible listener-ready version");
            exit(EXIT_FAILURE);
        }
        qatomic_or(&private_io_ready_mask, 1U << peer);
        return 1;
    }
    if (hdr->msg_type != DDEV_DIRECTORY_UPDATE &&
        hdr->msg_type != DDEV_DIRECTORY_ACK) {
        return 0;
    }
    if (!ddev_pci_enabled() || hdr->flags != 1 ||
        hdr->data_len < sizeof(int32_t)) {
        error_report("Distributed device PCI: malformed directory control message");
        exit(EXIT_FAILURE);
    }
    payload += sizeof(int32_t);
    if (hdr->msg_type == DDEV_DIRECTORY_UPDATE) {
        DDevDirectoryUpdate update;
        DDevDirectoryAck ack = { 0 };
        if (hdr->data_len != sizeof(int32_t) + sizeof(update)) {
            error_report("Distributed device PCI: malformed directory update");
            exit(EXIT_FAILURE);
        }
        memcpy(&update, payload, sizeof(update));
        ack.serial = update.serial;
        ack.status = ddev_pci_directory_update_dispatch(peer, update.device_id,
                                                       update.data,
                                                       update.size);
        if (ddev_notify(peer, DDEV_DIRECTORY_ACK, &ack, sizeof(ack)) < 0) {
            error_report("Distributed device PCI: directory acknowledgement failed");
            exit(EXIT_FAILURE);
        }
    } else {
        DDevDirectoryAck ack;
        if (hdr->data_len != sizeof(int32_t) + sizeof(ack)) {
            error_report("Distributed device PCI: malformed directory acknowledgement");
            exit(EXIT_FAILURE);
        }
        memcpy(&ack, payload, sizeof(ack));
        ddev_pci_directory_ack_dispatch(peer, ack.serial, ack.status);
    }
    return 1;
}

int ddev_pci_directory_push(unsigned peer, uint64_t serial, unsigned device_id,
                            const void *data, unsigned size)
{
    DDevDirectoryUpdate update = {
        .serial = serial, .device_id = device_id, .size = size,
    };
    if (size != sizeof(update.data)) {
        return -EINVAL;
    }
    memcpy(update.data, data, size);
    return ddev_notify(peer, DDEV_DIRECTORY_UPDATE, &update, sizeof(update));
}

/* Legacy userspace MSI routing accepts physical xAPIC destinations. */
static int msi_owner(MachineState *ms, MSIMessage msg)
{
    CPUState *cpu = cpu_by_arch_id((msg.address >> 12) & 0xff);

    if (!cpu || (unsigned)cpu->cpu_index >= ms->smp.cpus) {
        return -1;
    }
    return gvm_cpu_owner(ms, cpu->cpu_index);
}

int gvm_device_receive(int peer_id, GvmRpcHeader *hdr,
                       uint8_t *ptr, int cpu_index)
{
    switch (hdr->msg_type) {
    case DDEV_PCI: {
        DDevPCIRequest request;
        DDevPCIResponse response = { .status = -EINVAL };
        if (hdr->data_len == sizeof(int32_t) + sizeof(request)) {
            memcpy(&request, ptr, sizeof(request));
            if (request.operation != DDEV_PCI_BRIDGE_WRITE || peer_id == 0) {
                ddev_pci_dispatch(&request, &response);
            }
        }
        gvm_rpc_send_response(peer_id, DDEV_PCI, hdr->sequence,
                                  &response, sizeof(response));
        break;
    }
    case DDEV_DIRECTORY: {
        DDevDirectoryRequest request;
        DDevDirectoryResponse response = { .status = -EINVAL };
        if (hdr->data_len == sizeof(int32_t) + sizeof(request)) {
            memcpy(&request, ptr, sizeof(request));
            ddev_pci_directory_dispatch(request.offset, response.data,
                                         request.size, &response.status);
            if (!response.status) {
                response.size = request.size;
            }
        }
        gvm_rpc_send_response(peer_id, DDEV_DIRECTORY, hdr->sequence,
                                  &response, offsetof(DDevDirectoryResponse, data) +
                                  response.size);
        break;
    }
    case DDEV_INTX: {
        DDevPCIRequest request;
        if (hdr->data_len == sizeof(int32_t) + sizeof(request) &&
            MACHINE(qdev_get_machine())->local_cpu_start_index == 0) {
            memcpy(&request, ptr, sizeof(request));
            if (request.device_id / 64 == peer_id) {
                ddev_pci_intx_dispatch(&request);
            }
        }
        break;
    }
    case DDEV_MSI: {
        MSIMessage message;
        int32_t status = -EINVAL;
        MachineState *ms = MACHINE(qdev_get_machine());
        if (hdr->data_len == sizeof(int32_t) + sizeof(message)) {
            memcpy(&message, ptr, sizeof(message));
            if (!(message.address & 4) && !(message.data & 0x700) &&
                msi_owner(ms, message) == gvm_node_id(ms)) {
                status = ddev_pci_inject_msi(message);
            }
        }
        if (!hdr->flags) {
            gvm_rpc_send_response(peer_id, DDEV_MSI, hdr->sequence,
                                      &status, sizeof(status));
        }
        break;
    }
    default:
        return -EINVAL;
    }
    return 0;
}

/* Separate request and response QPs allow the peer handler to progress.
 * Drop the BQL before waiting for any owner to acquire its BQL.
 */
static int ddev_rpc(int owner, uint16_t type, const void *payload, size_t size,
                    void *response, size_t capacity, size_t *length)
{
    uint8_t data[GVM_RPC_MAX_DATA];
    int32_t cpu = CPU_INDEX_ANY;
    bool locked = bql_locked();
    int result;

    if (size > sizeof(data) - sizeof(cpu)) {
        return -EMSGSIZE;
    }
    memcpy(data, &cpu, sizeof(cpu));
    memcpy(data + sizeof(cpu), payload, size);
    if (locked) {
        bql_unlock();
    }
    result = gvm_rpc_call(owner, type, data, size + sizeof(cpu),
                              response, capacity, length, 30000);
    if (locked) {
        bql_lock();
    }
    return result;
}

int ddev_pci_rpc(int owner, const DDevPCIRequest *req, DDevPCIResponse *resp)
{
    size_t length = 0;
    int result = ddev_rpc(owner, DDEV_PCI, req, sizeof(*req), resp,
                          sizeof(*resp), &length);
    return result < 0 ? result : length == sizeof(*resp) ? 0 : -EPROTO;
}

int ddev_pci_directory_rpc(int owner, uint32_t offset, void *buffer, uint32_t size)
{
    uint8_t *out = buffer;
    while (size) {
        DDevDirectoryRequest req = { offset, MIN(size, DDEV_DIRECTORY_CHUNK) };
        DDevDirectoryResponse resp;
        size_t length = 0;
        int result = ddev_rpc(owner, DDEV_DIRECTORY, &req, sizeof(req),
                              &resp, sizeof(resp), &length);
        if (result < 0) {
            return result;
        }
        if (length < offsetof(DDevDirectoryResponse, data) || resp.status ||
            resp.size != req.size ||
            length != offsetof(DDevDirectoryResponse, data) + resp.size) {
            return -EPROTO;
        }
        memcpy(out, resp.data, resp.size);
        out += resp.size;
        offset += resp.size;
        size -= resp.size;
    }
    return 0;
}

static void ddev_send_intx(void *opaque)
{
    DDevPCIRequest *req = opaque;
    ddev_rpc(0, DDEV_INTX, req, sizeof(*req), NULL, 0, NULL);
    g_free(req);
}

void ddev_pci_intx_notify(const DDevPCIRequest *req)
{
    /* Do not send while the owner's PCI/BQL callback is active. */
    aio_bh_schedule_oneshot(qemu_get_aio_context(), ddev_send_intx,
                            g_memdup2(req, sizeof(*req)));
}

static void ddev_send_msi(void *opaque)
{
    MSIMessage *msg = opaque;
    MachineState *ms = MACHINE(qdev_get_machine());
    int owner = msi_owner(ms, *msg);
    int32_t status;
    size_t length = 0;
    int result = owner < 0 ? -EINVAL :
        ddev_rpc(owner, DDEV_MSI, msg, sizeof(*msg), &status,
                 sizeof(status), &length);
    g_free(msg);
    if (result < 0 || length != sizeof(status) || status < 0) {
        error_report("GVM: remote MSI delivery failed");
        exit(EXIT_FAILURE);
    }
}

bool ddev_pci_forward_msi(MSIMessage msg, int *status)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    int owner;
    if (!ddev_pci_userspace_msi()) {
        return false;
    }
    /* Initial routing contract: physical, fixed, xAPIC destinations. */
    if ((msg.address & 4) || (msg.address >> 32) || (msg.data & 0x700)) {
        *status = -EOPNOTSUPP;
        return true;
    }
    owner = msi_owner(ms, msg);
    if (owner < 0) {
        *status = -EINVAL;
        return true;
    }
    if (owner == gvm_node_id(ms)) {
        return false;
    }
    /* Queue after the model callback; simultaneous cross-owner MMIO must
     * not recurse into a response QP already owned by another vCPU. */
    aio_bh_schedule_oneshot(qemu_get_aio_context(), ddev_send_msi,
                            g_memdup2(&msg, sizeof(msg)));
    *status = 0;
    return true;
}
