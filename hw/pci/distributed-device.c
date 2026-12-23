/*
 * Distributed devices: owner-based PCI aggregation over the GVM RDMA router.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/cutils.h"
#include "qemu/atomic.h"
#include "qemu/rcu.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/bswap.h"
#include "qapi/error.h"
#include "qapi/qmp/qdict.h"
#include "exec/address-spaces.h"
#include "hw/boards.h"
#include "hw/pci/distributed-device.h"
#include "hw/pci/pci_bridge.h"
#include "hw/pci/pci_bus.h"
#include "hw/pci/pci_host.h"
#include "hw/pci/pcie_host.h"
#include "pci-internal.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "interrupt-router.h"
#include "migration/rdma-gvm.h"
#include "migration/gvm-transport.h"
#include <linux/kvm.h>

#define TYPE_DDEV_REMOTE_PCI "ddev-remote-pci"
#define DDEV_MAX_DEVICES 64
#define DDEV_MAX_NODES DDEV_IOMMU_MAX_NODES
#define DDEV_DIRECTORY_MAGIC 0x4c4f4f4d50434931ULL
#define DDEV_DIRECTORY_VERSION 4

typedef struct DDevBAR {
    uint64_t address;
    uint64_t size;
    uint32_t type;
    uint32_t reserved;
} DDevBAR;

typedef struct DDevPCIDescriptor {
    uint64_t sequence;
    uint32_t generation;
    uint16_t bdf;
    uint16_t config_size;
    int32_t numa_node;
    uint32_t cap_present;
    DDevBAR bars[PCI_NUM_REGIONS];
    uint8_t config[PCIE_CONFIG_SPACE_SIZE];
    char bus_name[64];
} DDevPCIDescriptor;

typedef struct DDevPCINode {
    uint64_t magic;
    uint32_t version;
    uint32_t ready;
    uint32_t count;
    uint32_t reserved;
    uint64_t heartbeat;
    DDevPCIDescriptor devices[DDEV_MAX_DEVICES];
} DDevPCINode;

typedef struct DDevRemotePCI {
    PCIDevice parent_obj;
    uint32_t device_id;
    uint32_t generation;
    MemoryRegion bars[PCI_NUM_REGIONS];
    struct {
        struct DDevRemotePCI *device;
        unsigned bar;
    } bar_context[PCI_NUM_REGIONS];
} DDevRemotePCI;

static DDevPCINode *directory;
/* Incoming publication has its own lock: the CQ receiver never needs BQL. */
static DDevPCINode *incoming_directory;
static bool incoming_valid[DDEV_MAX_NODES][DDEV_MAX_DEVICES];
static QemuMutex directory_lock;
static QemuCond directory_changed;
static uint64_t publication_serial;
static uint64_t expected_ack[DDEV_MAX_NODES], received_ack[DDEV_MAX_NODES];
static int ack_status[DDEV_MAX_NODES];
static bool directory_control_active;
static uint64_t directory_epoch, applied_directory_epoch;
static void publish_directory_update(unsigned index);
static void snapshot(DDevPCIDescriptor *src, DDevPCIDescriptor *dst);

static PCIDevice *owned[DDEV_MAX_DEVICES];
static uint32_t owned_generation[DDEV_MAX_DEVICES];
static unsigned owned_reset_depth[DDEV_MAX_DEVICES];
static PCIBus *root_bus;
/* Bus names are immutable topology identities; firmware assigns subordinate
 * bus numbers after startup. Both peers construct the same bridge hierarchy. */
static PCIBus *root_buses[256];
static GHashTable *topology_buses;

static PCIDevice *device_for_descriptor(const DDevPCIDescriptor *d)
{
    PCIBus *bus = g_hash_table_lookup(topology_buses, d->bus_name);

    return bus ? bus->devices[d->bdf & 0xff] : NULL;
}
static unsigned local_node, node_count, owned_count;
static uint32_t config_address;
static bool owner_iommu_present;
static bool local_bar_lock_batch;
static bool bar_negative_filter;
static bool local_bar_route;

/* A miss-only index never supplies a route, generation or device pointer. */
typedef struct DDevBARRange {
    hwaddr first, last;
    bool io;
} DDevBARRange;

typedef struct DDevBARIndex {
    struct rcu_head rcu;
    uint64_t revision;
    unsigned count, mem_count;
    DDevBARRange ranges[DDEV_MAX_NODES * DDEV_MAX_DEVICES * PCI_NUM_REGIONS];
} DDevBARIndex;

static DDevBARIndex *bar_index;
static uint64_t bar_index_revision;
static bool bar_miss_index;
static unsigned bar_index_control_depth;

G_STATIC_ASSERT(sizeof(DDevPCIDescriptor) == 4352);
/* Only this prefix changes BAR mappings. Extended config reads use owner RPC. */
#define DDEV_DESCRIPTOR_PREFIX \
    (offsetof(DDevPCIDescriptor, config) + PCI_CONFIG_SPACE_SIZE)

G_STATIC_ASSERT(DDEV_DESCRIPTOR_PREFIX == DDEV_DIRECTORY_UPDATE_SIZE);

/*
 * Keep explicit legacy profiles opt-in per device, including an all-off
 * override. Automatic discovery is limited to supported distributed VMs.
 */
static bool auto_discovery;
static bool empty_directory;

static bool ddev_pci_auto(void)
{
    MachineState *ms = MACHINE(qdev_get_machine());

    return ms->qemu_nums >= 2 && ms->qemu_nums <= DDEV_MAX_NODES &&
           !getenv("GVM_DDEV_DEVICE_AGGREGATION");
}

bool ddev_pci_enabled(void)
{
    const char *value = getenv("GVM_DDEV_DEVICE_AGGREGATION");

    return value ? !strcmp(value, "1") :
           auto_discovery && !qatomic_read(&empty_directory);
}

/*
 * SHM and older KVM lack a kernel route to remote LAPICs. Only those
 * configurations need the QEMU MSI proxy and userspace notifiers.
 */
bool ddev_pci_userspace_msi(void)
{
    return ddev_pci_enabled() &&
           !MACHINE(qdev_get_machine())->gvm_irq_links;
}

/*
 * Only cold-plugged, user-created endpoints. Never export chipset devices,
 * automatically created defaults, bridges or remote proxies.
 */
int ddev_pci_select(PCIDevice *dev)
{
    DeviceState *qdev = DEVICE(dev);
    static const char *const types[] = {
        "virtio-blk-pci", "virtio-net-pci", "virtio-scsi-pci", "nvme", "e1000e",
    };

    if (!qdev->opts || qdev->hotplugged || !ddev_pci_auto() ||
        !pci_bus_is_root(pci_get_bus(dev))) {
        return -1;
    }
    if (!qdict_haskey(qdev->opts, "ddev-aggregate")) {
        for (size_t i = 0; i < G_N_ELEMENTS(types); i++) {
            if (object_dynamic_cast(OBJECT(dev), types[i])) {
                dev->ddev_aggregate = true;
                break;
            }
        }
    }
    if (dev->ddev_aggregate) {
        MachineState *ms = MACHINE(qdev_get_machine());

        return ms->local_cpu_start_index / ms->local_cpus;
    }
    return -1;
}

/*
 * The per-process MAC allocator would give each owner's first NIC the
 * same address. The devfn is unique across the shared primary root bus.
 */
void ddev_pci_default_mac(PCIDevice *dev)
{
    Object *obj = OBJECT(dev);
    g_autofree char *mac = NULL;

    if (!dev->ddev_aggregate || !ddev_pci_auto() ||
        !pci_bus_is_root(pci_get_bus(dev)) ||
        !object_property_find(obj, "mac")) {
        return;
    }
    mac = object_property_get_str(obj, "mac", NULL);
    if (mac && !strcmp(mac, "00:00:00:00:00:00")) {
        uint8_t addr[] = { 0x52, 0x54, 0x00, 0x12, 0x35, dev->devfn };

        qdev_prop_set_macaddr(DEVICE(dev), "mac", addr);
    }
}

bool ddev_iommu_enabled(void)
{
    const char *value = getenv("GVM_DDEV_OWNER_IOMMU");

    return ddev_pci_enabled() && value && !strcmp(value, "1");
}

void ddev_iommu_register(void)
{
    owner_iommu_present = true;
}

hwaddr ddev_iommu_address(unsigned owner)
{
    assert(owner < DDEV_IOMMU_MAX_NODES);
    return DDEV_IOMMU_BASE + owner * DDEV_IOMMU_STRIDE;
}

unsigned ddev_iommu_nodes(void)
{
    return node_count;
}

unsigned ddev_pci_device_owner(PCIDevice *dev)
{
    DDevRemotePCI *remote;

    if (object_dynamic_cast(OBJECT(dev), TYPE_DDEV_REMOTE_PCI)) {
        remote = (DDevRemotePCI *)dev;
        return remote->device_id / DDEV_MAX_DEVICES;
    }
    /* Nonaggregated devices retain their master-owned control/DMA path. */
    return dev->ddev_aggregate ? local_node : 0;
}

bool ddev_pci_intx_requires_proxy(PCIDevice *dev)
{
    MachineState *ms = MACHINE(qdev_get_machine());

    return ddev_pci_enabled() && dev->ddev_aggregate &&
           ms->local_cpu_start_index != 0;
}

bool ddev_pci_route_intx(PCIDevice *dev, unsigned pin, int change)
{
    unsigned index;

    if (!directory || !ddev_pci_intx_requires_proxy(dev)) {
        return false;
    }
    if (!change) {
        return true;
    }
    for (index = 0; index < owned_count && owned[index] != dev; index++) {
    }
    if (index < owned_count) {
        DDevPCIRequest req = {
            .operation = DDEV_PCI_INTX,
            .device_id = local_node * DDEV_MAX_DEVICES + index,
            .generation = directory[local_node].devices[index].generation,
            .bar = pin,
            .value = change > 0,
        };

        ddev_pci_intx_notify(&req);
        return true;
    }
    return false;
}

static void fatal_error(const char *message)
{
    error_report("Distributed device PCI: %s", message);
    exit(EXIT_FAILURE);
}

/*
 * Local writers hold BQL; independent remote publishers hold directory_lock.
 * Use a shared atomic revision so neither writer can lose an invalidation.
 */
static void bar_index_invalidate(void)
{
    uint64_t old = qatomic_read(&bar_index_revision);

    for (;;) {
        uint64_t seen;

        if (old == UINT64_MAX) {
            fatal_error("BAR index revision exhausted; restart the aggregate");
        }
        seen = qatomic_cmpxchg(&bar_index_revision, old, old + 1);
        if (seen == old) {
            return;
        }
        old = seen;
    }
}

static void bar_index_free(DDevBARIndex *index)
{
    g_free(index);
}

static int bar_range_compare(const void *a, const void *b)
{
    const DDevBARRange *x = a, *y = b;

    if (x->io != y->io) {
        return x->io ? 1 : -1;
    }
    return (x->first > y->first) - (x->first < y->first);
}

/* Called only while refresh_remote_mappings() holds BQL. */
static void bar_index_refresh(void)
{
    DDevBARIndex *next, *old;
    unsigned count = 0;

    assert(bql_locked());
    if (!qatomic_read(&bar_miss_index) ||
        !qatomic_load_acquire(&directory_control_active) ||
        qatomic_read(&bar_index_control_depth)) {
        return;
    }
    old = qatomic_read(&bar_index);
    if (old && old->revision ==
               qatomic_load_acquire(&bar_index_revision)) {
        return;
    }

    qemu_mutex_lock(&directory_lock);
    if (qatomic_read(&directory_epoch) != applied_directory_epoch) {
        qemu_mutex_unlock(&directory_lock);
        return;
    }
    next = g_new0(DDevBARIndex, 1);
    next->revision = qatomic_load_acquire(&bar_index_revision);
    for (unsigned owner = 0; owner < node_count; owner++) {
        for (unsigned index = 0; index < directory[owner].count; index++) {
            const DDevPCIDescriptor *d;

            if (owner == local_node) {
                d = &directory[owner].devices[index];
                if (!owned[index]) {
                    goto unavailable;
                }
                for (unsigned bar = 0; bar < PCI_NUM_REGIONS; bar++) {
                    const PCIIORegion *r = &owned[index]->io_regions[bar];

                    if (d->bars[bar].address != r->addr ||
                        d->bars[bar].size != r->size ||
                        d->bars[bar].type != r->type) {
                        goto unavailable;
                    }
                }
            } else {
                if (!incoming_valid[owner][index]) {
                    goto unavailable;
                }
                d = &incoming_directory[owner].devices[index];
            }
            if (d->sequence & 1) {
                goto unavailable;
            }
            for (unsigned bar = 0; bar < PCI_NUM_REGIONS; bar++) {
                const DDevBAR *b = &d->bars[bar];

                if (!b->size || b->address == PCI_BAR_UNMAPPED) {
                    continue;
                }
                if (b->size - 1 > UINT64_MAX - b->address) {
                    goto unavailable;
                }
                assert(count < ARRAY_SIZE(next->ranges));
                next->ranges[count++] = (DDevBARRange) {
                    .first = b->address,
                    .last = b->address + b->size - 1,
                    .io = !!(b->type & PCI_BASE_ADDRESS_SPACE_IO),
                };
            }
        }
    }
    qsort(next->ranges, count, sizeof(next->ranges[0]), bar_range_compare);
    for (unsigned i = 0; i < count; i++) {
        DDevBARRange r = next->ranges[i];
        DDevBARRange *last = next->count ?
                             &next->ranges[next->count - 1] : NULL;

        if (last && last->io == r.io &&
            (r.first <= last->last ||
             (last->last != UINT64_MAX && r.first == last->last + 1))) {
            last->last = MAX(last->last, r.last);
        } else {
            next->ranges[next->count++] = r;
            next->mem_count += !r.io;
        }
    }
    qatomic_rcu_set(&bar_index, next);
    qemu_mutex_unlock(&directory_lock);
    if (old) {
        call_rcu(old, bar_index_free, rcu);
    }
    return;

unavailable:
    qemu_mutex_unlock(&directory_lock);
    g_free(next);
}

/*
 * A stable miss linearizes at the final revision read. A later control update
 * may start after that point, just as it may after the legacy lookup drops BQL.
 * An in-flight or newer update, unknown/reset prefix, or unapplied mapping
 * never creates a new usable index. No RPC or BQL is taken on a stable miss.
 */
static bool bar_index_may_match(hwaddr addr, bool io)
{
    RCU_READ_LOCK_GUARD();
    uint64_t revision = qatomic_load_acquire(&bar_index_revision);
    const DDevBARIndex *index = qatomic_rcu_read(&bar_index);
    unsigned low, high;
    bool match = false;

    if (!index || index->revision != revision ||
        qatomic_read(&bar_index_control_depth)) {
        return true;
    }
    low = io ? index->mem_count : 0;
    high = io ? index->count : index->mem_count;
    while (low < high) {
        unsigned mid = low + (high - low) / 2;
        const DDevBARRange *r = &index->ranges[mid];

        if (addr < r->first) {
            high = mid;
        } else if (addr > r->last) {
            low = mid + 1;
        } else {
            match = true;
            break;
        }
    }
    smp_rmb();
    return match || qatomic_read(&bar_index_control_depth) ||
           revision != qatomic_load_acquire(&bar_index_revision);
}

static int owned_index(PCIDevice *dev)
{
    for (unsigned i = 0; directory && i < owned_count; i++) {
        if (owned[i] == dev) {
            return i;
        }
    }
    return -1;
}

/* Config writes can remap BARs before ddev_pci_publish() is called. */
void ddev_pci_config_update_begin(PCIDevice *dev)
{
    if (directory &&
        (owned_index(dev) >= 0 ||
         object_dynamic_cast(OBJECT(dev), TYPE_DDEV_REMOTE_PCI))) {
        assert(bql_locked());
        if (qatomic_read(&bar_index_control_depth) == UINT_MAX) {
            fatal_error("BAR index control nesting exhausted");
        }
        qatomic_inc(&bar_index_control_depth);
        bar_index_invalidate();
    }
}

void ddev_pci_config_update_end(PCIDevice *dev)
{
    if (directory &&
        (owned_index(dev) >= 0 ||
         object_dynamic_cast(OBJECT(dev), TYPE_DDEV_REMOTE_PCI))) {
        assert(bql_locked() && qatomic_read(&bar_index_control_depth));
        qatomic_dec(&bar_index_control_depth);
    }
}

void ddev_pci_reset_begin(PCIDevice *dev)
{
    int i = owned_index(dev);

    if (i < 0 || owned_reset_depth[i]++) {
        return;
    }
    bar_index_invalidate();
    if (owned_generation[i] == UINT32_MAX) {
        fatal_error("device generation exhausted; restart the aggregate");
    }
    owned_generation[i]++;
    /* An odd snapshot blocks new access while the owner quiesces/resets
     * the model. Reset callbacks run under its BQL, after earlier RPCs.
     */
    qatomic_store_release(&directory[local_node].devices[i].sequence,
                          qatomic_read(&directory[local_node].devices[i].sequence) | 1);
    publish_directory_update(i);
}

void ddev_pci_reset_end(PCIDevice *dev)
{
    int i = owned_index(dev);

    if (i < 0 || !owned_reset_depth[i] || --owned_reset_depth[i]) {
        return;
    }
    ddev_pci_publish(dev);
    if (local_node) {
        for (unsigned pin = 0; pin < PCI_NUM_PINS; pin++) {
            DDevPCIRequest req = {
                .operation = DDEV_PCI_INTX,
                .device_id = local_node * DDEV_MAX_DEVICES + i,
                .generation = owned_generation[i],
                .bar = pin, .value = 0,
            };

            ddev_pci_intx_notify(&req);
        }
    }
}

bool ddev_pci_config_will_reset(PCIDevice *dev, uint32_t addr,
                                uint32_t value, unsigned len)
{
    unsigned byte;
    uint8_t af;

    if (owned_index(dev) < 0) {
        return false;
    }
    if (pci_is_express(dev) &&
        (pci_get_long(dev->config + dev->exp.exp_cap + PCI_EXP_DEVCAP) & PCI_EXP_DEVCAP_FLR)) {
        byte = dev->exp.exp_cap + PCI_EXP_DEVCTL + 1;
        if (addr <= byte && byte - addr < len &&
            ((value >> (8 * (byte - addr))) & 0x80)) {
            return true;
        }
    }
    af = pci_find_capability(dev, PCI_CAP_ID_AF);
    byte = af + PCI_AF_CTRL;
    return af && (dev->config[af + PCI_AF_CAP] & PCI_AF_CAP_FLR) &&
           addr <= byte && byte - addr < len &&
           ((value >> (8 * (byte - addr))) & PCI_AF_CTRL_FLR);
}

static DDevPCIDescriptor *descriptor(unsigned id)
{
    unsigned owner = id / DDEV_MAX_DEVICES;
    unsigned index = id % DDEV_MAX_DEVICES;

    if (!directory || owner >= node_count ||
        !qatomic_load_acquire(&directory[owner].ready) ||
        index >= directory[owner].count) {
        return NULL;
    }
    return &directory[owner].devices[index];
}

void ddev_pci_intx_dispatch(const DDevPCIRequest *req)
{
    bool locked = bql_locked();
    DDevPCIDescriptor *d = descriptor(req->device_id);
    DDevPCIDescriptor current;
    PCIDevice *dev;

    if (d && req->device_id / DDEV_MAX_DEVICES != local_node) {
        snapshot(d, &current);
        d = &current;
    }
    if (!d || local_node != 0 || req->operation != DDEV_PCI_INTX ||
        req->device_id / DDEV_MAX_DEVICES == local_node ||
        req->generation != d->generation || req->bar >= PCI_NUM_PINS ||
        req->value > 1) {
        error_report("Distributed device PCI: invalid or stale INTx notification");
        return;
    }
    if (!locked) {
        bql_lock();
    }
    dev = device_for_descriptor(d);
    if (dev && object_dynamic_cast(OBJECT(dev), TYPE_DDEV_REMOTE_PCI)) {
        ddev_pci_set_effective_irq(dev, req->bar, req->value);
    }
    if (!locked) {
        bql_unlock();
    }
}

/*
 * Startup pulls full descriptors. Runtime prefixes are published by the
 * owner and acknowledged before its control operation completes. Neither
 * shared host pointers nor cross-host atomic memory accesses are assumed.
 */
static void directory_read(unsigned owner, unsigned offset,
                           void *buffer, unsigned length)
{
    if (owner == local_node) {
        memcpy(buffer, (uint8_t *)&directory[owner] + offset, length);
    } else {
        int ret = -EIO;
        /* A peer may still be initializing during startup; retry briefly. */
        for (int attempt = 0; attempt < 30; attempt++) {
            ret = ddev_pci_directory_rpc(owner, offset, buffer, length);
            if (ret >= 0) {
                return;
            }
            error_report("Distributed device PCI: directory read from node %u failed (%d), attempt %d",
                         owner, ret, attempt + 1);
            if (bql_locked()) {
                bql_unlock();
                g_usleep(1000000);
                bql_lock();
            } else {
                g_usleep(1000000);
            }
        }
        fatal_error("RDMA directory unavailable; aggregate must stop");
    }
}

static void snapshot_bytes(DDevPCIDescriptor *src, DDevPCIDescriptor *dst,
                           size_t length)
{
    unsigned owner, offset;
    bool locked = bql_locked();

    if (!src) {
        fatal_error("invalid device descriptor");
    }
    owner = ((uintptr_t)src - (uintptr_t)directory) / sizeof(DDevPCINode);
    offset = (uintptr_t)src - (uintptr_t)&directory[owner];
    if (!locked) {
        bql_lock();
    }
    memcpy(dst, src, length);
    if (owner != local_node) {
        if (qatomic_load_acquire(&directory_control_active)) {
            unsigned index = (offset - offsetof(DDevPCINode, devices)) /
                             sizeof(DDevPCIDescriptor);
            int64_t deadline = g_get_monotonic_time() + 5000000;
            qemu_mutex_lock(&directory_lock);
            while (incoming_valid[owner][index] &&
                   (incoming_directory[owner].devices[index].sequence & 1)) {
                if (g_get_monotonic_time() >= deadline) {
                    qemu_mutex_unlock(&directory_lock);
                    fatal_error("owner reset publication timed out");
                }
                qemu_cond_timedwait(&directory_changed, &directory_lock, 100);
            }
            if (!incoming_valid[owner][index]) {
                qemu_mutex_unlock(&directory_lock);
                fatal_error("missing owner control snapshot");
            }
            memcpy(dst, &incoming_directory[owner].devices[index], length);
            qemu_mutex_unlock(&directory_lock);
        } else {
            directory_read(owner, offset, dst,
                           MIN(length, DDEV_DESCRIPTOR_PREFIX));
        }
        memcpy(src, dst, length);
    }
    if (!locked) {
        bql_unlock();
    }
    if (dst->sequence & 1) {
        fatal_error("device reset snapshot unavailable; aggregate must stop");
    }
}

static void snapshot(DDevPCIDescriptor *src, DDevPCIDescriptor *dst)
{
    snapshot_bytes(src, dst, sizeof(*dst));
}

/* BAR routing needs metadata only; configuration remains on control paths. */
static void snapshot_bars(DDevPCIDescriptor *src, DDevPCIDescriptor *dst)
{
    snapshot_bytes(src, dst, offsetof(DDevPCIDescriptor, config));
}

/* These functions execute on the independent receive/control path. */
int ddev_pci_directory_update_dispatch(unsigned peer, unsigned device_id,
                                       const void *data, unsigned size)
{
    unsigned index = device_id % DDEV_MAX_DEVICES;
    DDevPCIDescriptor update = { 0 };
    DDevPCIDescriptor *cached;

    if (!directory || peer >= node_count || peer == local_node ||
        device_id / DDEV_MAX_DEVICES != peer ||
        size != DDEV_DESCRIPTOR_PREFIX) {
        return -EINVAL;
    }
    memcpy(&update, data, size);
    if ((update.config_size != PCI_CONFIG_SPACE_SIZE &&
         update.config_size != PCIE_CONFIG_SPACE_SIZE)) {
        return -EINVAL;
    }
    qemu_mutex_lock(&directory_lock);
    cached = &incoming_directory[peer].devices[index];
    if (!incoming_valid[peer][index] || update.sequence >= cached->sequence) {
        bar_index_invalidate();
        memcpy(cached, &update, size);
        incoming_valid[peer][index] = true;
        qatomic_inc(&directory_epoch);
        qemu_cond_broadcast(&directory_changed);
    }
    qemu_mutex_unlock(&directory_lock);
    return 0;
}

void ddev_pci_directory_ack_dispatch(unsigned peer, uint64_t serial, int status)
{
    if (!directory || peer >= node_count || peer == local_node) {
        return;
    }
    qemu_mutex_lock(&directory_lock);
    if (serial == expected_ack[peer]) {
        received_ack[peer] = serial;
        ack_status[peer] = status;
        qemu_cond_broadcast(&directory_changed);
    }
    qemu_mutex_unlock(&directory_lock);
}

static void publish_directory_update(unsigned index)
{
    DDevPCIDescriptor update;
    uint64_t serial;

    if (!qatomic_load_acquire(&directory_control_active)) {
        return;
    }
    assert(bql_locked());
    if (publication_serial == UINT64_MAX) {
        fatal_error("directory publication serial exhausted");
    }
    serial = ++publication_serial;
    memcpy(&update, &directory[local_node].devices[index],
           DDEV_DESCRIPTOR_PREFIX);
    for (unsigned peer = 0; peer < node_count; peer++) {
        int64_t deadline;
        int status;
        if (peer == local_node) {
            continue;
        }
        qemu_mutex_lock(&directory_lock);
        expected_ack[peer] = serial;
        received_ack[peer] = 0;
        qemu_mutex_unlock(&directory_lock);
        if (ddev_pci_directory_push(peer, serial,
                                    local_node * DDEV_MAX_DEVICES + index,
                                    &update, DDEV_DESCRIPTOR_PREFIX) < 0) {
            fatal_error("directory publication failed; aggregate must stop");
        }
        deadline = g_get_monotonic_time() + 5000000;
        qemu_mutex_lock(&directory_lock);
        while (received_ack[peer] != serial) {
            if (g_get_monotonic_time() >= deadline) {
                qemu_mutex_unlock(&directory_lock);
                fatal_error("directory acknowledgement timed out");
            }
            qemu_cond_timedwait(&directory_changed, &directory_lock, 100);
        }
        status = ack_status[peer];
        qemu_mutex_unlock(&directory_lock);
        if (status) {
            fatal_error("peer rejected directory publication");
        }
    }
}

void ddev_pci_directory_dispatch(uint32_t offset, void *buffer, uint32_t size,
                                 int *status)
{
    bool locked = bql_locked();

    *status = -EINVAL;
    if (!directory || size > DDEV_DIRECTORY_CHUNK ||
        offset > sizeof(DDevPCINode) || size > sizeof(DDevPCINode) - offset) {
        return;
    }
    if (!locked) {
        bql_lock();
    }
    memcpy(buffer, (uint8_t *)&directory[local_node] + offset, size);
    *status = 0;
    if (!locked) {
        bql_unlock();
    }
}

static void ddev_pci_owner_exit(void)
{
    if (directory) {
        qatomic_store_release(&directory[local_node].ready, 0);
    }
}

void ddev_pci_publish(PCIDevice *dev)
{
    DDevPCIDescriptor *d;
    unsigned i, bar;
    uint64_t sequence;

    if (!directory || !dev->ddev_aggregate) {
        return;
    }
    for (i = 0; i < owned_count && owned[i] != dev; i++) {
    }
    if (i == owned_count) {
        return;
    }
    if (owned_reset_depth[i]) {
        return;
    }
    bar_index_invalidate();
    d = &directory[local_node].devices[i];
    sequence = qatomic_read(&d->sequence) | 1;
    qatomic_set(&d->sequence, sequence);
    smp_wmb();
    d->generation = owned_generation[i];
    d->bdf = (pci_dev_bus_num(dev) << 8) | dev->devfn;
    pstrcpy(d->bus_name, sizeof(d->bus_name), BUS(pci_get_bus(dev))->name);
    d->config_size = pci_config_size(dev);
    d->numa_node = dev->ddev_numa_node >= 0 ?
                   dev->ddev_numa_node : local_node;
    d->cap_present = dev->cap_present;
    memcpy(d->config, dev->config, d->config_size);
    for (bar = 0; bar < PCI_NUM_REGIONS; bar++) {
        d->bars[bar].address = dev->io_regions[bar].addr;
        d->bars[bar].size = dev->io_regions[bar].size;
        d->bars[bar].type = dev->io_regions[bar].type;
    }
    qatomic_store_release(&d->sequence, sequence + 1);
    publish_directory_update(i);
}

static void collect_device(PCIBus *bus, PCIDevice *dev, void *opaque)
{
    if (!dev->ddev_aggregate) {
        return;
    }
    if ((dev->config[PCI_HEADER_TYPE] & 0x7f) != PCI_HEADER_TYPE_NORMAL ||
        strlen(BUS(bus)->name) >= sizeof(directory[0].devices[0].bus_name)) {
        fatal_error("aggregation requires endpoints with a bounded bus identity");
    }
    if (owned_count == DDEV_MAX_DEVICES) {
        fatal_error("too many owned PCI devices");
    }
    owned_generation[owned_count] = 1;
    owned[owned_count++] = dev;
    ddev_pci_publish(dev);
}

static void *collect_topology_bus(PCIBus *bus, void *parent_state)
{
    const char *name = BUS(bus)->name;

    if (g_hash_table_contains(topology_buses, name)) {
        fatal_error("duplicate PCI bus topology identity");
    }
    g_hash_table_insert(topology_buses, (void *)name, bus);
    pci_for_each_device_under_bus(bus, collect_device, NULL);
    return NULL;
}

static bool get_bar_negative_filter(Object *obj, Error **errp)
{
    return qatomic_read(&bar_negative_filter);
}

static void set_bar_negative_filter(Object *obj, bool enabled, Error **errp)
{
    qatomic_set(&bar_negative_filter, enabled);
}

static bool get_local_bar_lock_batch(Object *obj, Error **errp)
{
    return qatomic_read(&local_bar_lock_batch);
}

static void set_local_bar_lock_batch(Object *obj, bool enabled, Error **errp)
{
    qatomic_set(&local_bar_lock_batch, enabled);
}

static bool get_local_bar_route(Object *obj, Error **errp)
{
    return qatomic_read(&local_bar_route);
}

static void set_local_bar_route(Object *obj, bool enabled, Error **errp)
{
    qatomic_set(&local_bar_route, enabled);
}

static bool get_bar_miss_index(Object *obj, Error **errp)
{
    return qatomic_read(&bar_miss_index);
}

static void set_bar_miss_index(Object *obj, bool enabled, Error **errp)
{
    qatomic_set(&bar_miss_index, enabled);
}

void ddev_pci_prepare(void)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    PCIHostState *host;

    auto_discovery = !QLIST_EMPTY(&pci_host_bridges) && ddev_pci_auto();
    if (!ddev_pci_enabled()) {
        return;
    }
    if (ms->local_cpus <= 0 || ms->qemu_nums < 2 ||
        ms->qemu_nums > DDEV_MAX_NODES) {
        fatal_error("requires between two and four nodes with explicit CPU ownership");
    }
    if (ddev_iommu_enabled() && !owner_iommu_present) {
        fatal_error("owner IOMMU mode requires an Intel IOMMU on every node");
    }
    local_bar_lock_batch =
        g_strcmp0(getenv("GVM_DDEV_PCI_LOCAL_BAR_LOCK_BATCH"), "1") == 0;
    object_property_add_bool(OBJECT(ms), "ddev-bar-negative-filter",
                             get_bar_negative_filter, set_bar_negative_filter);
    object_property_add_bool(OBJECT(ms), "ddev-local-bar-lock-batch",
                             get_local_bar_lock_batch,
                             set_local_bar_lock_batch);
    object_property_add_bool(OBJECT(ms), "ddev-local-bar-route",
                             get_local_bar_route, set_local_bar_route);
    object_property_add_bool(OBJECT(ms), "ddev-bar-miss-index",
                             get_bar_miss_index, set_bar_miss_index);
    local_node = ms->local_cpu_start_index / ms->local_cpus;
    node_count = ms->qemu_nums;
    if (local_node >= node_count) {
        fatal_error("invalid local node");
    }
    QLIST_FOREACH(host, &pci_host_bridges, next) {
        PCIBus *bus = host->bus;
        unsigned number;

        if (!bus || !pci_bus_is_root(bus)) {
            fatal_error("aggregation requires PCI root host bridges");
        }
        number = pci_bus_num(bus);
        if (number >= ARRAY_SIZE(root_buses) || root_buses[number]) {
            fatal_error("duplicate or unsupported PCI root bus number");
        }
        root_buses[number] = bus;
    }
    root_bus = root_buses[0];
    if (!root_bus) {
        fatal_error("aggregation requires the primary PCI root bus zero");
    }
    if (ddev_iommu_enabled() && QLIST_NEXT(QLIST_FIRST(&pci_host_bridges), next)) {
        fatal_error("owner IOMMU mode does not yet support multiple root buses");
    }
    qemu_mutex_init(&directory_lock);
    qemu_cond_init(&directory_changed);
    directory = g_new0(DDevPCINode, node_count);
    incoming_directory = g_new0(DDevPCINode, node_count);
    directory[local_node].magic = DDEV_DIRECTORY_MAGIC;
    directory[local_node].version = DDEV_DIRECTORY_VERSION;
    directory[local_node].reserved = (ddev_iommu_enabled() ? 1 : 0) |
                                     (gvm_notify_capable ? 2 : 0);
    topology_buses = g_hash_table_new(g_str_hash, g_str_equal);
    pci_for_each_bus_depth_first(root_bus, collect_topology_bus, NULL, NULL);
    directory[local_node].count = owned_count;
    directory[local_node].heartbeat = 1;
    qatomic_store_release(&directory[local_node].ready, 1);
    atexit(ddev_pci_owner_exit);
}

static void execute(unsigned owner, DDevPCIRequest *req, DDevPCIResponse *resp)
{
    if (owner == local_node) {
        ddev_pci_dispatch(req, resp);
    } else {
        int status = ddev_pci_rpc(owner, req, resp);
        if (status < 0) {
            error_report("Distributed device PCI owner=%u device=%u op=%u bar=%u "
                         "offset=0x%" PRIx64 " size=%u status=%d",
                         owner, req->device_id, req->operation, req->bar,
                         req->offset, req->size, status);
            fatal_error("owner request failed; outcome unknown, no automatic retry");
        }
    }
    if (resp->status || (resp->generation != req->generation &&
                         req->operation != DDEV_PCI_CONFIG_WRITE)) {
        error_report("Distributed device PCI: rejected owner=%u device=%u operation=%u "
                     "bar=%u offset=0x%" PRIx64 " status=%d "
                     "requested_generation=%u returned_generation=%u",
                     owner, req->device_id, req->operation, req->bar,
                     req->offset, resp->status, req->generation,
                     resp->generation);
        fatal_error("owner rejected device access");
    }
}

static uint32_t remote_config_read(PCIDevice *dev, uint32_t addr, int len)
{
    DDevRemotePCI *s = (DDevRemotePCI *)dev;
    DDevPCIDescriptor current;
    snapshot(descriptor(s->device_id), &current);
    s->generation = current.generation;
    DDevPCIRequest req = {
        .operation = DDEV_PCI_CONFIG_READ,
        .device_id = s->device_id, .generation = s->generation,
        .offset = addr, .size = len,
    };
    DDevPCIResponse resp;

    execute(s->device_id / DDEV_MAX_DEVICES, &req, &resp);
    return resp.value;
}

static void remote_config_write(PCIDevice *dev, uint32_t addr,
                                 uint32_t value, int len)
{
    DDevRemotePCI *s = (DDevRemotePCI *)dev;
    DDevPCIDescriptor current;
    snapshot(descriptor(s->device_id), &current);
    s->generation = current.generation;
    DDevPCIRequest req = {
        .operation = DDEV_PCI_CONFIG_WRITE,
        .device_id = s->device_id, .generation = s->generation,
        .offset = addr, .size = len, .value = value,
    };
    DDevPCIResponse resp;
    DDevPCIDescriptor d;

    execute(s->device_id / DDEV_MAX_DEVICES, &req, &resp);
    snapshot(descriptor(s->device_id), &d);
    /* The proxy has no hardware side effects or writable configuration. */
    memcpy(dev->config, d.config, d.config_size);
    pci_update_mappings(dev);
}

static uint64_t remote_bar_read(void *opaque, hwaddr offset, unsigned size)
{
    typeof(((DDevRemotePCI *)0)->bar_context[0]) *ctx = opaque;
    DDevRemotePCI *s = ctx->device;
    DDevPCIDescriptor current;
    snapshot_bars(descriptor(s->device_id), &current);
    if (current.bars[ctx->bar].address == PCI_BAR_UNMAPPED ||
        current.bars[ctx->bar].address !=
        s->parent_obj.io_regions[ctx->bar].addr) {
        return UINT64_MAX;
    }
    s->generation = current.generation;
    DDevPCIRequest req = {
        .operation = DDEV_PCI_BAR_READ,
        .device_id = s->device_id, .generation = s->generation,
        .bar = ctx->bar, .offset = offset, .size = size,
    };
    DDevPCIResponse resp;
    execute(s->device_id / DDEV_MAX_DEVICES, &req, &resp);
    return resp.value;
}

static void remote_bar_write(void *opaque, hwaddr offset,
                              uint64_t value, unsigned size)
{
    typeof(((DDevRemotePCI *)0)->bar_context[0]) *ctx = opaque;
    DDevRemotePCI *s = ctx->device;
    DDevPCIDescriptor current;
    snapshot_bars(descriptor(s->device_id), &current);
    if (current.bars[ctx->bar].address == PCI_BAR_UNMAPPED ||
        current.bars[ctx->bar].address !=
        s->parent_obj.io_regions[ctx->bar].addr) {
        return;
    }
    s->generation = current.generation;
    DDevPCIRequest req = {
        .operation = DDEV_PCI_BAR_WRITE,
        .device_id = s->device_id, .generation = s->generation,
        .bar = ctx->bar, .offset = offset, .size = size, .value = value,
    };
    DDevPCIResponse resp;
    execute(s->device_id / DDEV_MAX_DEVICES, &req, &resp);
}

static const MemoryRegionOps remote_bar_ops = {
    .read = remote_bar_read,
    .write = remote_bar_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static void remote_realize(PCIDevice *dev, Error **errp)
{
    DDevRemotePCI *s = (DDevRemotePCI *)dev;
    DDevPCIDescriptor d;
    unsigned bar;
    snapshot(descriptor(s->device_id), &d);
    dev->ddev_numa_node = d.numa_node;
    memcpy(dev->config, d.config, d.config_size);
    memset(dev->wmask, 0, d.config_size);
    memset(dev->w1cmask, 0, d.config_size);
    for (bar = 0; bar < PCI_NUM_REGIONS; bar++) {
        if (!d.bars[bar].size) {
            continue;
        }
        s->bar_context[bar].device = s;
        s->bar_context[bar].bar = bar;
        memory_region_init_io(&s->bars[bar], OBJECT(dev), &remote_bar_ops,
                              &s->bar_context[bar], "ddev-remote-bar",
                              d.bars[bar].size);
        pci_register_bar(dev, bar, d.bars[bar].type, &s->bars[bar]);
    }
    memcpy(dev->config, d.config, d.config_size);
}

static void remote_class_init(ObjectClass *klass, void *data)
{
    PCIDeviceClass *pc = PCI_DEVICE_CLASS(klass);
    pc->realize = remote_realize;
    pc->config_read = remote_config_read;
    pc->config_write = remote_config_write;
}

static const TypeInfo remote_info = {
    .name = TYPE_DDEV_REMOTE_PCI,
    .parent = TYPE_PCI_DEVICE,
    .instance_size = sizeof(DDevRemotePCI),
    .class_init = remote_class_init,
    .interfaces = (InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { INTERFACE_PCIE_DEVICE },
        { }
    },
};

static void register_types(void)
{
    type_register_static(&remote_info);
}
type_init(register_types)

void ddev_pci_bootstrap(void)
{
    int64_t deadline;
    unsigned owner, index, bdf;
    bool have_devices = false, notify = true;
    g_autoptr(GHashTable) ids = NULL;

    if (!directory) {
        return;
    }
    deadline = g_get_monotonic_time() + 30000000;
    for (owner = 0; owner < node_count; owner++) {
        directory_read(owner, 0, &directory[owner],
                       offsetof(DDevPCINode, devices));
        while (!qatomic_load_acquire(&directory[owner].ready)) {
            if (g_get_monotonic_time() >= deadline) {
                fatal_error("device directory startup barrier timed out");
            }
            g_usleep(1000);
            directory_read(owner, 0, &directory[owner],
                           offsetof(DDevPCINode, devices));
        }
        if (directory[owner].magic != DDEV_DIRECTORY_MAGIC ||
            directory[owner].version != DDEV_DIRECTORY_VERSION ||
            (directory[owner].reserved & ~2U) !=
                (ddev_iommu_enabled() ? 1 : 0) ||
            directory[owner].count > DDEV_MAX_DEVICES) {
            fatal_error("incompatible device directory");
        }
        have_devices |= directory[owner].count != 0;
        notify &= !!(directory[owner].reserved & 2);
    }
    if (auto_discovery && !have_devices && !ddev_iommu_enabled()) {
        /* Late peers still need to read our empty directory header. */
        qatomic_set(&empty_directory, true);
        return;
    }
    if (have_devices && notify) {
        /* Peers still fetching our directory header need the BQL. */
        bql_unlock();
        gvm_notify_start(local_node);
        bql_lock();
    }
    ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (owner = 0; owner < node_count; owner++) {
        for (index = 0; index < directory[owner].count; index++) {
            DDevPCIDescriptor *d = &directory[owner].devices[index];
            if (owner != local_node) {
                uint64_t after;
                int64_t limit = g_get_monotonic_time() + 5000000;
                unsigned offset = offsetof(DDevPCINode, devices) +
                                  index * sizeof(*d);
                do {
                    if (g_get_monotonic_time() >= limit) {
                        fatal_error("unstable owner descriptor");
                    }
                    directory_read(owner, offset, d, sizeof(*d));
                    directory_read(owner, offset, &after, sizeof(after));
                } while (d->sequence != after || (after & 1));
            }
            bdf = d->bdf;
            if (!memchr(d->bus_name, 0, sizeof(d->bus_name)) ||
                !g_hash_table_contains(topology_buses, d->bus_name)) {
                fatal_error("owner PCI bus topology is missing on this peer");
            }
            char *identity = g_strdup_printf("%s/%02x", d->bus_name, bdf & 0xff);
            if (g_hash_table_contains(ids, identity)) {
                fatal_error("duplicate global PCI topology identity");
            }
            g_hash_table_add(ids, identity);
            if (d->config_size != PCI_CONFIG_SPACE_SIZE &&
                d->config_size != PCIE_CONFIG_SPACE_SIZE) {
                fatal_error("invalid PCI configuration size");
            }
            if (owner != local_node) {
                qemu_mutex_lock(&directory_lock);
                DDevPCIDescriptor *cached =
                    &incoming_directory[owner].devices[index];
                if (!incoming_valid[owner][index] ||
                    cached->sequence <= d->sequence) {
                    *cached = *d;
                } else {
                    /*
                     * Preserve a newer control prefix received during the
                     * initial RPC, while filling immutable extended config.
                     */
                    memcpy(cached->config + PCI_CONFIG_SPACE_SIZE,
                           d->config + PCI_CONFIG_SPACE_SIZE,
                           PCIE_CONFIG_SPACE_SIZE - PCI_CONFIG_SPACE_SIZE);
                    memcpy(cached->bus_name, d->bus_name, sizeof(d->bus_name));
                }
                incoming_valid[owner][index] = true;
                qemu_mutex_unlock(&directory_lock);
            }
        }
    }
    qatomic_store_release(&directory_control_active, true);
    for (index = 0; index < owned_count; index++) {
        publish_directory_update(index);
    }
    for (owner = 0; owner < node_count; owner++) {
        for (index = 0; index < directory[owner].count; index++) {
            unsigned id = owner * DDEV_MAX_DEVICES + index;
            DDevPCIDescriptor *d = descriptor(id);
            PCIBus *bus = g_hash_table_lookup(topology_buses, d->bus_name);

            if (owner != local_node) {
                PCIDevice *dev;
                DDevRemotePCI *remote;

                if (device_for_descriptor(d)) {
                    fatal_error("remote PCI identity conflicts with a local device");
                }
                dev = pci_new(d->bdf & 0xff, TYPE_DDEV_REMOTE_PCI);
                remote = (DDevRemotePCI *)dev;
                remote->device_id = id;
                remote->generation = d->generation;
                dev->cap_present |= d->cap_present &
                    (QEMU_PCI_CAP_EXPRESS | QEMU_PCI_CAP_MULTIFUNCTION);
                pci_realize_and_unref(dev, bus, &error_fatal);
            }
            fprintf(stderr, "Distributed device PCI directory node=%u bus=%s devfn=%02x "
                    "owner=%u numa=%d vendor=%04x device=%04x generation=%u\n",
                    local_node, d->bus_name, d->bdf & 0xff, owner, d->numa_node,
                    pci_get_word(d->config + PCI_VENDOR_ID),
                    pci_get_word(d->config + PCI_DEVICE_ID), d->generation);
        }
    }
}

static void iommu_dispatch(const DDevPCIRequest *req, DDevPCIResponse *resp)
{
    bool locked = bql_locked();
    uint8_t data[8];
    bool write = req->operation == DDEV_IOMMU_WRITE;

    *resp = (DDevPCIResponse) { .status = -EINVAL };
    if (!ddev_iommu_enabled() || !owner_iommu_present ||
        req->device_id != local_node * DDEV_MAX_DEVICES ||
        req->generation || req->bar || req->reserved ||
        !(req->size == 4 || req->size == 8) ||
        req->offset >= DDEV_IOMMU_STRIDE ||
        req->size > DDEV_IOMMU_STRIDE - req->offset ||
        req->offset % req->size) {
        return;
    }
    if (!locked) {
        bql_lock();
    }
    stq_le_p(data, req->value);
    resp->status = address_space_rw(
        &address_space_memory,
        ddev_iommu_address(local_node) + req->offset,
        MEMTXATTRS_UNSPECIFIED, data, req->size, write) == MEMTX_OK ? 0 : -EIO;
    if (!write && !resp->status) {
        resp->value = 0;
        memcpy(&resp->value, data, req->size);
        resp->value = le64_to_cpu(resp->value);
    }
    if (!locked) {
        bql_unlock();
    }
}

/*
 * ECAM writes reach the primary host, unlike legacy PCI port writes.
 * Replicate bridge configuration so owner-side BAR transactions pass
 * through the same bus numbers and decode windows as the primary.
 */
static void ddev_pci_bridge_write(PCIDevice *dev, uint32_t addr, uint32_t value,
                           unsigned len)
{
    if (!directory || local_node || qatomic_read(&empty_directory) ||
        !IS_PCI_BRIDGE(dev)) {
        return;
    }

    DDevPCIRequest req = {
        .operation = DDEV_PCI_BRIDGE_WRITE,
        .device_id = (pci_dev_bus_num(dev) << 8) | dev->devfn,
        .offset = addr,
        .value = value,
        .size = len,
    };

    for (unsigned peer = 1; peer < node_count; peer++) {
        DDevPCIResponse resp;

        execute(peer, &req, &resp);
    }
}

void ddev_pci_dispatch(const DDevPCIRequest *req, DDevPCIResponse *resp)
{
    unsigned index = req->device_id % DDEV_MAX_DEVICES;
    PCIDevice *dev;
    bool locked = bql_locked();
    uint8_t data[8];
    DDevPCIDescriptor *d;

    if (req->operation == DDEV_PCI_BRIDGE_WRITE) {
        *resp = (DDevPCIResponse) { .status = -EINVAL };
        if (!directory || !local_node || req->device_id > UINT16_MAX ||
            !(req->size == 1 || req->size == 2 || req->size == 4)) {
            return;
        }
        if (!locked) {
            bql_lock();
        }
        dev = pci_find_device(root_bus, req->device_id >> 8,
                              req->device_id & 0xff);
        if (dev && IS_PCI_BRIDGE(dev) &&
            req->offset <= pci_config_size(dev) - req->size) {
            pci_host_config_write_common(dev, req->offset, pci_config_size(dev),
                                         req->value, req->size);
            resp->status = 0;
        }
        goto out;
    }
    d = descriptor(req->device_id);
    if (req->operation == DDEV_IOMMU_READ ||
        req->operation == DDEV_IOMMU_WRITE) {
        iommu_dispatch(req, resp);
        return;
    }
    *resp = (DDevPCIResponse) { .status = -EINVAL };
    if (!d || req->device_id / DDEV_MAX_DEVICES != local_node ||
        index >= owned_count ||
        !(req->size == 1 || req->size == 2 || req->size == 4 || req->size == 8)) {
        return;
    }
    dev = owned[index];
    if (!locked) {
        bql_lock();
    }
    resp->generation = d->generation;
    if (req->generation != d->generation) {
        resp->status = -ESTALE;
        goto out;
    }
    switch (req->operation) {
    case DDEV_PCI_RESET:
    {
        uint32_t bars[6], rom;
        uint16_t command = pci_get_word(dev->config + PCI_COMMAND);

        if (command & PCI_COMMAND_MASTER || dev->irq_state) {
            resp->status = -EBUSY;
            break;
        }
        if (!DEVICE_GET_CLASS(dev)->reset) {
            resp->status = -EOPNOTSUPP;
            break;
        }
        for (unsigned bar = 0; bar < 6; bar++) {
            bars[bar] = pci_get_long(dev->config + PCI_BASE_ADDRESS_0 + bar * 4);
        }
        rom = pci_get_long(dev->config + PCI_ROM_ADDRESS);
        ddev_pci_reset_begin(dev);
        pci_device_reset(dev);
        /* Preserve Linux's already allocated BAR resources. Guest software
         * must first unbind/quiesce the driver; queue state is not restored.
         */
        for (unsigned bar = 0; bar < 6; bar++) {
            pci_host_config_write_common(dev, PCI_BASE_ADDRESS_0 + bar * 4,
                                          pci_config_size(dev), bars[bar], 4);
        }
        pci_host_config_write_common(dev, PCI_ROM_ADDRESS, pci_config_size(dev), rom, 4);
        pci_host_config_write_common(dev, PCI_COMMAND, pci_config_size(dev), command, 2);
        ddev_pci_reset_end(dev);
        resp->status = 0;
        break;
    }
    case DDEV_PCI_CONFIG_READ:
    case DDEV_PCI_CONFIG_WRITE:
        if (req->size > 4 || req->offset >= pci_config_size(dev) ||
            req->size > pci_config_size(dev) - req->offset) {
            break;
        }
        if (req->operation == DDEV_PCI_CONFIG_READ) {
            resp->value = pci_host_config_read_common(dev, req->offset,
                                                      pci_config_size(dev),
                                                      req->size);
        } else {
            pci_host_config_write_common(dev, req->offset,
                                          pci_config_size(dev),
                                          req->value, req->size);
        }
        resp->status = 0;
        break;
    case DDEV_PCI_BAR_READ:
    case DDEV_PCI_BAR_WRITE:
        if (req->bar < PCI_NUM_REGIONS) {
            PCIIORegion *bar = &dev->io_regions[req->bar];
            bool write = req->operation == DDEV_PCI_BAR_WRITE;
            if (bar->addr == PCI_BAR_UNMAPPED || req->offset >= bar->size ||
                req->size > bar->size - req->offset) {
                break;
            }
            stq_le_p(data, req->value);
            MemTxResult result = address_space_rw(
                bar->type & PCI_BASE_ADDRESS_SPACE_IO ?
                &address_space_io : &address_space_memory,
                bar->addr + req->offset, MEMTXATTRS_UNSPECIFIED,
                data, req->size, write);
            resp->status = result == MEMTX_OK ? 0 : -EIO;
            if (result != MEMTX_OK) {
                PCIBus *bus = pci_get_bus(dev);

                error_report("Distributed device PCI owner BAR transaction failed: "
                             "device=%u bus=%s bdf=%02x:%02x.%x "
                             "bar=%u address=0x%" HWADDR_PRIx
                             " offset=0x%" PRIx64 " size=%u write=%d "
                             "command=0x%04x memtx=0x%x",
                             req->device_id, bus->qbus.name,
                             pci_dev_bus_num(dev), PCI_SLOT(dev->devfn),
                             PCI_FUNC(dev->devfn), req->bar, bar->addr,
                             req->offset, req->size, write,
                             pci_get_word(dev->config + PCI_COMMAND), result);
                /* The endpoint's BAR may be programmed while an upstream
                 * bridge still hides it from the owner's address space. */
                while (bus->parent_dev) {
                    PCIDevice *bridge = bus->parent_dev;

                    error_report("Distributed device PCI upstream bridge: bus=%s devfn=%02x "
                                 "command=0x%04x primary=%u secondary=%u "
                                 "subordinate=%u memory=0x%04x..0x%04x "
                                 "prefetch=0x%04x..0x%04x",
                                 pci_get_bus(bridge)->qbus.name, bridge->devfn,
                                 pci_get_word(bridge->config + PCI_COMMAND),
                                 bridge->config[PCI_PRIMARY_BUS],
                                 bridge->config[PCI_SECONDARY_BUS],
                                 bridge->config[PCI_SUBORDINATE_BUS],
                                 pci_get_word(bridge->config + PCI_MEMORY_BASE),
                                 pci_get_word(bridge->config + PCI_MEMORY_LIMIT),
                                 pci_get_word(bridge->config + PCI_PREF_MEMORY_BASE),
                                 pci_get_word(bridge->config + PCI_PREF_MEMORY_LIMIT));
                    bus = pci_get_bus(bridge);
                }
            }
            if (!write && !resp->status) {
                resp->value = 0;
                memcpy(&resp->value, data, req->size);
                resp->value = le64_to_cpu(resp->value);
            }
        }
        break;
    default:
        break;
    }
    resp->generation = d->generation;
out:
    if (!locked) {
        bql_unlock();
    }
}

static void refresh_remote_mappings(void)
{
    unsigned owner, index;
    bool locked = bql_locked();
    uint64_t epoch;
    if (!locked) {
        bql_lock();
    }
    epoch = qatomic_read(&directory_epoch);
    if (qatomic_load_acquire(&directory_control_active) &&
        epoch == applied_directory_epoch) {
        bar_index_refresh();
        if (!locked) {
            bql_unlock();
        }
        return;
    }
    for (owner = 0; owner < node_count; owner++) {
        if (owner == local_node) {
            continue;
        }
        for (index = 0; index < directory[owner].count; index++) {
            DDevPCIDescriptor d;
            PCIDevice *dev;
            snapshot(&directory[owner].devices[index], &d);
            dev = device_for_descriptor(&d);
            if (dev && memcmp(dev->config, d.config, d.config_size)) {
                memcpy(dev->config, d.config, d.config_size);
                pci_update_mappings(dev);
            }
        }
    }
    applied_directory_epoch = epoch;
    bar_index_refresh();
    if (!locked) {
        bql_unlock();
    }
}

static bool bar_access_owner_scan(unsigned owner, hwaddr addr, bool io,
                                  uint8_t *data, unsigned size, bool write,
                                  bool local_authoritative)
{
    unsigned index, bar;

    for (index = 0; index < directory[owner].count; index++) {
        DDevPCIDescriptor copy;
        DDevPCIDescriptor *d = &copy;

        if (local_authoritative) {
            assert(owner == local_node && bql_locked());
            d = &directory[owner].devices[index];
            if (d->sequence & 1) {
                fatal_error("device reset snapshot unavailable; aggregate must stop");
            }
        } else {
            snapshot_bars(&directory[owner].devices[index], d);
        }
        for (bar = 0; bar < PCI_NUM_REGIONS; bar++) {
            DDevBAR *b = &d->bars[bar];
            DDevPCIRequest req;
            DDevPCIResponse resp;
            if (!b->size || b->address == PCI_BAR_UNMAPPED ||
                !!(b->type & PCI_BASE_ADDRESS_SPACE_IO) != io ||
                addr < b->address || addr - b->address >= b->size) {
                continue;
            }
            req = (DDevPCIRequest) {
                .operation = write ? DDEV_PCI_BAR_WRITE : DDEV_PCI_BAR_READ,
                .device_id = owner * DDEV_MAX_DEVICES + index,
                .generation = d->generation, .bar = bar,
                .offset = addr - b->address, .size = size,
            };
            if (write) {
                memcpy(&req.value, data, size);
                req.value = le64_to_cpu(req.value);
            }
            execute(owner, &req, &resp);
            if (!write) {
                uint64_t value = cpu_to_le64(resp.value);
                memcpy(data, &value, size);
            }
            return true;
        }
    }
    return false;
}

/*
 * Local descriptors and local device callbacks already require BQL. Keep one
 * acquisition across their scan and dispatch rather than reacquiring for each
 * descriptor and again for dispatch. Do not extend this scope to a remote
 * owner: execute() may wait for an RPC whose completion needs local BQL.
 *
 * No routing cache is introduced; the existing snapshots, reset checks and
 * dispatch generation/BAR validation still run while holding their usual lock.
 */
static bool bar_access_owner(unsigned owner, hwaddr addr, bool io,
                             uint8_t *data, unsigned size, bool write)
{
    bool take_lock = owner == local_node &&
                     qatomic_read(&local_bar_lock_batch) && !bql_locked();
    bool handled;

    if (take_lock) {
        bql_lock();
    }
    handled = bar_access_owner_scan(owner, addr, io, data, size, write,
                                    false);
    if (take_lock) {
        bql_unlock();
    }
    return handled;
}

/*
 * Reject only stable misses. Local prefixes and applied mappings need BQL;
 * remote published prefixes need directory_lock, in the established order.
 * No new routing cache: BAR changes/reset retain their publication protocol.
 * A pending mapping update, missing prefix or odd reset sequence falls back
 * to the original snapshot/refresh/validation path.
 */
static bool bar_access_may_match(hwaddr addr, bool io, bool skip_local)
{
    bool locked = bql_locked();
    bool possible = true;

    if (!qatomic_load_acquire(&directory_control_active)) {
        return true;
    }
    if (!locked) {
        bql_lock();
    }
    qemu_mutex_lock(&directory_lock);
    if (qatomic_read(&directory_epoch) != applied_directory_epoch) {
        goto out;
    }
    for (unsigned owner = 0; owner < node_count; owner++) {
        if (skip_local && owner == local_node) {
            continue;
        }
        for (unsigned index = 0; index < directory[owner].count; index++) {
            DDevPCIDescriptor *d;

            if (owner == local_node) {
                d = &directory[owner].devices[index];
            } else {
                if (!incoming_valid[owner][index]) {
                    goto out;
                }
                d = &incoming_directory[owner].devices[index];
            }
            if (d->sequence & 1) {
                goto out;
            }
            for (unsigned bar = 0; bar < PCI_NUM_REGIONS; bar++) {
                DDevBAR *b = &d->bars[bar];

                if (b->size && b->address != PCI_BAR_UNMAPPED &&
                    !!(b->type & PCI_BASE_ADDRESS_SPACE_IO) == io &&
                    addr >= b->address && addr - b->address < b->size) {
                    goto out;
                }
            }
        }
    }
    possible = false;
out:
    qemu_mutex_unlock(&directory_lock);
    if (!locked) {
        bql_unlock();
    }
    return possible;
}

static bool bar_access(hwaddr addr, bool io, uint8_t *data,
                        unsigned size, bool write)
{
    unsigned owner;

    if (!directory || qatomic_read(&empty_directory)) {
        return false;
    }
    if (!(size == 1 || size == 2 || size == 4 || size == 8)) {
        fatal_error("unsupported BAR access width");
    }
    if (qatomic_read(&bar_miss_index) && !bar_index_may_match(addr, io)) {
        return false;
    }
    if (qatomic_read(&local_bar_route)) {
        bool locked = bql_locked();
        bool handled, possible = true;

        /*
         * Inspect the authoritative local descriptors once under BQL. A local
         * hit needs no remote prefix or directory_lock. On a miss, retain BQL
         * for the remote-only stable-miss filter, avoiding both a second local
         * scan and another BQL acquisition for non-PCI addresses.
         *
         * No pointer/route survives this scope. Remote refresh/RPC starts only
         * after restoring the caller's original BQL state.
         */
        if (!locked) {
            bql_lock();
        }
        handled = bar_access_owner_scan(local_node, addr, io, data, size,
                                         write, true);
        if (!handled) {
            possible = bar_access_may_match(addr, io, true);
        }
        if (!locked) {
            bql_unlock();
        }
        if (handled || !possible) {
            return handled;
        }
    } else {
        if (qatomic_read(&bar_negative_filter) &&
            !bar_access_may_match(addr, io, false)) {
            return false;
        }
        /*
         * Local descriptors are authoritative and published under BQL.
         * Access still validates the generation in ddev_pci_dispatch(), but
         * must not wait for an unrelated peer's configuration snapshot.
         */
        if (bar_access_owner(local_node, addr, io, data, size, write)) {
            return true;
        }
    }

    /*
     * Owner control operations publish and acknowledge new prefixes.
     * Apply changed proxy mappings locally; no directory RPC on data access.
     */
    refresh_remote_mappings();
    for (owner = 0; owner < node_count; owner++) {
        if (owner != local_node &&
            bar_access_owner(owner, addr, io, data, size, write)) {
            return true;
        }
    }
    return false;
}

void ddev_pci_config_address(uint32_t value)
{
    qatomic_set(&config_address, value);
}

bool ddev_pci_handle_pio(uint16_t port, MemTxAttrs attrs, void *data,
                         int direction, int size, uint32_t count)
{
    uint8_t *bytes = data;
    unsigned i, owner, index;
    bool configuration = false;
    uint32_t address = qatomic_read(&config_address);
    if (!directory || qatomic_read(&empty_directory)) {
        return false;
    }
    if (port >= 0xcf8 && port < 0xcfc) {
        for (i = 0; i < count; i++) {
            address_space_rw(&address_space_io, port, attrs, bytes + i * size,
                             size, direction == KVM_EXIT_IO_OUT);
        }
        if (direction == KVM_EXIT_IO_OUT) {
            pio_forwarding(port, attrs, data, direction, size, count, true);
        }
        return true;
    }
    if (port >= 0xcfc && port < 0xd00 && (address & (1U << 31))) {
        uint16_t bdf = address >> 8;
        for (owner = 0; owner < node_count; owner++) {
            for (index = 0; index < directory[owner].count; index++) {
                PCIDevice *dev =
                    device_for_descriptor(&directory[owner].devices[index]);

                /* Unnumbered subordinate buses must not alias 00:00.0:
                 * chipset PAM writes still need the normal peer broadcast. */
                if (dev && !pci_bus_is_root(pci_get_bus(dev)) &&
                    !pci_dev_bus_num(dev)) {
                    continue;
                }
                configuration |= dev &&
                    ((pci_dev_bus_num(dev) << 8) | dev->devfn) == bdf;
            }
        }
        if (configuration && size <= 0xd00 - port &&
            (size == 1 || size == 2 || size == 4)) {
            /*
             * Use the latched address directly. An owner RPC drops the BQL,
             * so holding the host's pci-conf-data region across the RPC
             * can cause a concurrent access to be rejected as reentrant.
             */
            uint32_t reg = address | (port & 3);
            BQL_LOCK_GUARD();

            for (i = 0; i < count; i++) {
                uint8_t *p = bytes + i * size;

                if (direction == KVM_EXIT_IO_OUT) {
                    pci_data_write(root_bus, reg, ldn_le_p(p, size), size);
                } else {
                    stn_le_p(p, size, pci_data_read(root_bus, reg, size));
                }
            }
            return true;
        }
    }
    for (i = 0; i < count; i++) {
        if (!bar_access(port, true, bytes + i * size, size,
                         direction == KVM_EXIT_IO_OUT)) {
            return false;
        }
    }
    return true;
}

/*
 * A proxy configuration access can sleep waiting for the owner. Resolve
 * ECAM before entering the shared host bridge MemoryRegion, just as for
 * configuration ports. Only handle mapped, naturally aligned accesses.
 */
static bool ddev_pci_ecam(hwaddr addr, uint8_t *data, unsigned size, bool write)
{
    PCIExpressHost *host;
    PCIDevice *dev;
    MemoryRegionSection section;
    hwaddr offset;
    uint32_t reg;

    if (!directory || local_node || qatomic_read(&empty_directory) ||
        !(size == 1 || size == 2 || size == 4) || (addr & (size - 1))) {
        return false;
    }

    BQL_LOCK_GUARD();
    host = (PCIExpressHost *)object_dynamic_cast(OBJECT(BUS(root_bus)->parent),
                                                 TYPE_PCIE_HOST_BRIDGE);
    /* GPEX maps an alias of the ECAM region without setting base_addr. */
    if (!host || (host->base_addr != PCIE_BASE_ADDR_UNMAPPED &&
                  (addr < host->base_addr ||
                   addr - host->base_addr >= host->size))) {
        return false;
    }
    section = memory_region_find(get_system_memory(), addr, size);
    memory_region_unref(section.mr);
    if (section.mr != &host->mmio ||
        int128_lt(section.size, int128_make64(size))) {
        return false;
    }
    offset = section.offset_within_region;
    reg = PCIE_MMCFG_CONFOFFSET(offset);
    dev = pci_find_device(root_bus, PCIE_MMCFG_BUS(offset),
                          PCIE_MMCFG_DEVFN(offset));
    if (!dev || (!IS_PCI_BRIDGE(dev) &&
                 !object_dynamic_cast(OBJECT(dev), TYPE_DDEV_REMOTE_PCI))) {
        return false;
    }
    if (write) {
        uint32_t value = ldn_le_p(data, size);

        pci_host_config_write_common(dev, reg, pci_config_size(dev), value, size);
        if (reg + size <= pci_config_size(dev)) {
            ddev_pci_bridge_write(dev, reg, value, size);
        }
    } else {
        stn_le_p(data, size, pci_host_config_read_common(dev, reg,
                                                         pci_config_size(dev),
                                                         size));
    }
    return true;
}

bool ddev_pci_handle_mmio(hwaddr addr, MemTxAttrs attrs, uint8_t *data,
                          unsigned size, bool write)
{
    if (directory && ddev_iommu_enabled() && addr >= DDEV_IOMMU_BASE &&
        addr - DDEV_IOMMU_BASE < node_count * DDEV_IOMMU_STRIDE) {
        unsigned owner = (addr - DDEV_IOMMU_BASE) / DDEV_IOMMU_STRIDE;
        DDevPCIRequest req = {
            .operation = write ? DDEV_IOMMU_WRITE : DDEV_IOMMU_READ,
            .device_id = owner * DDEV_MAX_DEVICES,
            .offset = addr - ddev_iommu_address(owner), .size = size,
        };
        DDevPCIResponse resp;

        if (!(size == 4 || size == 8)) {
            fatal_error("unsupported IOMMU access width");
        }
        if (write) {
            memcpy(&req.value, data, size);
            req.value = le64_to_cpu(req.value);
        }
        execute(owner, &req, &resp);
        if (!write) {
            uint64_t value = cpu_to_le64(resp.value);
            memcpy(data, &value, size);
        }
        return true;
    }
    return bar_access(addr, false, data, size, write) ||
           ddev_pci_ecam(addr, data, size, write);
}
