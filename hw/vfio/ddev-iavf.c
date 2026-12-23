/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Observe native X710 VF AdminQ queue configuration. Control observation reads published baselines.
 * Acknowledged native data queues use scoped submission and immutable DMA
 * completion snapshots, with full synchronization for unsupported state.
 */
#include "qemu/osdep.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "hw/vfio/vfio-common.h"
#include "hw/vfio/ddev-dma.h"
#include "hw/vfio/ddev-iavf.h"

#define AQ_DESC_SIZE 32
#define AQ_MAX_COUNT 1024
#define VF_QUEUE_COUNT 16

typedef struct DDevIAVFQueue {
    uint64_t rx_iova, tx_iova;
    uint32_t rx_count, tx_count, rx_buffer_size;
} DDevIAVFQueue;

typedef struct DDevIAVFTXIdle {
    uint64_t marker, epoch, serial;
    uint64_t pending[64];
    bool armed, drained;
} DDevIAVFTXIdle;

static int tx_coalesce_mode = -1;

static bool tx_coalesce_enabled(void)
{
    if (tx_coalesce_mode < 0) {
        const char *mode = getenv("GVM_DDEV_IAVF_TX_PAYLOAD_COALESCE");

        tx_coalesce_mode = mode && !strcmp(mode, "1");
    }
    return tx_coalesce_mode;
}

/*
 * Input is the validated submission snapshot, including zero-length contexts.
 * Combine only exact adjacent payloads: no gaps, overlap or context crossing.
 * Stay within the DMA synchronizer's 16-page indexed lookup bound.
 */
static unsigned tx_payload_run(const uint64_t *address, const uint32_t *length,
                               unsigned start, unsigned count, uint64_t *size)
{
    uint64_t total, base, limit;
    unsigned n;

    *size = 0;
    if (start >= count || !length[start]) {
        return 0;
    }
    base = address[start];
    total = length[start];
    if (!base || base > UINT64_MAX - total) {
        return 0;
    }
    limit = 16 * 4096ULL - (base & 4095);
    for (n = start + 1; n < count; n++) {
        if (!length[n] || address[n] != base + total ||
            total > limit || length[n] > limit - total ||
            length[n] > UINT64_MAX - base - total) {
            break;
        }
        total += length[n];
    }
    *size = total;
    return n - start;
}

static int tx_idle_mode = -1;
static uint64_t tx_idle_serial;

static bool tx_idle_enabled(void)
{
    if (tx_idle_mode < 0) {
        const char *mode = getenv("GVM_DDEV_IAVF_TX_IDLE_SKIP");

        tx_idle_mode = mode && !strcmp(mode, "1");
    }
    return tx_idle_mode;
}

static void tx_idle_clear(DDevIAVFTXIdle *t)
{
    if (t->serial) {
        memset(t, 0, sizeof(*t));
    }
}

/* A submitted terminal data descriptor must request EOP and status writeback. */
static bool tx_idle_terminal(uint64_t command)
{
    return (command & 15) == 0 && (command & 0x30) == 0x30;
}

static void tx_idle_prepare(DDevIAVFTXIdle *t, uint64_t marker, uint64_t epoch,
                             uint64_t command)
{
    tx_idle_clear(t);
    if (!epoch || !tx_idle_terminal(command) || !tx_idle_enabled() ||
        tx_idle_serial == UINT64_MAX) {
        return;
    }
    t->marker = marker;
    t->epoch = epoch;
    t->serial = ++tx_idle_serial;
}

static void tx_idle_commit(DDevIAVFTXIdle *t, uint64_t epoch)
{
    if (!tx_idle_enabled() || !t->marker || !t->serial || !epoch ||
        t->epoch != epoch) {
        tx_idle_clear(t);
        return;
    }
    t->armed = true;
}

static bool tx_idle_valid(const DDevIAVFTXIdle *t, const DDevIAVFQueue *q,
                           uint64_t epoch, bool preparing)
{
    return t->armed && t->serial && epoch && t->epoch == epoch &&
           !preparing && q->tx_count && q->tx_count <= 4096 &&
           t->marker >= q->tx_iova &&
           t->marker - q->tx_iova < q->tx_count * 16ULL &&
           !((t->marker - q->tx_iova) & 15);
}

/*
 * Called only after successful publication of the complete validated snapshot.
 * Track every RS data descriptor; seeing the latest RS complete alone does not
 * prove earlier writebacks are visible. A new submission changes serial, so a
 * reentrant callback's snapshot cannot drain a later hardware submission.
 */
static void tx_idle_published(DDevIAVFTXIdle *t, const DDevIAVFQueue *q,
                               uint64_t epoch, bool preparing,
                               uint64_t serial, const uint8_t *snapshot)
{
    bool pending = false;

    if (!serial || t->serial != serial) {
        return;
    }
    if (!tx_idle_valid(t, q, epoch, preparing)) {
        tx_idle_clear(t);
        return;
    }
    for (unsigned i = 0; i < q->tx_count; i++) {
        uint64_t word = ldq_le_p(snapshot + i * 16 + 8);
        uint64_t bit = UINT64_C(1) << (i % 64);
        unsigned type = word & 15;

        if (type == 0 && (word & 0x20)) {
            t->pending[i / 64] |= bit;
        } else if (type == 15) {
            t->pending[i / 64] &= ~bit;
        }
    }
    for (unsigned i = 0; i < (q->tx_count + 63) / 64; i++) {
        pending |= t->pending[i] != 0;
    }
    t->drained = !pending &&
        (ldq_le_p(snapshot + t->marker - q->tx_iova + 8) & 15) == 15;
}

typedef struct DDevIAVFRXSlot {
    uint64_t iova, first_generation, last_generation;
} DDevIAVFRXSlot;

typedef struct DDevIAVFCompletion {
    DDevIAVFRXSlot *rx_slot;
    uint8_t *rx_snapshot, *tx_snapshot;
    unsigned rx_next;
    bool seeded;
} DDevIAVFCompletion;

typedef struct DDevIAVFPhysicalData {
    uint16_t deferred_rx[VF_QUEUE_COUNT];
    uint16_t prepared_rx[VF_QUEUE_COUNT], prepared_tx[VF_QUEUE_COUNT];
    uint16_t deferred_mask, rx_prepared_mask, tx_prepared_mask;
} DDevIAVFPhysicalData;

struct DDevIAVFQueues {
    uint64_t asq_base, arq_base, epoch;
    uint16_t asq_count, arq_count, asq_next, arq_next;
    bool asq_enabled, arq_enabled, pending, ambiguous;
    uint16_t pending_mask, valid_mask;
    DDevIAVFQueue candidate[VF_QUEUE_COUNT], queue[VF_QUEUE_COUNT];
    uint16_t vsi, enabled_rx, enabled_tx, pending_rx, pending_tx;
    bool enable_pending;
    uint16_t rx_tail[VF_QUEUE_COUNT], rx_tail_known;
    uint8_t submit_desc[4096 * 32];
    uint64_t submit_payload[4096];
    uint16_t tx_tail[VF_QUEUE_COUNT], tx_tail_known;
    uint32_t tx_length[4096];
    DDevIAVFCompletion completion[VF_QUEUE_COUNT];
    uint8_t *completion_payload;
    DDevIAVFPhysicalData physical;
    DDevIAVFTXIdle tx_idle[VF_QUEUE_COUNT];
};


/*
 * A single-page ring has one registration identity. Unrelated payload mappings
 * must not invalidate its published drain state. Compare both endpoints to
 * reject partial registrations. Multi-page rings retain the global epoch until
 * every participating registration can be tracked without losing invalidation.
 */
static uint64_t tx_idle_registration(VFIODevice *dev, const DDevIAVFQueue *q)
{
    uint64_t size, last, first_generation, last_generation;

    if (!q->tx_count || q->tx_count > 4096) {
        return 0;
    }
    size = q->tx_count * 16ULL;
    if (q->tx_iova > UINT64_MAX - (size - 1)) {
        return 0;
    }
    last = q->tx_iova + size - 1;
    if (q->tx_iova / 4096 != last / 4096) {
        return ddev_vfio_dma_epoch(dev->bcontainer);
    }
    first_generation = ddev_vfio_dma_page_generation(dev->bcontainer,
                                                     q->tx_iova);
    last_generation = ddev_vfio_dma_page_generation(dev->bcontainer, last);
    return first_generation && first_generation == last_generation ?
        first_generation : 0;
}

static void completion_free(DDevIAVFQueues *s)
{
    memset(s->tx_idle, 0, sizeof(s->tx_idle));
    g_clear_pointer(&s->completion_payload, g_free);
    for (unsigned i = 0; i < VF_QUEUE_COUNT; i++) {
        DDevIAVFCompletion *c = &s->completion[i];

        g_free(c->rx_slot);
        g_free(c->rx_snapshot);
        g_free(c->tx_snapshot);
        memset(c, 0, sizeof(*c));
    }
}

static void completion_init(DDevIAVFQueues *s)
{
    completion_free(s);
    s->completion_payload = g_malloc(8192);
    for (unsigned i = 0; i < VF_QUEUE_COUNT; i++) {
        DDevIAVFQueue *q = &s->queue[i];
        DDevIAVFCompletion *c = &s->completion[i];

        if (!(s->valid_mask & (1U << i))) {
            continue;
        }
        c->rx_slot = g_new0(DDevIAVFRXSlot, q->rx_count);
        c->rx_snapshot = g_malloc(q->rx_count * 32ULL);
        c->tx_snapshot = g_malloc(q->tx_count * 16ULL);
    }
}

static bool rx_slot_set(VFIODevice *dev, const DDevIAVFQueue *q,
                        DDevIAVFRXSlot *slot, uint64_t iova)
{
    uint64_t last;

    *slot = (DDevIAVFRXSlot) { .iova = iova };
    if (!iova || !q->rx_buffer_size || q->rx_buffer_size > 4096 ||
        iova > UINT64_MAX - q->rx_buffer_size) {
        return false;
    }
    last = iova + q->rx_buffer_size - 1;
    slot->first_generation = ddev_vfio_dma_page_generation(dev->bcontainer,
                                                          iova);
    /* Page-indexed registrations have one generation for the whole 4KiB. */
    slot->last_generation = iova / 4096 == last / 4096 ?
        slot->first_generation :
        ddev_vfio_dma_page_generation(dev->bcontainer, last);
    return slot->first_generation && slot->last_generation;
}

static bool rx_slot_valid(VFIODevice *dev, const DDevIAVFQueue *q,
                          const DDevIAVFRXSlot *slot)
{
    uint64_t first_generation, last, last_generation;

    if (!slot->iova || !slot->first_generation || !q->rx_buffer_size ||
        q->rx_buffer_size > 4096 ||
        slot->iova > UINT64_MAX - q->rx_buffer_size) {
        return false;
    }
    first_generation = ddev_vfio_dma_page_generation(dev->bcontainer,
                                                     slot->iova);
    if (slot->first_generation != first_generation) {
        return false;
    }
    last = slot->iova + q->rx_buffer_size - 1;
    /* Still validate both saved endpoints; retain no lookup across calls. */
    last_generation = slot->iova / 4096 == last / 4096 ?
        first_generation :
        ddev_vfio_dma_page_generation(dev->bcontainer, last);
    return slot->last_generation == last_generation;
}

/* Capture addresses before ENABLE_QUEUES can let hardware erase them. */
static void completion_seed_rx(VFIODevice *dev, DDevIAVFQueues *s, unsigned id)
{
    DDevIAVFQueue *q = &s->queue[id];
    DDevIAVFCompletion *c = &s->completion[id];

    c->seeded = false;
    c->rx_next = 0;
    if (!c->rx_slot || q->rx_buffer_size > 4096) {
        return;
    }
    memset(c->rx_slot, 0, q->rx_count * sizeof(*c->rx_slot));
    for (unsigned n = 0; n < q->rx_count; n++) {
        uint8_t desc[32];
        uint64_t address;

        if (ddev_vfio_dma_read_baseline(dev->bcontainer, q->rx_iova + n * 32ULL,
                                        desc, sizeof(desc)) ||
            ldq_le_p(desc + 8)) {
            return;
        }
        address = ldq_le_p(desc);
        if (address && !rx_slot_set(dev, q, &c->rx_slot[n], address)) {
            return;
        }
    }
    c->seeded = true;
}

/* Harvest rearmed slots after CPU submission but before the physical tail. */
static void completion_refresh_rx(VFIODevice *dev, DDevIAVFQueues *s,
                                   unsigned id, uint32_t tail)
{
    DDevIAVFQueue *q = &s->queue[id];
    DDevIAVFCompletion *c = &s->completion[id];
    unsigned start, count;

    if (!c->seeded || tail >= q->rx_count) {
        return;
    }
    if (s->rx_tail_known & (1U << id)) {
        start = s->rx_tail[id];
        count = (tail + q->rx_count - start) % q->rx_count;
    } else {
        start = 0;
        count = q->rx_count;
    }
    for (unsigned n = 0; n < count; n++) {
        unsigned slot = (start + n) % q->rx_count;
        uint8_t desc[32];

        /*
         * The tail is the exclusive next_to_use sentinel. Native iavf clears
         * its status but may retain hardware RSS writeback in qword 0. On the
         * first tail, do not mistake that unposted slot for a DMA address.
         * Subsequent [old_tail, new_tail) ranges already exclude it.
         */
        if (!(s->rx_tail_known & (1U << id)) && slot == tail) {
            continue;
        }
        if (ddev_vfio_dma_read_baseline(dev->bcontainer,
                         q->rx_iova + slot * 32ULL, desc, sizeof(desc))) {
            c->seeded = false;
            return;
        }
        /* The first tail may also cover already completed or unused slots. */
        if (ldq_le_p(desc + 8)) {
            if (s->rx_tail_known & (1U << id)) {
                c->seeded = false;
                return;
            }
            continue;
        }
        uint64_t address = ldq_le_p(desc);
        if (!address && !(s->rx_tail_known & (1U << id))) {
            continue;
        }
        if (!rx_slot_set(dev, q, &c->rx_slot[slot], address)) {
            c->seeded = false;
            return;
        }
    }
}

/*
 * Full DMA publication can let the guest consume slots before the next scoped
 * interrupt. Advance the cache from published baselines before a tail's CPU
 * submission clears those completion flags; never resample hardware here.
 */
void ddev_iavf_reconcile_completion(VFIODevice *dev)
{
    DDevIAVFQueues *s = dev->ddev_iavf_queues;

    if (!s) {
        return;
    }
    for (unsigned id = 0; id < VF_QUEUE_COUNT; id++) {
        DDevIAVFQueue *q = &s->queue[id];
        DDevIAVFCompletion *c = &s->completion[id];

        if (!(s->valid_mask & s->enabled_rx & (1U << id)) || !c->seeded) {
            continue;
        }
        for (unsigned n = 0; n < q->rx_count; n++) {
            DDevIAVFRXSlot *slot = &c->rx_slot[c->rx_next];
            uint8_t status[8];

            if (!slot->iova) {
                break;
            }
            if (!rx_slot_valid(dev, q, slot) ||
                ddev_vfio_dma_read_baseline(dev->bcontainer,
                   q->rx_iova + c->rx_next * 32ULL + 8, status, sizeof(status))) {
                c->seeded = false;
                break;
            }
            if (!(ldq_le_p(status) & 1)) {
                break;
            }
            memset(slot, 0, sizeof(*slot));
            c->rx_next = (c->rx_next + 1) % q->rx_count;
        }
    }
}

static void queues_invalidate(DDevIAVFQueues *s)
{
    completion_free(s);
    s->pending = false;
    s->pending_mask = 0;
    s->valid_mask = 0;
    s->enabled_rx = s->enabled_tx = 0;
    s->pending_rx = s->pending_tx = 0;
    s->enable_pending = false;
    s->rx_tail_known = s->tx_tail_known = 0;
    s->physical.rx_prepared_mask = s->physical.tx_prepared_mask = 0;
    /* Deferred initial RX tails must survive the CONFIG request and its ACK. */
}

void ddev_iavf_reset(VFIODevice *dev)
{
    if (dev->ddev_iavf_queues) {
        completion_free(dev->ddev_iavf_queues);
        memset(dev->ddev_iavf_queues, 0, sizeof(DDevIAVFQueues));
    }
}

void ddev_iavf_free(VFIODevice *dev)
{
    if (dev->ddev_iavf_queues) {
        completion_free(dev->ddev_iavf_queues);
    }
    g_free(dev->ddev_iavf_queues);
    dev->ddev_iavf_queues = NULL;
}

static DDevIAVFQueues *queues_get(VFIODevice *dev)
{
    DDevIAVFQueues *s;

    /* Physical queue bases are programmed before their first active pool. */
    if (!dev->ddev_iavf_irq_control || !dev->bcontainer ||
        (!dev->bcontainer->ddev_dma && !dev->bcontainer->ddev_ram)) {
        return NULL;
    }
    if (!dev->ddev_iavf_queues) {
        dev->ddev_iavf_queues = g_new0(DDevIAVFQueues, 1);
    }
    s = dev->ddev_iavf_queues;
    s->epoch = ddev_vfio_dma_epoch(dev->bcontainer);
    return s;
}

static bool range_intersects(hwaddr iova, uint64_t size,
                             hwaddr base, uint64_t len)
{
    return len && (iova >= base ? iova - base < len : base - iova < size);
}

void ddev_iavf_dma_invalidate_container(VFIOContainerBase *bc,
                                       hwaddr iova, uint64_t size)
{
    VFIODevice *dev;

    QLIST_FOREACH(dev, &bc->device_list, container_next) {
        DDevIAVFQueues *s = dev->ddev_iavf_queues;

        if (!s) {
            continue;
        }
        if (!size ||
            range_intersects(iova, size, s->asq_base,
                             s->asq_count * AQ_DESC_SIZE) ||
            range_intersects(iova, size, s->arq_base,
                             s->arq_count * AQ_DESC_SIZE)) {
            ddev_iavf_reset(dev);
            continue;
        }
        for (unsigned i = 0; i < VF_QUEUE_COUNT; i++) {
            const DDevIAVFQueue *q = s->pending ? &s->candidate[i] :
                                                &s->queue[i];
            unsigned mask = s->pending ? s->pending_mask : s->valid_mask;

            if ((mask & (1U << i)) &&
                (range_intersects(iova, size, q->tx_iova, q->tx_count * 16ULL) ||
                 range_intersects(iova, size, q->rx_iova, q->rx_count * 32ULL))) {
                /* Do not associate an old ACK with a later candidate. */
                s->ambiguous |= s->pending || s->enable_pending;
                queues_invalidate(s);
                break;
            }
        }
    }
}

static bool queues_covered(VFIODevice *dev, DDevIAVFQueues *s)
{
    for (unsigned i = 0; i < VF_QUEUE_COUNT; i++) {
        DDevIAVFQueue *q = &s->candidate[i];

        if ((s->pending_mask & (1U << i)) &&
            (!ddev_vfio_dma_range_covered(dev->bcontainer, q->tx_iova,
                                          q->tx_count * 16ULL) ||
             !ddev_vfio_dma_range_covered(dev->bcontainer, q->rx_iova,
                                          q->rx_count * 32ULL))) {
            return false;
        }
    }
    return true;
}

/* virtchnl v1 also retains a legacy extra queue-pair-sized trailing slot. */
static bool queue_config_parse(DDevIAVFQueue *candidate, uint16_t *out_mask,
                                uint16_t *out_vsi, const uint8_t *msg,
                                size_t len)
{
    unsigned pairs;
    uint16_t mask = 0, vsi;

    if (len < 8) {
        return false;
    }
    vsi = lduw_le_p(msg);
    pairs = lduw_le_p(msg + 2);
    if (!pairs || pairs > VF_QUEUE_COUNT ||
        (len != 8 + pairs * 64 && len != 72 + pairs * 64)) {
        return false;
    }
    for (unsigned i = 0; i < pairs; i++) {
        const uint8_t *tx = msg + 8 + i * 64;
        const uint8_t *rx = tx + 24;
        unsigned id = lduw_le_p(tx + 2);
        DDevIAVFQueue q = {
            .tx_count = lduw_le_p(tx + 4),
            .tx_iova = ldq_le_p(tx + 8),
            .rx_count = ldl_le_p(rx + 4),
            .rx_buffer_size = ldl_le_p(rx + 12),
            .rx_iova = ldq_le_p(rx + 24),
        };

        if (id >= VF_QUEUE_COUNT || mask & (1U << id) ||
            lduw_le_p(tx) != vsi || lduw_le_p(rx) != vsi ||
            lduw_le_p(rx + 2) != id ||
            lduw_le_p(tx + 6) || ldq_le_p(tx + 16) ||
            lduw_le_p(rx + 8) || lduw_le_p(rx + 10) || rx[21] ||
            !q.tx_count || q.tx_count > 4096 || q.tx_count % 8 ||
            !q.rx_count || q.rx_count > 4096 || q.rx_count % 32 ||
            !q.tx_iova || q.tx_iova % 128 ||
            !q.rx_iova || q.rx_iova % 128 ||
            q.tx_iova > UINT64_MAX - q.tx_count * 16ULL ||
            q.rx_iova > UINT64_MAX - q.rx_count * 32ULL ||
            !q.rx_buffer_size || q.rx_buffer_size > 65536) {
            return false;
        }
        candidate[id] = q;
        mask |= 1U << id;
    }
    *out_mask = mask;
    *out_vsi = vsi;
    return true;
}

static bool queues_parse(DDevIAVFQueues *s, const uint8_t *msg, size_t len)
{
    return queue_config_parse(s->candidate, &s->pending_mask, &s->vsi, msg, len);
}

static void observe_request(VFIODevice *dev, DDevIAVFQueues *s,
                             const uint8_t *desc)
{
    unsigned op = ldl_le_p(desc + 8);

    if (lduw_le_p(desc + 2) != 0x0801) {
        queues_invalidate(s);
        return;
    }
    if (op == 2 || op == 4 || op == 5 || op == 9 || op == 29) {
        queues_invalidate(s);
    }
    if (op == 2 || op == 9 || op == 29) {
        s->physical.deferred_mask = 0;
    }
    if (op == 2) {
        s->ambiguous = false;
    }
    if (op == 8) {
        uint8_t msg[12];
        uint64_t addr = (uint64_t)(uint32_t)ldl_le_p(desc + 24) << 32 |
                        (uint32_t)ldl_le_p(desc + 28);
        uint32_t rx, tx;

        if (s->pending || s->enable_pending || s->ambiguous) {
            queues_invalidate(s);
            s->ambiguous = true;
            return;
        }
        if (!s->valid_mask || lduw_le_p(desc + 4) != sizeof(msg) ||
            !(lduw_le_p(desc) & 0x1000) ||
            ddev_vfio_dma_read_baseline(dev->bcontainer, addr, msg, sizeof(msg)) ||
            lduw_le_p(msg) != s->vsi || lduw_le_p(msg + 2)) {
            queues_invalidate(s);
            return;
        }
        rx = (uint32_t)ldl_le_p(msg + 4);
        tx = (uint32_t)ldl_le_p(msg + 8);
        if (!(rx | tx) || ((rx | tx) & ~s->valid_mask)) {
            queues_invalidate(s);
            return;
        }
        for (unsigned id = 0; id < VF_QUEUE_COUNT; id++) {
            if (rx & (1U << id)) {
                completion_seed_rx(dev, s, id);
            }
        }
        s->pending_rx = rx;
        s->pending_tx = tx;
        s->enable_pending = true;
    }
    if (op == 6) {
        unsigned len = lduw_le_p(desc + 4);
        uint64_t addr = (uint64_t)(uint32_t)ldl_le_p(desc + 24) << 32 |
                        (uint32_t)ldl_le_p(desc + 28);
        uint8_t msg[72 + VF_QUEUE_COUNT * 64];

        if (s->pending || s->enable_pending || s->ambiguous) {
            queues_invalidate(s);
            s->ambiguous = true;
            return;
        }
        queues_invalidate(s);
        if (!(lduw_le_p(desc) & 0x1000) || len > sizeof(msg) ||
            ddev_vfio_dma_read_baseline(dev->bcontainer, addr, msg, len) ||
            !queues_parse(s, msg, len) || !queues_covered(dev, s)) {
            return;
        }
        s->pending = true;
    }
}

void ddev_iavf_observe_write(VFIODevice *dev, hwaddr addr, uint32_t value)
{
    DDevIAVFQueues *s;

    if (addr <= 0x3c && !(addr & 3)) {
        unsigned id = addr / 4;
        s = dev->ddev_iavf_queues;
        if (s && (s->valid_mask & s->enabled_tx & (1U << id))) {
            if (!(s->physical.tx_prepared_mask & (1U << id)) ||
                s->physical.prepared_tx[id] != value) {
                tx_idle_clear(&s->tx_idle[id]);
            }
            if (value < s->queue[id].tx_count) {
                s->tx_tail[id] = value;
                s->tx_tail_known |= 1U << id;
            } else {
                s->tx_tail_known &= ~(1U << id);
            }
        }
        return;
    }
    if (addr >= 0x2000 && addr <= 0x203c && !(addr & 3)) {
        unsigned id = (addr - 0x2000) / 4;
        s = dev->ddev_iavf_queues;
        if (s && (s->valid_mask & s->enabled_rx & (1U << id))) {
            if (value < s->queue[id].rx_count) {
                completion_refresh_rx(dev, s, id, value);
                s->rx_tail[id] = value;
                s->rx_tail_known |= 1U << id;
            } else {
                s->rx_tail_known &= ~(1U << id);
            }
        }
        return;
    }
    if (addr != 0x7c00 && addr != 0x7800 && addr != 0x6800 &&
        addr != 0x6c00 && addr != 0x6000 && addr != 0x8000 &&
        addr != 0x8400) {
        return;
    }
    s = queues_get(dev);
    if (!s) {
        return;
    }
    switch (addr) {
    case 0x7c00:
        queues_invalidate(s);
        s->asq_base = (s->asq_base & ~UINT64_C(0xffffffff)) | value;
        s->asq_next = 0;
        s->ambiguous = false;
        break;
    case 0x7800:
        queues_invalidate(s);
        s->asq_base = (s->asq_base & UINT32_MAX) | (uint64_t)value << 32;
        s->asq_next = 0;
        s->ambiguous = false;
        break;
    case 0x6800:
        queues_invalidate(s);
        s->asq_count = value & 0x3ff;
        s->asq_enabled = value & (1U << 31);
        s->asq_next = 0;
        s->ambiguous = false;
        break;
    case 0x6c00:
        queues_invalidate(s);
        s->arq_base = (s->arq_base & ~UINT64_C(0xffffffff)) | value;
        s->arq_next = 0;
        break;
    case 0x6000:
        queues_invalidate(s);
        s->arq_base = (s->arq_base & UINT32_MAX) | (uint64_t)value << 32;
        s->arq_next = 0;
        break;
    case 0x8000:
        queues_invalidate(s);
        s->arq_count = value & 0x3ff;
        s->arq_enabled = value & (1U << 31);
        s->arq_next = 0;
        break;
    case 0x8400:
        if (!s->asq_enabled || !s->asq_base ||
            !s->asq_count || s->asq_count >= AQ_MAX_COUNT ||
            value >= s->asq_count || s->asq_next >= s->asq_count ||
            s->asq_base > UINT64_MAX - s->asq_count * AQ_DESC_SIZE) {
            queues_invalidate(s);
            return;
        }
        while (s->asq_next != value) {
            uint8_t desc[AQ_DESC_SIZE];

            if (ddev_vfio_dma_read_baseline(dev->bcontainer,
                    s->asq_base + s->asq_next * AQ_DESC_SIZE,
                    desc, sizeof(desc))) {
                queues_invalidate(s);
                s->asq_next = value;
                return;
            }
            observe_request(dev, s, desc);
            s->asq_next = (s->asq_next + 1) % s->asq_count;
        }
        break;
    }
}

void ddev_iavf_observe_completion(VFIODevice *dev)
{
    DDevIAVFQueues *s = queues_get(dev);
    unsigned count;

    if (!s || !s->arq_enabled || !s->arq_base ||
        !s->arq_count || s->arq_count >= AQ_MAX_COUNT ||
        s->arq_base > UINT64_MAX - s->arq_count * AQ_DESC_SIZE) {
        return;
    }
    for (count = 0; count < s->arq_count; count++) {
        uint8_t desc[AQ_DESC_SIZE];
        unsigned op;

        if (ddev_vfio_dma_read_baseline(dev->bcontainer,
                s->arq_base + s->arq_next * AQ_DESC_SIZE,
                desc, sizeof(desc))) {
            queues_invalidate(s);
            return;
        }
        if (!(lduw_le_p(desc) & 1)) {
            break;
        }
        op = ldl_le_p(desc + 8);
        if (lduw_le_p(desc + 2) != 0x0801 &&
            lduw_le_p(desc + 2) != 0x0802) {
            queues_invalidate(s);
        } else if (op == 6) {
            if (s->pending && !s->ambiguous &&
                !(lduw_le_p(desc) & 4) && !lduw_le_p(desc + 6) &&
                !ldl_le_p(desc + 12) && queues_covered(dev, s)) {
                memcpy(s->queue, s->candidate, sizeof(s->queue));
                s->valid_mask = s->pending_mask;
                completion_init(s);
                error_report("Distributed device iavf %s queue config observed mask=0x%x",
                             dev->name, s->valid_mask);
            } else {
                s->valid_mask = 0;
            }
            s->pending = false;
            s->pending_mask = 0;
        } else if (op == 8) {
            if (s->enable_pending && !s->ambiguous && s->valid_mask &&
                !(lduw_le_p(desc) & 4) && !lduw_le_p(desc + 6) &&
                !ldl_le_p(desc + 12)) {
                s->enabled_rx |= s->pending_rx;
                s->enabled_tx |= s->pending_tx;
            } else {
                queues_invalidate(s);
            }
            s->enable_pending = false;
            s->pending_rx = s->pending_tx = 0;
        } else if (op == 17) {
            uint8_t event[4];
            uint64_t addr = (uint64_t)(uint32_t)ldl_le_p(desc + 24) << 32 |
                            (uint32_t)ldl_le_p(desc + 28);

            if (lduw_le_p(desc + 4) < sizeof(event) ||
                ddev_vfio_dma_read_baseline(dev->bcontainer, addr,
                                            event, sizeof(event)) ||
                ldl_le_p(event) == 2 || ldl_le_p(event) == 3) {
                queues_invalidate(s);
            }
        }
        s->arq_next = (s->arq_next + 1) % s->arq_count;
    }
    if (count == s->arq_count) {
        queues_invalidate(s);
        s->ambiguous = true;
    }
}


/*
 * Native iavf replenishes [old next_to_use, new next_to_use), and clears the
 * next descriptor's status qword. Stage all payload coverage before publishing
 * any bytes; preserve RX page reuse by merging payloads as well as descriptors.
 * The caller has already published device completions, including late DMA.
 */
int ddev_iavf_submit_rx(VFIODevice *dev, hwaddr addr, uint32_t value)
{
    static int scoped = -1;
    DDevIAVFQueues *s;
    DDevIAVFQueue *q;
    unsigned id, count, old, first;
    uint8_t *desc;
    uint64_t *payload;
    int ret;

    if (addr < 0x2000 || addr > 0x203c || (addr & 3) ||
        !dev->ddev_iavf_irq_control) {
        return 0;
    }
    if (scoped < 0) {
        const char *mode = getenv("GVM_DDEV_IAVF_RX_SCOPED");
        scoped = !mode || strcmp(mode, "0");
    }
    if (!scoped) {
        return 0;
    }
    s = dev->ddev_iavf_queues;
    id = (addr - 0x2000) / 4;
    if (!s || !(s->valid_mask & s->enabled_rx & s->rx_tail_known &
                (1U << id)) || s->pending || s->enable_pending || s->ambiguous) {
        return 0;
    }
    q = &s->queue[id];
    desc = s->submit_desc;
    payload = s->submit_payload;
    old = s->rx_tail[id];
    if (value >= q->rx_count || old >= q->rx_count || value == old) {
        return 0;
    }
    count = (value + q->rx_count - old) % q->rx_count;
    first = MIN(count, q->rx_count - old);
    ret = ddev_vfio_dma_read_cpu(dev->bcontainer, q->rx_iova + old * 32ULL,
                                 desc, first * 32ULL);
    if (!ret && first < count) {
        ret = ddev_vfio_dma_read_cpu(dev->bcontainer, q->rx_iova,
                                     desc + first * 32, (count - first) * 32ULL);
    }
    if (ret) {
        return ret == -ENOENT ? 0 : ret;
    }
    for (unsigned i = 0; i < count; i++) {
        /* Header split, non-native layouts, and unmapped buffers fall back. */
        payload[i] = ldq_le_p(desc + i * 32);
        if (ldq_le_p(desc + i * 32 + 8) || !payload[i] ||
            !ddev_vfio_dma_range_covered(dev->bcontainer, payload[i],
                                          q->rx_buffer_size)) {
            return 0;
        }
    }
    if (!ddev_vfio_dma_range_covered(dev->bcontainer, q->rx_iova,
                                      q->rx_count * 32ULL)) {
        return 0;
    }
    for (unsigned i = 0; i < count; i++) {
        ret = ddev_vfio_dma_sync_to_device_range(dev->bcontainer, payload[i],
                                                 q->rx_buffer_size);
        if (ret) {
            return ret;
        }
    }
    /* Publish payloads first, then descriptors, before the physical tail. */
    ret = ddev_vfio_dma_sync_to_device_range(dev->bcontainer,
                            q->rx_iova + old * 32ULL, first * 32ULL);
    if (!ret && first < count) {
        ret = ddev_vfio_dma_sync_to_device_range(dev->bcontainer, q->rx_iova,
                                                 (count - first) * 32ULL);
    }
    if (!ret) {
        ret = ddev_vfio_dma_sync_to_device_range(dev->bcontainer,
                                         q->rx_iova + value * 32ULL + 8, 8);
    }
    return ret ? ret : 1;
}


/*
 * Native iavf TX tails cover [old next_to_use,new next_to_use). Data descriptors
 * contain a 64-bit IOVA and a 14-bit byte count; context descriptors carry no
 * payload address. Preflight every data fragment, including mapped-page splits,
 * then publish its bytes before the corresponding descriptor batch.
 */
int ddev_iavf_submit_tx(VFIODevice *dev, hwaddr addr, uint32_t value)
{
    static int scoped = -1;
    DDevIAVFQueues *s;
    DDevIAVFQueue *q;
    unsigned id, count, old, first;
    uint8_t *desc;
    uint64_t *payload;
    uint32_t *length;
    int ret;

    if (addr > 0x3c || (addr & 3) || !dev->ddev_iavf_irq_control) {
        return 0;
    }
    if (scoped < 0) {
        const char *mode = getenv("GVM_DDEV_IAVF_TX_SCOPED");
        scoped = !mode || strcmp(mode, "0");
    }
    if (!scoped) {
        return 0;
    }
    s = dev->ddev_iavf_queues;
    id = addr / 4;
    if (!s || !(s->valid_mask & s->enabled_tx & s->tx_tail_known &
                (1U << id)) || s->pending || s->enable_pending || s->ambiguous) {
        return 0;
    }
    q = &s->queue[id];
    desc = s->submit_desc;
    payload = s->submit_payload;
    length = s->tx_length;
    old = s->tx_tail[id];
    if (value >= q->tx_count || old >= q->tx_count || value == old) {
        return 0;
    }
    count = (value + q->tx_count - old) % q->tx_count;
    first = MIN(count, q->tx_count - old);
    ret = ddev_vfio_dma_read_cpu(dev->bcontainer, q->tx_iova + old * 16ULL,
                                 desc, first * 16ULL);
    if (!ret && first < count) {
        ret = ddev_vfio_dma_read_cpu(dev->bcontainer, q->tx_iova,
                                     desc + first * 16, (count - first) * 16ULL);
    }
    if (ret) {
        return ret == -ENOENT ? 0 : ret;
    }
    for (unsigned i = 0; i < count; i++) {
        const uint8_t *d = desc + i * 16;
        uint64_t command = ldq_le_p(d + 8);
        unsigned type = command & 15;

        length[i] = 0;
        if (type == 1) {
            /* Native TSO/VLAN/tunnel context has no external DMA address. */
            if (lduw_le_p(d + 6) ||
                (((command >> 4) & 0xffff) & ~0x7fU) ||
                (command & ((UINT64_C(0x3ff) << 20) |
                            (UINT64_C(3) << 48)))) {
                return 0;
            }
            continue;
        }
        if (type != 0) {
            return 0;
        }
        payload[i] = ldq_le_p(d);
        length[i] = (command >> 34) & 0x3fff;
        if (!payload[i] || !length[i] ||
            !ddev_vfio_dma_range_covered(dev->bcontainer, payload[i], length[i])) {
            return 0;
        }
    }
    if (!ddev_vfio_dma_range_covered(dev->bcontainer, q->tx_iova,
                                     q->tx_count * 16ULL)) {
        return 0;
    }
    for (unsigned i = 0; i < count; i++) {
        if (!length[i]) {
            continue;
        }
        ret = ddev_vfio_dma_sync_to_device_range(dev->bcontainer,
                                                 payload[i], length[i]);
        if (ret) {
            return ret;
        }
    }
    ret = ddev_vfio_dma_sync_to_device_range(dev->bcontainer,
                              q->tx_iova + old * 16ULL, first * 16ULL);
    if (!ret && first < count) {
        ret = ddev_vfio_dma_sync_to_device_range(dev->bcontainer, q->tx_iova,
                                                 (count - first) * 16ULL);
    }
    return ret ? ret : 1;
}

static bool payload_intersects_descriptors(DDevIAVFQueues *s, uint64_t iova,
                                            uint32_t size)
{
    if (range_intersects(iova, size, s->asq_base,
                         s->asq_count * AQ_DESC_SIZE) ||
        range_intersects(iova, size, s->arq_base,
                         s->arq_count * AQ_DESC_SIZE)) {
        return true;
    }
    for (unsigned id = 0; id < VF_QUEUE_COUNT; id++) {
        DDevIAVFQueue *q = &s->queue[id];

        if ((s->valid_mask & (1U << id)) &&
            (range_intersects(iova, size, q->rx_iova, q->rx_count * 32ULL) ||
             range_intersects(iova, size, q->tx_iova, q->tx_count * 16ULL))) {
            return true;
        }
    }
    return false;
}

static bool tx_snapshot_types_valid(const uint8_t *snapshot, unsigned count)
{
    unsigned n = 0;

    /*
     * Pack four little-endian descriptor type bytes into independent lanes.
     * Rotating each nibble by one maps supported types 15/0/1 to 0/1/2.
     * Adding 125 sets bit 7 exactly for unsupported rotated values 3..15.
     * Both additions stay below 256, so carries cannot cross byte lanes.
     */
    for (; count - n >= 4; n += 4) {
        const uint8_t *p = snapshot + n * 16 + 8;
        uint32_t types = (p[0] & 15) | ((p[16] & 15) << 8) |
                         ((p[32] & 15) << 16) | ((p[48] & 15) << 24);
        uint32_t rotated = (types + UINT32_C(0x01010101)) &
                           UINT32_C(0x0f0f0f0f);

        if ((rotated + UINT32_C(0x7d7d7d7d)) & UINT32_C(0x80808080)) {
            return false;
        }
    }
    for (; n < count; n++) {
        unsigned type = snapshot[n * 16 + 8] & 15;

        if (type != 0 && type != 1 && type != 15) {
            return false;
        }
    }
    return true;
}

/*
 * Data-vector interrupts and native data doorbells need only data queues.
 * Control-vector interrupts and unknown operations retain the full DMA path.
 * Capture every completion descriptor before publishing any payload, then
 * publish those immutable descriptors only after all selected payloads.
 */
/*
 * Packet-only RX queues use LENGTH_PBUF after DD. Retain a 128-byte-aligned
 * prefix (including short-packet padding), bounded by the posted capacity.
 * Unsupported/error/multi-buffer completions keep the original full range.
 * Full registration, generation and alias validation remains in the caller.
 */
static uint64_t rx_payload_size(const uint8_t *snapshot, uint64_t capacity,
                                 bool bounded)
{
    uint64_t word = ldq_le_p(snapshot + 8);
    uint64_t length = (word >> 38) & 0x3fff;

    if (!bounded || (word & 3) != 3 || (word & (0xffULL << 19)) ||
        (word >> 52) || !length || length > capacity) {
        return capacity;
    }
    return MIN(capacity, ROUND_UP(length, 128));
}

int ddev_iavf_sync_data_completion(VFIODevice *dev)
{
    static int scoped = -1, descriptor_paired = -1, payload_bounded = -1;
    bool bounded, idle = tx_idle_enabled();
    uint16_t skip_tx = 0;
    uint64_t tx_serial[VF_QUEUE_COUNT] = { 0 };
    DDevIAVFQueues *s = dev->ddev_iavf_queues;
    unsigned done[VF_QUEUE_COUNT] = { 0 }, devices = 0;
    VFIODevice *member;
    int ret;

    if (scoped < 0) {
        const char *mode = getenv("GVM_DDEV_IAVF_COMPLETION_SCOPED");

        scoped = !mode || strcmp(mode, "0");
    }
    if (descriptor_paired < 0) {
        const char *mode = getenv("GVM_DDEV_VFIO_RX_DESC_READ_PAIR");

        descriptor_paired = mode && !strcmp(mode, "1");
    }
    if (payload_bounded < 0) {
        const char *mode = getenv("GVM_DDEV_IAVF_RX_PAYLOAD_BOUNDED");

        payload_bounded = mode && !strcmp(mode, "1");
    }
    bounded = payload_bounded;
    if (!scoped || !dev->ddev_iavf_irq_control || !dev->bcontainer ||
        !s || !s->valid_mask || !(s->enabled_rx | s->enabled_tx) ||
        s->pending || s->enable_pending || s->ambiguous ||
        !s->completion_payload) {
        return 0;
    }
    /* A container shared with another device needs its complete DMA domain. */
    QLIST_FOREACH(member, &dev->bcontainer->device_list, container_next) {
        devices++;
    }
    if (devices != 1) {
        return 0;
    }
    ddev_iavf_reconcile_completion(dev);
    for (unsigned id = 0; id < VF_QUEUE_COUNT; id++) {
        DDevIAVFQueue *q = &s->queue[id];
        DDevIAVFCompletion *c = &s->completion[id];

        if (s->enabled_tx & (1U << id)) {
            if (!(s->valid_mask & (1U << id)) || !c->tx_snapshot ||
                !ddev_vfio_dma_page_generation(dev->bcontainer, q->tx_iova) ||
                !ddev_vfio_dma_range_covered(dev->bcontainer, q->tx_iova,
                                              q->tx_count * 16ULL)) {
                return 0;
            }
            DDevIAVFTXIdle *t = &s->tx_idle[id];

            if (idle && t->drained &&
                tx_idle_valid(t, q, tx_idle_registration(dev, q),
                               s->physical.tx_prepared_mask & (1U << id))) {
                skip_tx |= 1U << id;
            } else {
                tx_serial[id] = t->serial;
                ret = ddev_vfio_dma_read_pool(dev->bcontainer, q->tx_iova,
                                              c->tx_snapshot,
                                              q->tx_count * 16ULL);
                if (ret) {
                    return ret;
                }
                if (!tx_snapshot_types_valid(c->tx_snapshot, q->tx_count)) {
                    return 0;
                }
            }
        }
        if (!(s->enabled_rx & (1U << id))) {
            continue;
        }
        if (!(s->valid_mask & (1U << id)) || !c->seeded || !c->rx_slot ||
            !c->rx_snapshot || q->rx_buffer_size > 4096 ||
            !ddev_vfio_dma_page_generation(dev->bcontainer, q->rx_iova) ||
            !ddev_vfio_dma_range_covered(dev->bcontainer, q->rx_iova,
                                          q->rx_count * 32ULL)) {
            return 0;
        }
        for (unsigned n = 0; n < q->rx_count; n++) {
            unsigned slot = (c->rx_next + n) % q->rx_count;
            DDevIAVFRXSlot *posted = &c->rx_slot[slot];
            uint8_t *snapshot = c->rx_snapshot + slot * 32;
            uint64_t word;

            if (!posted->iova) {
                break;
            }
            if (!rx_slot_valid(dev, q, posted) ||
                payload_intersects_descriptors(s, posted->iova,
                                                 q->rx_buffer_size)) {
                c->seeded = false;
                return 0;
            }
            /*
             * DD precedes the immutable descriptor capture through dma_rmb(),
             * as in the native driver. The helper may reuse a native mapping
             * within this call; status must still match the captured word.
             */
            if (descriptor_paired) {
                ret = ddev_vfio_dma_read_rx_descriptor(dev->bcontainer,
                                    q->rx_iova + slot * 32ULL, snapshot, &word);
            } else {
                uint8_t status[8];

                ret = ddev_vfio_dma_read_pool(dev->bcontainer,
                                    q->rx_iova + slot * 32ULL + 8, status, 8);
                if (!ret) {
                    word = ldq_le_p(status);
                    if (word & 1) {
                        ret = ddev_vfio_dma_read_pool(dev->bcontainer,
                                    q->rx_iova + slot * 32ULL, snapshot, 32);
                    }
                }
            }
            if (ret) {
                return ret;
            }
            if (!(word & 1)) {
                break;
            }
            if (ldq_le_p(snapshot + 8) != word ||
                ((word >> 38) & 0x3fff) > q->rx_buffer_size ||
                (word >> 52)) {
                c->seeded = false;
                return 0;
            }
            done[id]++;
        }
    }
    /* No guest writes until every descriptor, lifetime and range is checked. */
    for (unsigned id = 0; id < VF_QUEUE_COUNT; id++) {
        DDevIAVFQueue *q = &s->queue[id];
        DDevIAVFCompletion *c = &s->completion[id];

        for (unsigned n = 0; n < done[id]; ) {
            unsigned slot = (c->rx_next + n) % q->rx_count;
            uint64_t address = c->rx_slot[slot].iova;
            uint64_t second = 0;
            uint64_t size = rx_payload_size(c->rx_snapshot + slot * 32,
                                             q->rx_buffer_size, bounded);
            bool pair = false;

            if (n + 1 < done[id]) {
                unsigned next = (slot + 1) % q->rx_count;

                second = c->rx_slot[next].iova;
                pair = size == rx_payload_size(c->rx_snapshot + next * 32,
                                                 q->rx_buffer_size, bounded) &&
                       (address >> 12) == (second >> 12) &&
                       (address & 4095) + q->rx_buffer_size <= 4096 &&
                       (second & 4095) + q->rx_buffer_size <= 4096 &&
                       MAX(address, second) - MIN(address, second) >=
                           q->rx_buffer_size;
            }
            ret = ddev_vfio_dma_read_pool(dev->bcontainer, address,
                                          s->completion_payload, size);
            if (!ret && pair) {
                ret = ddev_vfio_dma_read_pool(dev->bcontainer, second,
                                              s->completion_payload + size,
                                              size);
            }
            if (!ret) {
                ret = pair ?
                    ddev_vfio_dma_publish_rx_payload_pair(dev->bcontainer,
                            address, second, s->completion_payload, size) :
                    ddev_vfio_dma_publish_snapshot(dev->bcontainer, address,
                                             s->completion_payload, size);
            }
            if (ret) {
                return ret;
            }
            n += pair ? 2 : 1;
        }
    }
    for (unsigned id = 0; id < VF_QUEUE_COUNT; id++) {
        DDevIAVFQueue *q = &s->queue[id];
        DDevIAVFCompletion *c = &s->completion[id];

        if ((s->enabled_tx & (1U << id)) && !(skip_tx & (1U << id))) {
            ret = ddev_vfio_dma_publish_snapshot(dev->bcontainer, q->tx_iova,
                                          c->tx_snapshot, q->tx_count * 16ULL);
            if (ret) {
                return ret;
            }
            if (idle) {
                tx_idle_published(&s->tx_idle[id], q,
                                   tx_idle_registration(dev, q),
                                   s->physical.tx_prepared_mask & (1U << id),
                                   tx_serial[id], c->tx_snapshot);
            }
        }
        for (unsigned n = 0; n < done[id]; ) {
            unsigned slot = c->rx_next;
            uint64_t descriptor = q->rx_iova + slot * 32ULL;
            uint8_t *snapshot = c->rx_snapshot + slot * 32;
            unsigned count = MIN(done[id] - n, q->rx_count - slot);

            /* Bound the lease to one page and never cross the ring wrap. */
            count = MIN(count, MAX(1, (4096 - (descriptor & 4095)) / 32));
            ret = ddev_vfio_dma_publish_rx_descriptors(dev->bcontainer,
                                             descriptor, snapshot, count);
            if (ret) {
                return ret;
            }
            for (unsigned j = 0; j < count; j++) {
                memset(&c->rx_slot[slot + j], 0, sizeof(c->rx_slot[slot + j]));
            }
            c->rx_next = (slot + count) % q->rx_count;
            n += count;
        }
    }
    return 1;
}


typedef struct DDevAdminExtent {
    uint64_t start, end;
} DDevAdminExtent;

typedef struct DDevAdminSnapshot {
    hwaddr descriptor, payload;
    unsigned capacity;
    uint8_t desc[AQ_DESC_SIZE];
    uint8_t *bytes;
} DDevAdminSnapshot;

static int admin_extent_compare(const void *a, const void *b)
{
    const DDevAdminExtent *x = a, *y = b;

    return x->start < y->start ? -1 : x->start > y->start;
}

static bool admin_extent_add(VFIOContainerBase *bc, DDevAdminExtent *extent,
                              unsigned *count, hwaddr addr, uint64_t size)
{
    if (!ddev_vfio_ram_identity_range(bc, addr, size)) {
        return false;
    }
    extent[(*count)++] = (DDevAdminExtent) { addr, addr + size };
    return true;
}

/* Merge the data domain; overlap within that domain remains legal. */
static unsigned admin_extent_merge(DDevAdminExtent *extent, unsigned count)
{
    unsigned out = 0;

    if (count) {
        qsort(extent, count, sizeof(*extent), admin_extent_compare);
    }
    for (unsigned i = 0; i < count; i++) {
        if (out && extent[i].start <= extent[out - 1].end) {
            extent[out - 1].end = MAX(extent[out - 1].end, extent[i].end);
        } else {
            extent[out++] = extent[i];
        }
    }
    return out;
}

static bool admin_extent_overlaps(const DDevAdminExtent *extent, unsigned count,
                                   hwaddr addr, uint64_t size)
{
    unsigned low = 0, high = count;

    while (low < high) {
        unsigned mid = low + (high - low) / 2;

        if (extent[mid].end <= addr) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return low < count && extent[low].start < addr + size;
}

/*
 * AQ consumers use hardware heads, not necessarily DD. Capture both entire
 * rings and every posted buffer, including non-DD entries, before any writes.
 * The read caller has already sampled its hardware status/head. Native identity
 * mappings let the alias check compare addresses directly. Unknown layouts
 * return zero before publication; publication errors are fatal, never fallback.
 */
int ddev_iavf_sync_control_completion(VFIODevice *dev)
{
    static int scoped = -1;
    VFIOContainerBase *bc = dev->bcontainer;
    DDevIAVFQueues *s = dev->ddev_iavf_queues;
    DDevAdminSnapshot *snapshot = NULL;
    DDevAdminExtent *data = NULL;
    unsigned capacity = 0, count = 0, total = 0, captured = 0;
    uint64_t base[2];
    unsigned entries[2];
    int ret = 0;

    if (scoped < 0) {
        const char *mode = getenv("GVM_DDEV_IAVF_ADMIN_SCOPED");

        scoped = mode && !strcmp(mode, "1");
    }
    if (!scoped || !bql_locked() || !dev->ddev_iavf_irq_control || !bc || !bc->ddev_ram ||
        !s || !s->valid_mask || !(s->enabled_rx | s->enabled_tx) ||
        !s->completion_payload || s->pending || s->enable_pending ||
        s->ambiguous || !s->asq_enabled || !s->arq_enabled ||
        !s->asq_count || s->asq_count >= AQ_MAX_COUNT ||
        !s->arq_count || s->arq_count >= AQ_MAX_COUNT ||
        !s->asq_base || !s->arq_base) {
        return 0;
    }
    base[0] = s->asq_base;
    base[1] = s->arq_base;
    entries[0] = s->asq_count;
    entries[1] = s->arq_count;
    if (!ddev_vfio_ram_identity_range(bc, base[0], entries[0] * 32ULL) ||
        !ddev_vfio_ram_identity_range(bc, base[1], entries[1] * 32ULL) ||
        range_intersects(base[0], entries[0] * 32ULL,
                         base[1], entries[1] * 32ULL)) {
        return 0;
    }
    for (unsigned id = 0; id < VF_QUEUE_COUNT; id++) {
        if (s->valid_mask & (1U << id)) {
            DDevIAVFQueue *q = &s->queue[id];

            if (!q->rx_count || q->rx_count > 4096 || !q->tx_count ||
                q->tx_count > 4096 || !q->rx_buffer_size ||
                q->rx_buffer_size > 4096) {
                return 0;
            }
            capacity += q->rx_count + q->tx_count + 2;
        }
    }
    data = g_new(DDevAdminExtent, capacity);
    for (unsigned id = 0; id < VF_QUEUE_COUNT; id++) {
        DDevIAVFQueue *q = &s->queue[id];
        DDevIAVFCompletion *c = &s->completion[id];

        if (!(s->valid_mask & (1U << id))) {
            continue;
        }
        if (!admin_extent_add(bc, data, &count, q->rx_iova,
                               q->rx_count * 32ULL) ||
            !admin_extent_add(bc, data, &count, q->tx_iova,
                               q->tx_count * 16ULL)) {
            goto out;
        }
        if (s->enabled_rx & (1U << id)) {
            if (!c->seeded || !c->rx_slot) {
                goto out;
            }
            for (unsigned n = 0; n < q->rx_count; n++) {
                hwaddr addr = c->rx_slot[n].iova;

                if (addr && !admin_extent_add(bc, data, &count, addr,
                                               q->rx_buffer_size)) {
                    goto out;
                }
            }
        }
        if (!(s->enabled_tx & (1U << id))) {
            continue;
        }
        if (ddev_vfio_dma_read_baseline(bc, q->tx_iova, s->submit_desc,
                                         q->tx_count * 16ULL) ||
            !tx_snapshot_types_valid(s->submit_desc, q->tx_count)) {
            goto out;
        }
        for (unsigned n = 0; n < q->tx_count; n++) {
            const uint8_t *desc = s->submit_desc + n * 16;
            uint64_t cmd = ldq_le_p(desc + 8);
            unsigned len = (cmd >> 34) & 0x3fff;

            if ((cmd & 15) == 0 && len &&
                !admin_extent_add(bc, data, &count, ldq_le_p(desc), len)) {
                goto out;
            }
        }
    }
    count = admin_extent_merge(data, count);
    for (unsigned ring = 0; ring < 2; ring++) {
        if (admin_extent_overlaps(data, count, base[ring],
                                    entries[ring] * 32ULL)) {
            goto out;
        }
    }
    total = entries[0] + entries[1];
    snapshot = g_new0(DDevAdminSnapshot, total);
    for (unsigned ring = 0; ring < 2; ring++) {
        for (unsigned n = 0; n < entries[ring]; n++) {
            DDevAdminSnapshot *p = &snapshot[captured++];
            uint8_t posted[32];
            unsigned opcode, flags;

            p->descriptor = base[ring] + n * 32ULL;
            if (ddev_vfio_dma_read_baseline(bc, p->descriptor, posted, 32) ||
                ddev_vfio_dma_read_pool(bc, p->descriptor, p->desc, 32)) {
                goto out;
            }
            opcode = lduw_le_p(posted + 2);
            flags = lduw_le_p(posted);
            if (!(flags & 0x1000) && !opcode) {
                uint8_t zero[32] = { 0 };

                if (memcmp(posted, zero, 32) || memcmp(p->desc, zero, 32)) {
                    goto out;
                }
                continue;
            }
            if ((!ring && opcode != 0x0801) ||
                (ring && opcode != 0 && opcode != 0x0802) ||
                (!ring && lduw_le_p(p->desc + 2) != 0x0801) ||
                (ring && lduw_le_p(p->desc + 2) != 0 &&
                 lduw_le_p(p->desc + 2) != 0x0802)) {
                goto out;
            }
            if (ring && memcmp(posted, p->desc, 32)) {
                unsigned op = ldl_le_p(p->desc + 8);

                if (op == 6 || op == 8 ||
                    (op == 17 && lduw_le_p(p->desc + 4) < 4)) {
                    goto out;
                }
            }
            if (!(flags & 0x1000)) {
                if (lduw_le_p(posted + 4) ||
                    (lduw_le_p(p->desc) & 0x1000) ||
                    lduw_le_p(p->desc + 4)) {
                    goto out;
                }
                continue;
            }
            p->capacity = lduw_le_p(posted + 4);
            p->payload = (uint64_t)ldl_le_p(posted + 24) << 32 |
                         ldl_le_p(posted + 28);
            if (!p->payload || p->capacity > 4096 ||
                lduw_le_p(p->desc + 4) > p->capacity ||
                memcmp(posted + 24, p->desc + 24, 8)) {
                goto out;
            }
            if (!p->capacity) {
                continue;
            }
            if (!ddev_vfio_ram_identity_range(bc, p->payload, p->capacity) ||
                payload_intersects_descriptors(s, p->payload, p->capacity) ||
                admin_extent_overlaps(data, count, p->payload, p->capacity)) {
                goto out;
            }
            for (unsigned i = 0; i + 1 < captured; i++) {
                if (snapshot[i].capacity &&
                    range_intersects(p->payload, p->capacity,
                                     snapshot[i].payload,
                                     snapshot[i].capacity)) {
                    goto out;
                }
            }
            p->bytes = g_malloc(p->capacity);
            if (ddev_vfio_dma_read_pool(bc, p->payload, p->bytes, p->capacity)) {
                goto out;
            }
            /* Queue control ACKs/reset events can revoke the data snapshot. */
            if (ring && memcmp(posted, p->desc, 32)) {
                unsigned op = ldl_le_p(p->desc + 8);

                if (op == 6 || op == 8 ||
                    (op == 17 && (p->capacity < 4 ||
                     lduw_le_p(p->desc + 4) < 4 ||
                     ldl_le_p(p->bytes) == 2 || ldl_le_p(p->bytes) == 3))) {
                    goto out;
                }
            }
        }
    }
    ret = ddev_iavf_sync_data_completion(dev);
    if (ret <= 0) {
        goto out;
    }
    for (unsigned i = 0; i < captured; i++) {
        DDevAdminSnapshot *p = &snapshot[i];

        if (p->capacity) {
            ret = ddev_vfio_dma_publish_snapshot(bc, p->payload,
                                                  p->bytes, p->capacity);
            if (ret) {
                goto out;
            }
        }
    }
    for (unsigned i = 0; i < captured; i++) {
        DDevAdminSnapshot *p = &snapshot[i];

        ret = ddev_vfio_dma_publish_snapshot(bc, p->descriptor + 2,
                                               p->desc + 2, 30);
        if (ret) {
            goto out;
        }
    }
    smp_wmb();
    for (unsigned i = 0; i < captured; i++) {
        DDevAdminSnapshot *p = &snapshot[i];

        ret = ddev_vfio_dma_publish_snapshot(bc, p->descriptor, p->desc, 2);
        if (ret) {
            goto out;
        }
    }
    ret = 1;
out:
    for (unsigned i = 0; i < captured; i++) {
        g_free(snapshot[i].bytes);
    }
    g_free(snapshot);
    g_free(data);
    return ret;
}

/*
 * Completion before a known native AdminQ/control write. Submission still
 * passes through the existing physical AdminQ prepare/write gate.
 */
int ddev_iavf_sync_control_write(VFIORegion *region, hwaddr addr, unsigned size)
{
    static int scoped = -1;
    VFIODevice *dev = region->vbasedev;

    if (scoped < 0) {
        const char *mode = getenv("GVM_DDEV_IAVF_ADMIN_WRITE_SCOPED");

        scoped = mode && !strcmp(mode, "1");
    }
    if (!scoped || region->nr || size != 4 ||
        dev->type != VFIO_DEVICE_TYPE_PCI || !dev->ddev_iavf_irq_control ||
        (addr != 0x5000 && addr != 0x5c00 &&
         addr != 0x7000 && addr != 0x8400)) {
        return 0;
    }
    return ddev_iavf_sync_control_completion(dev);
}

/*
 * Physical AdminQ dependency preparation. These functions never write a BAR;
 * the enable/tail gate may proceed only after this callback returns zero.
 */
static int physical_stage(VFIODevice *dev, uint64_t addr, uint64_t size)
{
    int ret = ddev_vfio_ram_materialize(dev->bcontainer, addr, size, true);

    return ret ? ret :
        ddev_vfio_dma_sync_to_device_range(dev->bcontainer, addr, size);
}

/* Descriptor bytes have already been captured and validated under BQL. */
static int physical_stage_snapshot(VFIODevice *dev, uint64_t addr,
                                    const void *snapshot, uint64_t size)
{
    int ret = ddev_vfio_ram_materialize(dev->bcontainer, addr, size, true);

    return ret ? ret :
        ddev_vfio_dma_submit_snapshot(dev->bcontainer, addr, snapshot, size);
}

static bool physical_inline_op(unsigned op)
{
    switch (op) {
    case 1: case 2: case 3: case 7: case 9:
    case 10: case 11: case 12: case 13: case 14: case 15: case 18:
    case 23: case 24: case 25: case 26: case 27: case 28: case 29:
    case 44: case 51: case 52: case 53: case 54: case 55: case 56: case 57:
        return true;
    default:
        return false;
    }
}

static int physical_prepare_rx_queue(VFIODevice *dev, DDevIAVFQueues *s,
                                      const DDevIAVFQueue *q)
{
    g_autofree uint8_t *desc = NULL;
    int ret;

    /* Match the native non-header-split completion path's supported layout. */
    if (!q->rx_buffer_size || q->rx_buffer_size > 4096) {
        return -ENOTSUP;
    }
    desc = g_malloc(q->rx_count * 32ULL);
    /* Authorized CPU reads are bounded to 64 KiB each, including 4096 slots. */
    for (unsigned n = 0; n < q->rx_count; n += 2048) {
        unsigned count = MIN(q->rx_count - n, 2048);

        ret = ddev_vfio_ram_read_cpu(dev->bcontainer, q->rx_iova + n * 32ULL,
                                     desc + n * 32, count * 32ULL);
        if (ret) {
            return ret;
        }
    }
    for (unsigned n = 0; n < q->rx_count; n++) {
        uint64_t address = ldq_le_p(desc + n * 32);

        /*
         * Native startup leaves an unposted zero slot (DESC_UNUSED is N-1).
         * Do not invent a DMA address for it. The BAR adapter must separately
         * validate every slot exposed by a data tail before forwarding it.
         */
        if (!address) {
            if (ldq_le_p(desc + n * 32 + 8) ||
                ldq_le_p(desc + n * 32 + 16) ||
                ldq_le_p(desc + n * 32 + 24)) {
                return -ENOTSUP;
            }
            continue;
        }
        if (ldq_le_p(desc + n * 32 + 8) ||
            address > UINT64_MAX - q->rx_buffer_size ||
            payload_intersects_descriptors(s, address, q->rx_buffer_size)) {
            return -ENOTSUP;
        }
    }
    for (unsigned n = 0; n < q->rx_count; n++) {
        uint64_t address = ldq_le_p(desc + n * 32);

        if (!address) {
            continue;
        }
        ret = physical_stage(dev, address, q->rx_buffer_size);
        if (ret) {
            return ret;
        }
    }
    /* All RX payloads precede the descriptors that expose them to hardware. */
    return physical_stage(dev, q->rx_iova, q->rx_count * 32ULL);
}

static bool physical_queue_layout(DDevIAVFQueues *s,
                                   const DDevIAVFQueue *candidate, uint16_t mask)
{
    for (unsigned id = 0; id < VF_QUEUE_COUNT; id++) {
        const DDevIAVFQueue *q = &candidate[id];
        uint64_t address[2] = { q->tx_iova, q->rx_iova };
        uint64_t size[2] = { q->tx_count * 16ULL, q->rx_count * 32ULL };

        if (!(mask & (1U << id))) {
            continue;
        }
        for (unsigned r = 0; r < 2; r++) {
            if (range_intersects(address[r], size[r], s->asq_base,
                                  s->asq_count * AQ_DESC_SIZE) ||
                range_intersects(address[r], size[r], s->arq_base,
                                  s->arq_count * AQ_DESC_SIZE)) {
                return false;
            }
            for (unsigned other = id; other < VF_QUEUE_COUNT; other++) {
                const DDevIAVFQueue *o = &candidate[other];

                if (!(mask & (1U << other))) {
                    continue;
                }
                if ((other != id || r != 0) &&
                    range_intersects(address[r], size[r], o->tx_iova,
                                      o->tx_count * 16ULL)) {
                    return false;
                }
                if ((other != id || r != 1) &&
                    range_intersects(address[r], size[r], o->rx_iova,
                                      o->rx_count * 32ULL)) {
                    return false;
                }
            }
        }
    }
    return true;
}

static int physical_prepare_request(VFIODevice *dev, DDevIAVFQueues *s,
                                     const uint8_t *desc)
{
    unsigned opcode = lduw_le_p(desc + 2), op = ldl_le_p(desc + 8);
    unsigned flags = lduw_le_p(desc), len = lduw_le_p(desc + 4);
    uint64_t address = (uint64_t)ldl_le_p(desc + 24) << 32 |
                       ldl_le_p(desc + 28);
    uint8_t msg[72 + VF_QUEUE_COUNT * 64];
    int ret;

    if ((flags & 7) || (len && !(flags & 0x1000)) ||
        ((flags & 0x1000) && (!len || !address)) ||
        (len && address > UINT64_MAX - len)) {
        return -EINVAL;
    }
    if (opcode != 0x0801 && opcode != 1 && opcode != 2 && opcode != 3) {
        return -ENOTSUP;
    }
    if (opcode == 0x0801 &&
        op != 6 && op != 8 && !physical_inline_op(op)) {
        return -ENOTSUP;
    }
    if (len && payload_intersects_descriptors(s, address, len)) {
        return -ENOTSUP;
    }
    if (opcode == 0x0801 && (op == 6 || op == 8)) {
        if (!(flags & 0x1000) || !(flags & 0x400) ||
            len > sizeof(msg)) {
            return -EINVAL;
        }
        ret = ddev_vfio_ram_read_cpu(dev->bcontainer, address, msg, len);
        if (ret) {
            return ret;
        }
        if (op == 6) {
            DDevIAVFQueue candidate[VF_QUEUE_COUNT] = { 0 };
            uint16_t mask, vsi;

            if (s->pending || s->enable_pending || s->ambiguous ||
                s->enabled_rx || s->enabled_tx ||
                !queue_config_parse(candidate, &mask, &vsi, msg, len) ||
                !physical_queue_layout(s, candidate, mask)) {
                return -ENOTSUP;
            }
            for (unsigned id = 0; id < VF_QUEUE_COUNT; id++) {
                const DDevIAVFQueue *q = &candidate[id];

                if (!(mask & (1U << id))) {
                    continue;
                }
                ret = physical_stage(dev, q->tx_iova, q->tx_count * 16ULL);
                if (!ret) {
                    ret = physical_stage(dev, q->rx_iova, q->rx_count * 32ULL);
                }
                if (ret) {
                    return ret;
                }
            }
        } else {
            uint32_t rx, tx;

            if (len != 12 || lduw_le_p(msg) != s->vsi ||
                lduw_le_p(msg + 2) || !s->valid_mask || s->pending ||
                s->enable_pending || s->ambiguous) {
                return -ENOTSUP;
            }
            rx = ldl_le_p(msg + 4);
            tx = ldl_le_p(msg + 8);
            if (!(rx | tx) || ((rx | tx) & ~s->valid_mask)) {
                return -EINVAL;
            }
            if ((rx & s->enabled_rx) || (tx & s->enabled_tx)) {
                return -ENOTSUP;
            }
            for (unsigned id = 0; id < VF_QUEUE_COUNT; id++) {
                if (rx & (1U << id)) {
                    ret = physical_prepare_rx_queue(dev, s, &s->queue[id]);
                    if (ret) {
                        return ret;
                    }
                }
                if (tx & (1U << id)) {
                    ret = physical_stage(dev, s->queue[id].tx_iova,
                                           s->queue[id].tx_count * 16ULL);
                    if (ret) {
                        return ret;
                    }
                }
            }
        }
    }
    /* RAM authority is bidirectional even when this command uses AQ_FLAG_RD. */
    return len ? physical_stage(dev, address, len) : 0;
}

int ddev_iavf_prepare_physical_admin(VFIODevice *dev, bool arq, bool enabling,
                                    uint64_t base, unsigned count,
                                    unsigned next, unsigned tail)
{
    DDevIAVFQueues *s;
    unsigned span, first;
    uint8_t *desc;
    int ret;

    if (!dev || !dev->bcontainer || !dev->bcontainer->ddev_ram ||
        !dev->ddev_iavf_irq_control) {
        return -ENOTSUP;
    }
    if (!count || count >= AQ_MAX_COUNT || !base || (base & 63) ||
        base > UINT64_MAX - count * AQ_DESC_SIZE ||
        next >= count || tail >= count) {
        return -EINVAL;
    }
    s = queues_get(dev);
    if (!s) {
        return -ENOTSUP;
    }
    if (base != (arq ? s->arq_base : s->asq_base) ||
        count != (arq ? s->arq_count : s->asq_count)) {
        return -ESTALE;
    }
    if (enabling && !arq) {
        /* Unsubmitted ASQ entries have no external payload dependency. */
        return physical_stage(dev, base, count * AQ_DESC_SIZE);
    }
    span = enabling ? count :
           (tail + count - next) % count + (arq ? 1 : 0);
    if (!span) {
        return 0;
    }
    if (enabling) {
        next = 0;
    }
    first = MIN(span, count - next);
    desc = s->submit_desc;
    ret = ddev_vfio_ram_read_cpu(dev->bcontainer, base + next * AQ_DESC_SIZE,
                                 desc, first * AQ_DESC_SIZE);
    if (!ret && first < span) {
        ret = ddev_vfio_ram_read_cpu(dev->bcontainer, base,
                                     desc + first * AQ_DESC_SIZE,
                                     (span - first) * AQ_DESC_SIZE);
    }
    if (ret) {
        return ret;
    }
    if (!arq && span > 1) {
        /* The observer correlates one outstanding queue transition at a time. */
        for (unsigned n = 0; n < span; n++) {
            const uint8_t *d = desc + n * AQ_DESC_SIZE;
            unsigned op = ldl_le_p(d + 8);

            if (lduw_le_p(d + 2) == 0x0801 &&
                (op == 2 || op == 6 || op == 8 || op == 9 || op == 29)) {
                return -ENOTSUP;
            }
        }
    }
    for (unsigned n = 0; n < span; n++) {
        const uint8_t *d = desc + n * AQ_DESC_SIZE;

        if (arq) {
            unsigned len = lduw_le_p(d + 4);
            uint64_t address = (uint64_t)ldl_le_p(d + 24) << 32 |
                               ldl_le_p(d + 28);

            if (!(lduw_le_p(d) & 0x1000) || !len || !address ||
                address > UINT64_MAX - len ||
                range_intersects(address, len, base, count * AQ_DESC_SIZE) ||
                payload_intersects_descriptors(s, address, len)) {
                return -ENOTSUP;
            }
            ret = physical_stage(dev, address, len);
        } else {
            ret = physical_prepare_request(dev, s, d);
        }
        if (ret) {
            return ret;
        }
    }
    ret = physical_stage(dev, base + next * AQ_DESC_SIZE,
                           first * AQ_DESC_SIZE);
    if (!ret && first < span) {
        ret = physical_stage(dev, base, (span - first) * AQ_DESC_SIZE);
    }
    return ret;
}

/* Sparse data queues: never forward a tail whose new DMA addresses are absent. */
static int physical_read_ring(VFIODevice *dev, uint64_t base, unsigned entries,
                               unsigned stride, unsigned start, unsigned count,
                               uint8_t *desc)
{
    unsigned copied = 0;

    while (copied < count) {
        unsigned pos = (start + copied) % entries;
        unsigned n = MIN(count - copied, MIN(entries - pos, 65536 / stride));
        int ret = ddev_vfio_ram_read_cpu(dev->bcontainer, base + pos * stride,
                                         desc + copied * stride, n * stride);

        if (ret) {
            return ret;
        }
        copied += n;
    }
    return 0;
}

int ddev_iavf_prepare_physical_data(VFIODevice *dev, hwaddr addr, uint32_t value)
{
    DDevIAVFQueues *s;
    DDevIAVFQueue *q;
    bool rx;
    unsigned id, entries, stride, old, span, first;
    uint64_t base;
    uint8_t *desc, sentinel[8];
    uint64_t terminal = 0;
    uint64_t *payload;
    uint32_t *length;
    int ret;

    if (addr <= 0x3c && !(addr & 3)) {
        rx = false;
        id = addr / 4;
    } else if (addr >= 0x2000 && addr <= 0x203c && !(addr & 3)) {
        rx = true;
        id = (addr - 0x2000) / 4;
    } else {
        return 0;
    }
    if (!dev || !dev->bcontainer || !dev->bcontainer->ddev_ram ||
        !dev->ddev_iavf_irq_control) {
        return 0;
    }
    s = queues_get(dev);
    if (s && !rx) {
        tx_idle_clear(&s->tx_idle[id]);
    }
    if (!s || s->ambiguous || value >= 4096) {
        return -EINVAL;
    }
    if (!(s->valid_mask & (1U << id))) {
        if (s->enabled_rx || s->enabled_tx || s->enable_pending) {
            return -ENOTSUP;
        }
        if (rx) {
            /* Native RX initialization precedes PF CONFIG_VSI_QUEUES. */
            s->physical.deferred_rx[id] = value;
            s->physical.deferred_mask |= 1U << id;
            return 2;
        }
        /* An initial TX clear exposes no descriptors; no later flush needed. */
        return value ? -ENOTSUP : 2;
    }
    if (s->pending ||
        ((rx ? s->physical.rx_prepared_mask : s->physical.tx_prepared_mask) &
         (1U << id))) {
        return -EBUSY;
    }
    q = &s->queue[id];
    entries = rx ? q->rx_count : q->tx_count;
    stride = rx ? 32 : 16;
    base = rx ? q->rx_iova : q->tx_iova;
    if (!entries || entries > 4096 || (entries % (rx ? 32 : 8)) ||
        !base || (base & 127) || base > UINT64_MAX - entries * stride ||
        value >= entries) {
        return -ESTALE;
    }
    if (!rx && value &&
        !((s->enabled_tx | s->pending_tx) & (1U << id))) {
        return -ENOTSUP;
    }
    old = ((rx ? s->rx_tail_known : s->tx_tail_known) & (1U << id)) ?
          (rx ? s->rx_tail[id] : s->tx_tail[id]) : 0;
    if (old >= entries || (rx && (!q->rx_buffer_size ||
                                 q->rx_buffer_size > 4096))) {
        return -ESTALE;
    }
    span = (value + entries - old) % entries;
    first = MIN(span, entries - old);
    desc = s->submit_desc;
    payload = s->submit_payload;
    length = s->tx_length;
    ret = physical_read_ring(dev, base, entries, stride, old, span, desc);
    if (ret) {
        return ret;
    }
    if (!rx && span) {
        terminal = ldq_le_p(desc + (span - 1) * stride + 8);
    }
    for (unsigned n = 0; n < span; n++) {
        const uint8_t *d = desc + n * stride;

        if (rx) {
            if (ldq_le_p(d + 8)) {
                return -ENOTSUP;
            }
            payload[n] = ldq_le_p(d);
            length[n] = q->rx_buffer_size;
        } else {
            uint64_t command = ldq_le_p(d + 8);
            unsigned type = command & 15;

            length[n] = 0;
            if (type == 1) {
                /* Native TSO/VLAN context contains no external DMA address. */
                if (lduw_le_p(d + 6) ||
                    (((command >> 4) & 0xffff) & ~0x7fU) ||
                    (command & ((UINT64_C(0x3ff) << 20) |
                                (UINT64_C(3) << 48)))) {
                    return -ENOTSUP;
                }
                continue;
            }
            if (type != 0) {
                return -ENOTSUP;
            }
            payload[n] = ldq_le_p(d);
            length[n] = (command >> 34) & 0x3fff;
        }
        if (!payload[n] || !length[n] ||
            payload[n] > UINT64_MAX - length[n] ||
            payload_intersects_descriptors(s, payload[n], length[n])) {
            return -ENOTSUP;
        }
    }
    if (rx) {
        /* NTU is exclusive: its cleared status is not a payload address. */
        ret = ddev_vfio_ram_read_cpu(dev->bcontainer,
                                     base + value * 32ULL + 8,
                                     sentinel, sizeof(sentinel));
        if (ret) {
            return ret;
        }
        if (ldq_le_p(sentinel)) {
            return -ENOTSUP;
        }
    }
    for (unsigned n = 0; n < span; ) {
        bool pair = rx && n + 1 < span && length[n] &&
                    length[n] == length[n + 1] &&
                    (payload[n] >> 12) == (payload[n + 1] >> 12) &&
                    (payload[n] & 4095) + length[n] <= 4096 &&
                    (payload[n + 1] & 4095) + length[n + 1] <= 4096 &&
                    MAX(payload[n], payload[n + 1]) -
                    MIN(payload[n], payload[n + 1]) >= length[n];

        if (!length[n]) {
            n++;
            continue;
        }
        if (!rx && tx_coalesce_enabled()) {
            uint64_t bytes;
            unsigned run = tx_payload_run(payload, length, n, span, &bytes);

            /*
             * Warm writable identity mappings only. BQL keeps registrations
             * alive until synchronization finishes; cold or translated ranges
             * retain per-descriptor materialization. All data is synchronized
             * before publishing descriptors and forwarding the hardware tail.
             */
            if (run > 1 &&
                ddev_vfio_ram_identity_range(dev->bcontainer, payload[n],
                                             bytes)) {
                ret = ddev_vfio_dma_sync_to_device_range(dev->bcontainer,
                                                        payload[n], bytes);
                if (ret) {
                    return ret;
                }
                n += run;
                continue;
            }
        }
        if (pair) {
            ret = ddev_vfio_ram_materialize_pair(dev->bcontainer,
                                 payload[n], payload[n + 1], length[n]);
            if (!ret) {
                ret = ddev_vfio_dma_sync_rx_pair(dev->bcontainer,
                                 payload[n], payload[n + 1], length[n]);
            }
        } else {
            ret = physical_stage(dev, payload[n], length[n]);
        }
        if (ret) {
            return ret;
        }
        n += pair ? 2 : 1;
    }
    if (span) {
        ret = physical_stage_snapshot(dev, base + old * stride, desc,
                                      first * stride);
        if (!ret && first < span) {
            ret = physical_stage_snapshot(dev, base, desc + first * stride,
                                           (span - first) * stride);
        }
        if (ret) {
            return ret;
        }
    }
    if (rx) {
        ret = physical_stage_snapshot(dev, base + value * 32ULL + 8,
                                      sentinel, sizeof(sentinel));
        if (ret) {
            return ret;
        }
        s->physical.prepared_rx[id] = value;
        s->physical.rx_prepared_mask |= 1U << id;
    } else {
        s->physical.prepared_tx[id] = value;
        s->physical.tx_prepared_mask |= 1U << id;
        if (span && tx_idle_enabled()) {
            tx_idle_prepare(&s->tx_idle[id],
                             base + ((value + entries - 1) % entries) * 16ULL,
                             tx_idle_registration(dev, q), terminal);
        }
    }
    return 1;
}

/*
 * Seed completion tracking before DMA can begin, without committing the tail.
 * The ordinary observer advances next; retain it for the legacy path only.
 */
int ddev_iavf_record_physical_data(VFIODevice *dev, hwaddr addr, uint32_t value)
{
    DDevIAVFQueues *s;
    bool rx;
    unsigned id;
    uint16_t old, known;

    if (!dev || !dev->bcontainer || !dev->bcontainer->ddev_ram ||
        !(s = dev->ddev_iavf_queues)) {
        return -ENOTSUP;
    }
    if (addr >= 0x2000 && addr <= 0x203c && !(addr & 3)) {
        rx = true;
        id = (addr - 0x2000) / 4;
    } else if (addr <= 0x3c && !(addr & 3)) {
        rx = false;
        id = addr / 4;
    } else {
        return -EINVAL;
    }
    if (!((rx ? s->physical.rx_prepared_mask :
                s->physical.tx_prepared_mask) & (1U << id)) ||
        (rx ? s->physical.prepared_rx[id] :
              s->physical.prepared_tx[id]) != value) {
        return -ESTALE;
    }
    old = rx ? s->rx_tail[id] : s->tx_tail[id];
    known = rx ? s->rx_tail_known : s->tx_tail_known;
    ddev_iavf_observe_write(dev, addr, value);
    if (rx) {
        s->rx_tail[id] = old;
        s->rx_tail_known = known;
    } else {
        s->tx_tail[id] = old;
        s->tx_tail_known = known;
    }
    return 0;
}

int ddev_iavf_commit_physical_data(VFIODevice *dev, hwaddr addr, uint32_t value)
{
    DDevIAVFQueues *s;
    unsigned id;

    if (!dev || !dev->bcontainer || !dev->bcontainer->ddev_ram ||
        !(s = dev->ddev_iavf_queues)) {
        return -ENOTSUP;
    }
    if (addr >= 0x2000 && addr <= 0x203c && !(addr & 3)) {
        id = (addr - 0x2000) / 4;
        if (!(s->physical.rx_prepared_mask & (1U << id)) ||
            s->physical.prepared_rx[id] != value) {
            return -ESTALE;
        }
        s->physical.rx_prepared_mask &= ~(1U << id);
        s->rx_tail[id] = value;
        s->rx_tail_known |= 1U << id;
        if (s->physical.deferred_rx[id] == value) {
            s->physical.deferred_mask &= ~(1U << id);
        }
    } else if (addr <= 0x3c && !(addr & 3)) {
        id = addr / 4;
        if (!(s->physical.tx_prepared_mask & (1U << id)) ||
            s->physical.prepared_tx[id] != value) {
            return -ESTALE;
        }
        s->physical.tx_prepared_mask &= ~(1U << id);
        tx_idle_commit(&s->tx_idle[id],
                        tx_idle_enabled() ?
                        tx_idle_registration(dev, &s->queue[id]) : 0);
        s->tx_tail[id] = value;
        s->tx_tail_known |= 1U << id;
    } else {
        return -EINVAL;
    }
    return 0;
}

bool ddev_iavf_deferred_physical_rx(VFIODevice *dev, unsigned id, uint32_t *value)
{
    DDevIAVFQueues *s;

    if (!dev || !dev->bcontainer || !dev->bcontainer->ddev_ram || !value ||
        id >= VF_QUEUE_COUNT || !(s = dev->ddev_iavf_queues) ||
        !(s->physical.deferred_mask & (1U << id))) {
        return false;
    }
    *value = s->physical.deferred_rx[id];
    return true;
}


int ddev_iavf_physical_rx_configuration(VFIODevice *dev)
{
    DDevIAVFQueues *s;

    if (!dev || !dev->bcontainer || !dev->bcontainer->ddev_ram ||
        !(s = dev->ddev_iavf_queues)) {
        return -ENOTSUP;
    }
    if (s->ambiguous) {
        return -ESTALE;
    }
    if (s->pending || !s->valid_mask) {
        return 0;
    }
    if (s->physical.deferred_mask & ~s->valid_mask) {
        return -ESTALE;
    }
    return 1;
}
