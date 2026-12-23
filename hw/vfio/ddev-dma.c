/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Hardware DMA remains local to its VFIO owner. Standard IOMMU notifications
 * (or the legacy DMA bridge) register translated buffers. BAR submission and
 * IRQ delivery merge changed bytes through DSM.
 * No hardware DMA mapping points at DSM-managed guest RAM in this mode.
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/atomic.h"
#include "qemu/cutils.h"
#include "qemu/host-utils.h"
#include "qapi/error.h"
#include "qemu/main-loop.h"
#include "qemu/error-report.h"
#include "exec/address-spaces.h"
#include "hw/boards.h"
#include "hw/vfio/ddev-dma.h"
#include "hw/vfio/ddev-iavf.h"
#include "sysemu/kvm.h"
#if defined(__SSE2__)
#include <emmintrin.h>
#endif

typedef struct DDevDMAMap {
    hwaddr iova;
    uint64_t size;
    uint8_t *pool;
    bool readonly;
    GList *link;
} DDevDMAMap;

typedef struct DDevDMABuffer {
    hwaddr iova, gpa;
    uint64_t size;
    unsigned direction, references;
    uint8_t *baseline, *scratch, *pool;
    bool snapshot_ready;
    struct DDevDMABuffer *snapshot_next;
    GList *link;
    uint64_t registration_sequence;
    uint64_t generation;
} DDevDMABuffer;

struct DDevVFIODMA {
    GList *maps, *buffers, *buffers_tail;
    uint8_t *read_buffer;
    uint64_t epoch;
    bool page_indexed;
    GHashTable *page_maps, *page_buffers;
    uint64_t registration_sequence;
    GList *large_maps;
    bool recycle_pages;
    unsigned free_page_count;
    unsigned free_page_limit;
    uint8_t *free_pages[4096];
    bool recycle_buffers;
    unsigned free_buffer_count;
    DDevDMABuffer *free_buffers[64];
    bool skip_redundant_zero;
    bool cache_publication;
    bool pin_publication;
    bool ordered_publication;
    bool early_publication;
    bool batched_rx_publication;
    bool batched_rx_payload;
    bool batched_rx_rearm;
    bool publication_failed;
};

/* CPU-only comparison mode; switching does not change DMA state or bytes. */
#if defined(__SSE2__)
static bool byte_scan_simd = true;
#else
static bool byte_scan_simd;
#endif

static bool get_byte_scan_simd(Object *obj, Error **errp)
{
    return qatomic_read(&byte_scan_simd);
}

static void set_byte_scan_simd(Object *obj, bool enabled, Error **errp)
{
#if !defined(__SSE2__)
    if (enabled) {
        error_setg(errp, "SIMD byte scanning requires SSE2 on the QEMU host");
        return;
    }
#endif
    qatomic_set(&byte_scan_simd, enabled);
}

static void ddev_vfio_ram_free(VFIOContainerBase *bc);
static bool ddev_vfio_ram_materializing(VFIOContainerBase *bc);

/*
 * Native guest VT-d buffers describe disjoint 4 KiB pages. Index these pages
 * while retaining a separate list for larger mappings (including boot-time
 * identity and device-memory ranges). Non-page buffers use the general
 * ordered lists until invalidation removes the incompatible layout.
 */
static gpointer page_key(hwaddr iova)
{
    return (gpointer)(uintptr_t)(iova / 4096);
}

static void page_index_disable(DDevVFIODMA *ctx)
{
    ctx->page_indexed = false;
    g_clear_pointer(&ctx->page_maps, g_hash_table_destroy);
    g_clear_pointer(&ctx->page_buffers, g_hash_table_destroy);
}

static void page_index_layout(DDevVFIODMA *ctx, hwaddr iova, uint64_t size)
{
    if (ctx->page_indexed && ((iova & 4095) || size != 4096)) {
        page_index_disable(ctx);
    }
}

static bool map_is_page(const DDevDMAMap *m)
{
    return !(m->iova & 4095) && m->size == 4096;
}

/*
 * Reuse only owner-local staging pages, after the caller has removed the
 * hardware IOMMU mapping and invalidation has retired buffer/queue state.
 * Hardware mappings and registration generations are never cached. Bound the
 * idle storage defaults to 64 pages (256 KiB) per container and has a
 * configurable limit of at most 4096 pages; larger/partial unmaps retain
 * their existing mmap lifetime. Clear reused pages unless the translated
 * caller guarantees full initialization before installing the hardware map.
 */
static uint8_t *pool_alloc(DDevVFIODMA *ctx, uint64_t size,
                           bool will_initialize)
{
    uint8_t *page;

    if (ctx->recycle_pages && size == 4096 && ctx->free_page_count) {
        page = ctx->free_pages[--ctx->free_page_count];
        if (!ctx->skip_redundant_zero || !will_initialize) {
            memset(page, 0, 4096);
        }
        return page;
    }
    return mmap(NULL, size, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

static void pool_retire_page(DDevVFIODMA *ctx, DDevDMAMap *m)
{
    if (ctx->recycle_pages && map_is_page(m) &&
        ctx->free_page_count < ctx->free_page_limit) {
        ctx->free_pages[ctx->free_page_count++] = m->pool;
    } else {
        munmap(m->pool, m->size);
    }
}

static void map_index_add(DDevVFIODMA *ctx, DDevDMAMap *m)
{
    if (!map_is_page(m)) {
        ctx->large_maps = g_list_prepend(ctx->large_maps, m);
    } else if (ctx->page_indexed) {
        g_hash_table_insert(ctx->page_maps, page_key(m->iova), m);
    }
}

static void map_index_remove(DDevVFIODMA *ctx, DDevDMAMap *m)
{
    if (!map_is_page(m)) {
        ctx->large_maps = g_list_remove(ctx->large_maps, m);
    } else if (ctx->page_indexed) {
        g_hash_table_remove(ctx->page_maps, page_key(m->iova));
    }
}

static DDevDMAMap *map_at(DDevVFIODMA *ctx, hwaddr iova)
{
    GList *list = ctx->maps;

    if (ctx->page_indexed) {
        DDevDMAMap *m = g_hash_table_lookup(ctx->page_maps, page_key(iova));

        if (m) {
            return m;
        }
        list = ctx->large_maps;
    }
    for (GList *p = list; p; p = p->next) {
        DDevDMAMap *m = p->data;
        if (iova >= m->iova && iova - m->iova < m->size) {
            return m;
        }
    }
    return NULL;
}

static DDevDMABuffer *buffer_at(DDevVFIODMA *ctx, hwaddr iova)
{
    if (ctx->page_indexed) {
        return g_hash_table_lookup(ctx->page_buffers, page_key(iova));
    }
    for (GList *p = ctx->buffers; p; p = p->next) {
        DDevDMABuffer *b = p->data;
        if (iova >= b->iova && iova - b->iova < b->size) {
            return b;
        }
    }
    return NULL;
}

/*
 * A legacy or non-page buffer layout can temporarily disable page lookups.
 * Once incompatible buffers are invalidated, reconstruct the native indexes.
 * Large maps remain in their separate lookup list. Run after a successful general
 * unmap, where all mapping publications and list mutations have finished.
 */
static void page_index_try_enable(DDevVFIODMA *ctx)
{
    uint64_t sequence = 0;

    if (ctx->page_indexed || sizeof(uintptr_t) != 8 ||
        qemu_real_host_page_size() != 4096) {
        return;
    }
    for (GList *p = ctx->buffers; p; p = p->next) {
        DDevDMABuffer *b = p->data;

        if ((b->iova & 4095) || b->size != 4096) {
            return;
        }
    }
    ctx->page_maps = g_hash_table_new(g_direct_hash, g_direct_equal);
    ctx->page_buffers = g_hash_table_new(g_direct_hash, g_direct_equal);
    ctx->page_indexed = true;
    for (GList *p = ctx->maps; p; p = p->next) {
        DDevDMAMap *m = p->data;

        m->link = p;
        if (!map_is_page(m)) {
            continue;
        }
        if (g_hash_table_contains(ctx->page_maps, page_key(m->iova))) {
            page_index_disable(ctx);
            return;
        }
        g_hash_table_insert(ctx->page_maps, page_key(m->iova), m);
    }
    for (GList *p = ctx->buffers_tail; p; p = p->prev) {
        DDevDMABuffer *b = p->data;

        b->link = p;
        b->registration_sequence = ++sequence;
        if (g_hash_table_contains(ctx->page_buffers, page_key(b->iova))) {
            page_index_disable(ctx);
            return;
        }
        g_hash_table_insert(ctx->page_buffers, page_key(b->iova), b);
    }
    ctx->registration_sequence = sequence;
}

/* Linux enum dma_data_direction: bidirectional=0, to-device=1, from-device=2. */
bool ddev_vfio_dma_enabled(void)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    const char *mode = getenv("GVM_DDEV_VFIO_DSM_DMA");
    if (!mode || strcmp(mode, "1") || !kvm_enabled() || ms->shm_path) {
        return false;
    }
    if (ms->local_cpus != ms->smp.cpus) {
        return true;
    }

    /*
     * Opt-in single-host control for measuring the staging path without DSM.
     * This is a startup setting: changing it with active DMA maps is unsafe.
     * Use it with guest IOMMU translations, as in the distributed path.
     */
    const char *local_stage = getenv("GVM_DDEV_VFIO_LOCAL_STAGE");

    return local_stage && !strcmp(local_stage, "1");
}

int ddev_vfio_dma_map(VFIOContainerBase *bc, hwaddr iova, uint64_t size,
                     void **vaddr, bool readonly, bool will_initialize)
{
    DDevDMAMap *m;
    if (!ddev_vfio_dma_enabled()) {
        return 0;
    }
    if (!size || iova + size < iova || size > SIZE_MAX) {
        return -EINVAL;
    }
    if (!bc->ddev_dma) {
        Object *machine = OBJECT(qdev_get_machine());

        if (!object_property_find(machine, "ddev-dma-byte-scan-simd")) {
            object_property_add_bool(machine, "ddev-dma-byte-scan-simd",
                                     get_byte_scan_simd, set_byte_scan_simd);
        }
        bc->ddev_dma = g_new0(DDevVFIODMA, 1);
        const char *skip_zero = getenv("GVM_DDEV_VFIO_SKIP_REDUNDANT_ZERO");
        bc->ddev_dma->skip_redundant_zero =
            skip_zero && !strcmp(skip_zero, "1");
        const char *cache_pages = getenv("GVM_DDEV_VFIO_POOL_CACHE_PAGES");
        unsigned long cache_limit;

        bc->ddev_dma->free_page_limit = 64;
        if (cache_pages) {
            if (qemu_strtoul(cache_pages, NULL, 10, &cache_limit) ||
                cache_limit > G_N_ELEMENTS(bc->ddev_dma->free_pages)) {
                error_report("Invalid GVM_DDEV_VFIO_POOL_CACHE_PAGES; "
                             "expected 0..4096, using 64");
            } else {
                bc->ddev_dma->free_page_limit = cache_limit;
            }
        }
        const char *recycle = getenv("GVM_DDEV_VFIO_POOL_RECYCLE");
        bc->ddev_dma->recycle_pages = qemu_real_host_page_size() == 4096 &&
                                     (!recycle || strcmp(recycle, "0"));
        const char *publication = getenv("GVM_DDEV_VFIO_PUBLICATION_CACHE");
        bc->ddev_dma->cache_publication =
            !publication || strcmp(publication, "0");
        const char *pin = getenv("GVM_DDEV_VFIO_PUBLICATION_PIN");
        /* Requires a kernel with atomic, lock-free DSM unpin. */
        bc->ddev_dma->pin_publication = pin && !strcmp(pin, "1");
        const char *ordered = getenv("GVM_DDEV_VFIO_ORDERED_PUBLICATION");
        bc->ddev_dma->ordered_publication = ordered && !strcmp(ordered, "1");
        const char *early = getenv("GVM_DDEV_VFIO_PUBLICATION_EARLY_PIN");
        bc->ddev_dma->early_publication = early && !strcmp(early, "1");
        const char *batch = getenv("GVM_DDEV_VFIO_RX_PAGE_BATCH");

        bc->ddev_dma->batched_rx_publication = batch && !strcmp(batch, "1");
        const char *payload = getenv("GVM_DDEV_VFIO_RX_PAYLOAD_BATCH");

        bc->ddev_dma->batched_rx_payload = payload && !strcmp(payload, "1");
        const char *rearm = getenv("GVM_DDEV_VFIO_RX_REARM_BATCH");

        bc->ddev_dma->batched_rx_rearm = rearm && !strcmp(rearm, "1");
        const char *buffers = getenv("GVM_DDEV_VFIO_BUFFER_RECYCLE");
        bc->ddev_dma->recycle_buffers =
            !buffers || strcmp(buffers, "0");
        bc->ddev_dma->page_indexed = sizeof(uintptr_t) == 8 &&
                                    qemu_real_host_page_size() == 4096;
        if (bc->ddev_dma->page_indexed) {
            bc->ddev_dma->page_maps = g_hash_table_new(g_direct_hash,
                                                     g_direct_equal);
            bc->ddev_dma->page_buffers = g_hash_table_new(g_direct_hash,
                                                        g_direct_equal);
        }
    }
    bool native_page = !(iova & 4095) && size == 4096;
    if (bc->ddev_dma->page_indexed && native_page &&
        map_at(bc->ddev_dma, iova)) {
        return -EBUSY;
    }
    for (GList *p = bc->ddev_dma->page_indexed && native_page ?
                    NULL : bc->ddev_dma->maps;
         p; p = p->next) {
        m = p->data;
        if (iova < m->iova + m->size && m->iova < iova + size) {
            return -EBUSY;
        }
    }
    m = g_new0(DDevDMAMap, 1);
    m->pool = pool_alloc(bc->ddev_dma, size, will_initialize);
    if (m->pool == MAP_FAILED) {
        g_free(m);
        return -errno;
    }
    m->iova = iova;
    m->size = size;
    m->readonly = readonly;
    bc->ddev_dma->maps = g_list_prepend(bc->ddev_dma->maps, m);
    m->link = bc->ddev_dma->maps;
    map_index_add(bc->ddev_dma, m);
    bc->ddev_dma->epoch++;
    *vaddr = m->pool;
    return 0;
}

static int pool_copy(DDevVFIODMA *ctx, hwaddr iova, uint8_t *buf,
                     uint64_t size, bool write)
{
    while (size) {
        DDevDMAMap *m = map_at(ctx, iova);
        uint64_t len;
        if (!m) {
            return -EFAULT;
        }
        len = MIN(size, m->size - (iova - m->iova));
        if (write) {
            memcpy(m->pool + iova - m->iova, buf, len);
        } else {
            memcpy(buf, m->pool + iova - m->iova, len);
        }
        buf += len;
        iova += len;
        size -= len;
    }
    return 0;
}

/*
 * Standard IOMMU buffers fit inside one pool mapping. Cache the host address
 * while registered; range invalidation slices buffers before releasing pool
 * memory. Legacy buffers spanning several mappings retain the lookup path.
 */
static int buffer_pool_copy(DDevVFIODMA *ctx, DDevDMABuffer *b,
                            uint64_t offset, uint8_t *buf,
                            uint64_t size, bool write)
{
    assert(offset <= b->size && size <= b->size - offset);
    if (!b->pool) {
        return pool_copy(ctx, b->iova + offset, buf, size, write);
    }
    if (write) {
        memcpy(b->pool + offset, buf, size);
    } else {
        memcpy(buf, b->pool + offset, size);
    }
    return 0;
}

/*
 * Registration and slicing limit buffers to 64 MiB. Keep metadata, baseline
 * and scratch in one allocation; only metadata needs zero initialization.
 * Borrowed buffer_view() values never own or release this storage.
 */
static DDevDMABuffer *buffer_new(DDevVFIODMA *ctx, uint64_t size)
{
    DDevDMABuffer *b;

    assert(size && size <= 64 * MiB);
    if (ctx && ctx->recycle_buffers && size == 4096 &&
        ctx->free_buffer_count) {
        b = ctx->free_buffers[--ctx->free_buffer_count];
    } else {
        b = g_malloc(sizeof(*b) + 2 * size);
    }
    memset(b, 0, sizeof(*b));
    b->baseline = (uint8_t *)(b + 1);
    b->scratch = b->baseline + size;
    return b;
}

static void buffer_free(gpointer data)
{
    g_free(data);
}

/*
 * Cache allocation storage only, after completion publication, queue
 * invalidation and removal from the live buffer index/list. A fresh
 * registration resets all metadata and reads a new baseline through DSM.
 * General/partial unmaps and borrowed slices keep their original lifetime.
 */
static void buffer_retire(DDevVFIODMA *ctx, DDevDMABuffer *b)
{
    if (ctx->recycle_buffers && b->size == 4096 &&
        ctx->free_buffer_count < G_N_ELEMENTS(ctx->free_buffers)) {
        ctx->free_buffers[ctx->free_buffer_count++] = b;
    } else {
        buffer_free(b);
    }
}

void ddev_vfio_dma_free(VFIOContainerBase *bc)
{
    ddev_vfio_ram_free(bc);
    if (!bc->ddev_dma) {
        return;
    }
    ddev_iavf_dma_invalidate_container(bc, 0, 0);
    for (GList *p = bc->ddev_dma->maps; p; p = p->next) {
        DDevDMAMap *m = p->data;

        munmap(m->pool, m->size);
        g_free(m);
    }
    for (unsigned i = 0; i < bc->ddev_dma->free_page_count; i++) {
        munmap(bc->ddev_dma->free_pages[i], 4096);
    }
    for (unsigned i = 0; i < bc->ddev_dma->free_buffer_count; i++) {
        buffer_free(bc->ddev_dma->free_buffers[i]);
    }
    g_list_free(bc->ddev_dma->maps);
    g_list_free(bc->ddev_dma->large_maps);
    g_list_free_full(bc->ddev_dma->buffers, buffer_free);
    g_free(bc->ddev_dma->read_buffer);
    page_index_disable(bc->ddev_dma);
    g_free(bc->ddev_dma);
    bc->ddev_dma = NULL;
}

/*
 * Merge only bytes changed by the relevant producer since the last exchange.
 * Copying a whole coherent buffer back would overwrite CPU updates to other
 * fields in a descriptor while the device updates its completion flags.
 */

/*
 * Skip whole words only when every byte has the requested equality state.
 * The zero-byte test on XOR detects any unchanged byte; finish a mixed word
 * byte by byte so publication never includes an unchanged destination byte.
 * memcpy keeps unaligned buffers and short tails safe.
 */
static uint64_t skip_matching_bytes(const uint8_t *a, const uint8_t *b,
                                    uint64_t pos, uint64_t size, bool equal)
{
#if defined(__SSE2__)
    if (qatomic_read(&byte_scan_simd)) {
        while (size - pos >= 16) {
            __m128i x = _mm_loadu_si128((const __m128i *)(a + pos));
            __m128i y = _mm_loadu_si128((const __m128i *)(b + pos));
            uint32_t matches = _mm_movemask_epi8(_mm_cmpeq_epi8(x, y));
            uint32_t stop = equal ? matches ^ UINT32_C(0xffff) : matches;

            if (stop) {
                return pos + ctz32(stop);
            }
            pos += 16;
        }
    }
#endif
    while (size - pos >= sizeof(uint64_t)) {
        uint64_t x, y;
        memcpy(&x, a + pos, sizeof(x));
        memcpy(&y, b + pos, sizeof(y));
        x ^= y;
        if (equal ? x != 0 :
            ((x - UINT64_C(0x0101010101010101)) & ~x &
             UINT64_C(0x8080808080808080)) != 0) {
            break;
        }
        pos += sizeof(uint64_t);
    }
    while (pos < size && ((a[pos] == b[pos]) == equal)) {
        pos++;
    }
    return pos;
}

/*
 * Amortize the DSM syscall boundary only for fragmented, single-page writes.
 * Keep the first changed run on the established path. At least four remaining
 * runs justify the two pin/unpin ioctls; counting stops once that bound is met.
 */
static bool publication_has_four_runs(const uint8_t *snapshot,
                                       const uint8_t *baseline,
                                       uint64_t pos, uint64_t size)
{
    unsigned runs = 0;

    while (pos < size) {
        uint64_t start;

        pos = skip_matching_bytes(snapshot, baseline, pos, size, true);
        start = pos;
        pos = skip_matching_bytes(snapshot, baseline, pos, size, false);
        if (pos == start) {
            break;
        }
        if (++runs == 4) {
            return true;
        }
    }
    return false;
}

/*
 * A successful, single-page write pin acquires the DSM owner before exposing
 * a temporary direct RAM pointer. Single-page bounds avoid partial pin rollback.
 * The cache still writes only changed runs, with normal dirty/TB accounting.
 * No kernel lock is needed to unpin on the supported atomic-unpin kernels.
 */
static int publication_acquire(VFIOContainerBase *bc, MemoryRegionCache *cache,
                                uint64_t size, bool *pinned)
{
    MachineState *ms;
    uint8_t *host;
    struct kvm_dsm_mempin pin;
    int ret;

    *pinned = false;
    if (!bc->ddev_dma->pin_publication || cache->ptr || !kvm_enabled() ||
        qemu_real_host_page_size() != 4096 || !size || size > 4096) {
        return 0;
    }
    ms = MACHINE(qdev_get_machine());
    if (ms->local_cpus == ms->smp.cpus || ms->shm_path) {
        return 0;
    }
    host = qemu_map_ram_ptr(cache->mrs.mr->ram_block, cache->xlat);
    if (!host || ((uintptr_t)host & 4095) + size > 4096) {
        return 0;
    }
    pin = (struct kvm_dsm_mempin) {
        .write = true, .host_virt_addr = (uintptr_t)host, .length = size,
    };
    ret = kvm_vm_ioctl(kvm_state, KVM_DSM_MEMPIN, &pin);
    /*
     * DSM fault returns a positive access mask on successful shared-page
     * acquisition (ACC_ALL for write), or zero for private pages. The pin has
     * been installed in both nonnegative cases and must always be released.
     */
    if (ret < 0) {
        return ret;
    }
    cache->ptr = host;
    *pinned = true;
    return 0;
}

static int publication_pin(VFIOContainerBase *bc, MemoryRegionCache *cache,
                            const uint8_t *snapshot, const uint8_t *baseline,
                            uint64_t pos, uint64_t size, bool *pinned)
{
    *pinned = false;
    if (!bc->ddev_dma->pin_publication || cache->ptr ||
        !publication_has_four_runs(snapshot, baseline, pos, size)) {
        return 0;
    }
    return publication_acquire(bc, cache, size, pinned);
}

static int publication_unpin(VFIOContainerBase *bc, MemoryRegionCache *cache)
{
    struct kvm_dsm_mempin pin = {
        .write = true, .unpin = true,
        .host_virt_addr = (uintptr_t)cache->ptr, .length = cache->len,
    };
    int ret;

    /* All changed bytes and baseline/dirty updates precede release. */
    smp_wmb();
    ret = kvm_vm_ioctl(kvm_state, KVM_DSM_MEMPIN, &pin);
    cache->ptr = NULL;
    if (ret) {
        /*
         * Keep the device staging mappings intact. Subsequent publications
         * must fail too: a failed release cannot be treated as normal success.
         * Existing VFIO callers stop the VM on publication errors.
         */
        bc->ddev_dma->publication_failed = true;
        error_report("Distributed device DMA publication unpin failed: %s",
                     strerror(ret < 0 ? -ret : EIO));
        return ret < 0 ? ret : -EIO;
    }
    return 0;
}

static int merge_buffer(VFIOContainerBase *bc, DDevDMABuffer *b,
                         uint8_t *snapshot, bool to_device)
{
    MemoryRegionCache cache = { 0 };
    uint64_t pos = 0;
    unsigned runs = 0;
    bool cached = false, locked = false, pinned = false;
    int ret = 0;

    if (bc->ddev_dma->publication_failed) {
        return -EIO;
    }
    if (!memcmp(snapshot, b->baseline, b->size)) {
        return 0;
    }
    while (pos < b->size) {
        uint64_t start;

        pos = skip_matching_bytes(snapshot, b->baseline, pos, b->size, true);
        start = pos;
        pos = skip_matching_bytes(snapshot, b->baseline, pos, b->size, false);
        if (pos == start) {
            break;
        }
        if (to_device) {
            ret = buffer_pool_copy(bc->ddev_dma, b, start,
                                    snapshot + start, pos - start, true);
        } else {
            /*
             * Normally the first run pays no cache setup cost. Opt-in dense,
             * single-page publications may acquire the lease before that run;
             * otherwise translate once from the second changed run onward.
             * This cache lives only for this merge, under BQL and RCU: no RAM
             * topology or DMA registration can outlive its invocation.
             * DSM caches normally use KVM_DSM_MEMCPY. An optional bounded
             * write pin may supply a direct pointer only after acquiring the
             * owner, and must release it before this invocation returns.
             */
            runs++;
            if ((runs == 2 ||
                 (runs == 1 && bc->ddev_dma->early_publication)) &&
                !locked && bc->ddev_physical &&
                bc->ddev_dma->cache_publication && bql_locked() &&
                (runs == 2 ||
                 (bc->ddev_dma->pin_publication && b->size <= 4096 &&
                  (b->gpa & 4095) + b->size <= 4096 &&
                  publication_has_four_runs(snapshot, b->baseline,
                                             start, b->size)))) {
                rcu_read_lock();
                locked = true;
                cached = address_space_cache_init(&cache,
                            &address_space_memory, b->gpa, b->size, true)
                            == b->size &&
                         memory_access_is_direct(cache.mrs.mr, true);
                if (cached) {
                    ret = publication_pin(bc, &cache, snapshot, b->baseline,
                                           start, b->size, &pinned);
                    if (ret) {
                        break;
                    }
                }
                if (!cached) {
                    address_space_cache_destroy(&cache);
                    rcu_read_unlock();
                    locked = false;
                }
            }
            if (cached) {
                ret = address_space_write_cached(&cache, start,
                                snapshot + start, pos - start)
                      == MEMTX_OK ? 0 : -EIO;
                /* Direct RAM writes need normal dirty/TB accounting. */
                if (!ret) {
                    address_space_cache_invalidate(&cache, start, pos - start);
                }
            } else {
                ret = address_space_write(&address_space_memory, b->gpa + start,
                                         MEMTXATTRS_UNSPECIFIED,
                                         snapshot + start, pos - start)
                      == MEMTX_OK ? 0 : -EIO;
            }
        }
        if (ret) {
            break;
        }
        memcpy(b->baseline + start, snapshot + start, pos - start);
    }
    if (pinned) {
        int release_ret = publication_unpin(bc, &cache);

        if (release_ret) {
            ret = release_ret;
        }
    }
    if (locked) {
        address_space_cache_destroy(&cache);
        rcu_read_unlock();
    }
    if (to_device && !ret) {
        smp_wmb();
    }
    return ret;
}

static int snapshot_from_device(VFIOContainerBase *bc, DDevDMABuffer *b)
{
    int ret;

    b->snapshot_ready = false;
    b->snapshot_next = NULL;
    if (b->direction == 1) {
        return 0;
    }
    smp_rmb();
    if (b->pool && !memcmp(b->pool, b->baseline, b->size)) {
        smp_rmb();
        return 0;
    }
    ret = buffer_pool_copy(bc->ddev_dma, b, 0,
                           b->scratch, b->size, false);
    if (ret) {
        return ret;
    }
    smp_rmb();
    b->snapshot_ready = true;
    return 0;
}

static int sync_buffer(VFIOContainerBase *bc, DDevDMABuffer *b, bool to_device)
{
    int ret;

    if (to_device) {
        if (b->direction == 2) {
            return 0;
        }
        if (address_space_read(&address_space_memory, b->gpa,
                               MEMTXATTRS_UNSPECIFIED, b->scratch, b->size)
            != MEMTX_OK) {
            return -EIO;
        }
    } else {
        ret = snapshot_from_device(bc, b);
        if (ret || !b->snapshot_ready) {
            return ret;
        }
        b->snapshot_ready = false;
    }
    return merge_buffer(bc, b, b->scratch, to_device);
}


/*
 * A temporary view borrows the registered buffer's storage. Only the selected
 * bytes of its baseline are updated; neither registration nor lifetime changes.
 */
static DDevDMABuffer buffer_view(DDevDMABuffer *b, uint64_t offset,
                                 uint64_t size)
{
    DDevDMABuffer part = *b;

    assert(offset <= b->size && size <= b->size - offset);
    part.iova += offset;
    part.gpa += offset;
    part.size = size;
    if (part.pool) {
        part.pool += offset;
    }
    part.baseline += offset;
    part.scratch += offset;
    part.snapshot_ready = false;
    part.snapshot_next = NULL;
    return part;
}

/*
 * Queue submission may touch only part of a mapping or span several mappings.
 * Check the entire registration coverage before publishing any CPU changes.
 * Preserve registration order and every overlapping registration's baseline.
 * The caller must first publish device completions and supply all descriptor
 * and payload ranges transferred back to the device before ringing its tail.
 */
bool ddev_vfio_dma_range_covered(VFIOContainerBase *bc, hwaddr iova,
                                 uint64_t size)
{
    hwaddr pos, end;

    if (!bc || !bc->ddev_dma || !size || size > 64 * MiB ||
        iova + size < iova) {
        return false;
    }
    end = iova + size;
    if (bc->ddev_dma->page_indexed) {
        for (pos = iova; pos < end; ) {
            DDevDMABuffer *b = buffer_at(bc->ddev_dma, pos);
            if (!b) {
                return false;
            }
            pos = MIN(end, b->iova + b->size);
        }
        return true;
    }
    for (pos = iova; pos < end; ) {
        hwaddr covered = pos;

        for (GList *p = bc->ddev_dma->buffers; p; p = p->next) {
            DDevDMABuffer *b = p->data;

            if (b->iova <= pos && pos - b->iova < b->size) {
                covered = MAX(covered, MIN(end, b->iova + b->size));
            }
        }
        if (covered == pos) {
            return false;
        }
        pos = covered;
    }
    return true;
}

int ddev_vfio_dma_sync_to_device_range(VFIOContainerBase *bc, hwaddr iova,
                                       uint64_t size)
{
    DDevVFIODMA *ctx;
    hwaddr end;
    int ret;

    if (!bc || !bc->ddev_dma) {
        return -ENODEV;
    }
    if (!size || size > 64 * MiB || iova + size < iova) {
        return -EINVAL;
    }
    ctx = bc->ddev_dma;
    end = iova + size;
    /*
     * Keep the general path's newest-registration-first publication order,
     * including failure behavior and distinct IOVAs aliasing one guest page.
     * Small native ranges need only a bounded stack array; larger ranges use
     * the existing list rather than allocate a temporary sorting structure.
     */
    if (ctx->page_indexed && (end - 1) / 4096 - iova / 4096 < 16) {
        DDevDMABuffer *selected[16];
        unsigned count = 0;

        for (hwaddr pos = iova; pos < end; ) {
            DDevDMABuffer *b = buffer_at(ctx, pos);
            unsigned n;

            /* Validate every page before publishing, without a second lookup. */
            if (!b) {
                return -ENOENT;
            }
            n = count++;

            while (n && selected[n - 1]->registration_sequence <
                        b->registration_sequence) {
                selected[n] = selected[n - 1];
                n--;
            }
            selected[n] = b;
            pos = MIN(end, b->iova + b->size);
        }
        for (unsigned n = 0; n < count; n++) {
            DDevDMABuffer *b = selected[n];
            hwaddr start = MAX(iova, b->iova);
            hwaddr stop = MIN(end, b->iova + b->size);
            DDevDMABuffer part = buffer_view(b, start - b->iova, stop - start);

            ret = sync_buffer(bc, &part, true);
            if (ret) {
                return ret;
            }
        }
        return 0;
    }
    if (!ddev_vfio_dma_range_covered(bc, iova, size)) {
        return -ENOENT;
    }
    for (GList *p = ctx->buffers; p; p = p->next) {
        DDevDMABuffer *b = p->data;
        hwaddr start = MAX(iova, b->iova);
        hwaddr stop = MIN(end, b->iova + b->size);
        DDevDMABuffer part;

        if (start >= stop) {
            continue;
        }
        part = buffer_view(b, start - b->iova, stop - start);
        ret = sync_buffer(bc, &part, true);
        if (ret) {
            return ret;
        }
    }
    return 0;
}

static DDevDMABuffer *buffer_slice(DDevDMABuffer *b, uint64_t offset,
                                   uint64_t size)
{
    DDevDMABuffer *part = buffer_new(NULL, size);

    *part = *b;
    part->iova += offset;
    part->gpa += offset;
    part->size = size;
    if (part->pool) {
        part->pool += offset;
    }
    /* Metadata copying must not retain the original buffer's storage. */
    part->baseline = (uint8_t *)(part + 1);
    part->scratch = part->baseline + size;
    memcpy(part->baseline, b->baseline + offset, size);
    part->snapshot_ready = false;
    part->snapshot_next = NULL;
    return part;
}

/*
 * Called only after the backend has stopped DMA to the invalidated range.
 * Publish device writes before dropping staging memory. A range invalidation
 * may cover multiple mappings, or split one mapping into two surviving parts.
 */
/*
 * Preserve page-index lookup and allocation recycling for bounded batched
 * invalidations. Preflight every map and publish all baselines in the general
 * path's newest-registration-first order before modifying either live list.
 */
static int unmap_native_pages(VFIOContainerBase *bc, hwaddr iova,
                               uint64_t size, bool *handled)
{
    DDevVFIODMA *ctx = bc->ddev_dma;
    DDevDMABuffer *buffers[16];
    DDevDMAMap *maps[16];
    unsigned pages, count = 0;
    int ret;

    *handled = false;
    if (!ctx->page_indexed || (iova & 4095) || !size ||
        (size & 4095) || size > 16 * 4096ULL) {
        return 0;
    }
    pages = size / 4096;
    for (unsigned i = 0; i < pages; i++) {
        hwaddr address = iova + i * 4096ULL;
        DDevDMABuffer *b = buffer_at(ctx, address);
        DDevDMAMap *m = map_at(ctx, address);

        if (m && !map_is_page(m)) {
            return 0;
        }
        maps[i] = m;
        if (b) {
            unsigned n = count++;

            while (n && buffers[n - 1]->registration_sequence <
                         b->registration_sequence) {
                buffers[n] = buffers[n - 1];
                n--;
            }
            buffers[n] = b;
        }
    }
    *handled = true;
    for (unsigned i = 0; i < count; i++) {
        ret = sync_buffer(bc, buffers[i], false);
        if (ret) {
            return ret;
        }
    }
    ddev_iavf_dma_invalidate_container(bc, iova, size);
    for (unsigned i = 0; i < count; i++) {
        DDevDMABuffer *b = buffers[i];

        if (ctx->buffers_tail == b->link) {
            ctx->buffers_tail = b->link->prev;
        }
        g_hash_table_remove(ctx->page_buffers, page_key(b->iova));
        ctx->buffers = g_list_delete_link(ctx->buffers, b->link);
        buffer_retire(ctx, b);
    }
    for (unsigned i = 0; i < pages; i++) {
        DDevDMAMap *m = maps[i];

        if (m) {
            pool_retire_page(ctx, m);
            map_index_remove(ctx, m);
            ctx->maps = g_list_delete_link(ctx->maps, m->link);
            g_free(m);
        }
    }
    ctx->epoch++;
    return 0;
}

int ddev_vfio_dma_unmap(VFIOContainerBase *bc, hwaddr iova, uint64_t size)
{
    DDevVFIODMA *ctx = bc->ddev_dma;
    GList *p, *next;
    hwaddr end;
    int ret;

    if (!ctx) {
        return 0;
    }
    if (!size || (iova + size < iova && iova + size != 0)) {
        return -EINVAL;
    }
    bool handled;

    ret = unmap_native_pages(bc, iova, size, &handled);
    if (handled) {
        return ret;
    }
    /* A valid invalidation may extend to the end of the address space. */
    end = iova + size ? iova + size : UINT64_MAX;
    for (p = ctx->maps; p; p = p->next) {
        DDevDMAMap *m = p->data;
        hwaddr start = MAX(iova, m->iova);
        hwaddr stop = MIN(end, m->iova + m->size);
        uintptr_t page_size = qemu_real_host_page_size();

        if (start < stop &&
            ((start - m->iova) % page_size ||
             (stop < m->iova + m->size &&
              (stop - m->iova) % page_size))) {
            return -EINVAL;
        }
    }
    /* Finish all publications before altering either list on a read error. */
    for (p = ctx->buffers; p; p = p->next) {
        DDevDMABuffer *b = p->data;
        hwaddr start = MAX(iova, b->iova);
        hwaddr stop = MIN(end, b->iova + b->size);
        DDevDMABuffer part;

        if (start >= stop) {
            continue;
        }
        part = *b;
        part.iova = start;
        part.gpa += start - b->iova;
        part.size = stop - start;
        if (part.pool) {
            part.pool += start - b->iova;
        }
        part.baseline += start - b->iova;
        part.scratch += start - b->iova;
        ret = sync_buffer(bc, &part, false);
        if (ret) {
            return ret;
        }
    }
    ddev_iavf_dma_invalidate_container(bc, iova, size);
    for (p = ctx->buffers; p; p = next) {
        DDevDMABuffer *b = p->data;
        hwaddr start = MAX(iova, b->iova);
        hwaddr stop = MIN(end, b->iova + b->size);

        next = p->next;
        if (start >= stop) {
            continue;
        }
        /* Keep surviving slices at the original registration position. */
        if (start > b->iova) {
            ctx->buffers = g_list_insert_before(ctx->buffers, p,
                buffer_slice(b, 0, start - b->iova));
        }
        if (stop < b->iova + b->size) {
            ctx->buffers = g_list_insert_before(ctx->buffers, p,
                buffer_slice(b, stop - b->iova, b->iova + b->size - stop));
        }
        if (ctx->buffers_tail == p) {
            ctx->buffers_tail = p->prev;
        }
        if (ctx->page_indexed) {
            g_hash_table_remove(ctx->page_buffers, page_key(b->iova));
        }
        ctx->buffers = g_list_delete_link(ctx->buffers, p);
        buffer_free(b);
    }
    ctx->epoch++;
    for (p = ctx->maps; p; p = next) {
        DDevDMAMap *m = p->data;
        hwaddr start = MAX(iova, m->iova);
        hwaddr stop = MIN(end, m->iova + m->size);

        next = p->next;
        if (start >= stop) {
            continue;
        }
        map_index_remove(ctx, m);
        if (stop < m->iova + m->size) {
            DDevDMAMap *right = g_new(DDevDMAMap, 1);

            *right = *m;
            right->pool += stop - m->iova;
            right->size -= stop - m->iova;
            right->iova = stop;
            ctx->maps = g_list_prepend(ctx->maps, right);
            right->link = ctx->maps;
            map_index_add(ctx, right);
        }
        munmap(m->pool + start - m->iova, stop - start);
        if (start > m->iova) {
            m->size = start - m->iova;
            map_index_add(ctx, m);
        } else {
            ctx->maps = g_list_delete_link(ctx->maps, p);
            g_free(m);
        }
    }
    page_index_try_enable(ctx);
    return 0;
}

int ddev_vfio_dma_sync(VFIOContainerBase *bc, bool to_device)
{
    int ret;
    DDevDMABuffer *ready = NULL;

    if (!bc || !bc->ddev_dma) {
        return 0;
    }
    if (to_device) {
        /*
         * Merge adjacent registered GPAs into reads of at most 64 KiB.
         * Keep registration order, read every buffer, and never include gaps.
         * One staging allocation serves all batches without a scatter copy.
         */
        for (GList *p = bc->ddev_dma->buffers; p; ) {
            DDevDMABuffer *b = p->data;
            hwaddr lower = b->gpa, upper = b->gpa + b->size;
            GList *end = p->next;

            if (b->direction == 2) {
                p = end;
                continue;
            }
            while (end) {
                DDevDMABuffer *next = end->data;
                hwaddr next_upper = next->gpa + next->size;
                hwaddr new_lower = MIN(lower, next->gpa);
                hwaddr new_upper = MAX(upper, next_upper);

                if (next->direction == 2 ||
                    (next->gpa != upper && next_upper != lower) ||
                    new_upper - new_lower > 64 * KiB) {
                    break;
                }
                lower = new_lower;
                upper = new_upper;
                end = end->next;
            }
            if (p->next == end) {
                ret = sync_buffer(bc, b, true);
                if (ret) {
                    return ret;
                }
                p = end;
                continue;
            }
            if (!bc->ddev_dma->read_buffer) {
                bc->ddev_dma->read_buffer = g_malloc(64 * KiB);
            }
            if (address_space_read(&address_space_memory, lower,
                                   MEMTXATTRS_UNSPECIFIED,
                                   bc->ddev_dma->read_buffer, upper - lower)
                != MEMTX_OK) {
                return -EIO;
            }
            for (; p != end; p = p->next) {
                b = p->data;
                ret = merge_buffer(bc, b,
                                    bc->ddev_dma->read_buffer + b->gpa - lower,
                                    true);
                if (ret) {
                    return ret;
                }
            }
        }
        return 0;
    }
    /*
     * Coherent descriptors are registered before their streaming payloads.
     * Capture older descriptor state first, then the newer payload buffers;
     * the DMA read barriers order payload snapshots after observed completion.
     * Publish in the opposite order, using only these snapshots.  Resampling
     * a descriptor after publishing its payload can expose a newly completed
     * descriptor whose DMA payload arrived after that payload's scan.
     */
    /*
     * Snapshot oldest first, prepend changed buffers, then publish newest
     * first. Publication visits only changed snapshots without allocation.
     */
    for (GList *p = bc->ddev_dma->buffers_tail; p; p = p->prev) {
        DDevDMABuffer *b = p->data;

        ret = snapshot_from_device(bc, b);
        if (ret) {
            return ret;
        }
        if (b->snapshot_ready) {
            b->snapshot_next = ready;
            ready = b;
        }
    }
    while (ready) {
        DDevDMABuffer *b = ready;

        ready = b->snapshot_next;
        b->snapshot_next = NULL;
        b->snapshot_ready = false;
        ret = merge_buffer(bc, b, b->scratch, false);
        if (ret) {
            return ret;
        }
    }
    return 0;
}

/*
 * The first physical page registration cannot replace a previous DMA lifetime:
 * materialize preflights the whole request and skips every already-owned page.
 * Preserve queue bases/counts discovered before their first active pool exists.
 * Ordinary translated registration, rollback and revocation retain invalidation.
 */
static void registration_invalidate(VFIOContainerBase *bc, hwaddr iova,
                                     uint64_t size)
{
    if (!ddev_vfio_ram_materializing(bc)) {
        ddev_iavf_dma_invalidate_container(bc, iova, size);
    }
}

/*
 * Guest physical memory and device-visible IOVA need not be identical.
 * Standard IOMMU notifications can register the translated GPA here; the
 * legacy bridge remains an identity-address caller until it is retired.
 */
int ddev_vfio_dma_register(VFIOContainerBase *bc, hwaddr iova, hwaddr gpa,
                           uint64_t size, unsigned direction)
{
    DDevVFIODMA *ctx;
    DDevDMABuffer *b;
    int ret;

    if (!bc || !bc->ddev_dma) {
        return -ENODEV;
    }
    if (!size || size > 64 * MiB || iova + size < iova ||
        gpa + size < gpa || direction > 2) {
        return -EINVAL;
    }
    ctx = bc->ddev_dma;
    page_index_layout(ctx, iova, size);
    if (ctx->page_indexed) {
        b = buffer_at(ctx, iova);
        if (b) {
            if (b->direction != direction || b->gpa != gpa) {
                return -EINVAL;
            }
            b->references++;
            return 0;
        }
    }
    for (GList *p = ctx->page_indexed ? NULL : ctx->buffers; p; p = p->next) {
        b = p->data;
        if (b->iova == iova && b->size == size) {
            if (b->direction != direction || b->gpa != gpa) {
                return -EINVAL;
            }
            b->references++;
            return 0;
        }
        /* Conflicting translations must not share device-visible bytes. */
        if (iova < b->iova + b->size && b->iova < iova + size &&
            gpa - iova != b->gpa - b->iova) {
            return -EBUSY;
        }
    }
    b = buffer_new(ctx, size);
    b->iova = iova;
    b->gpa = gpa;
    b->size = size;
    b->direction = direction;
    b->references = 1;
    if (address_space_read(&address_space_memory, gpa,
                           MEMTXATTRS_UNSPECIFIED, b->baseline, size)
        != MEMTX_OK) {
        buffer_free(b);
        return -EIO;
    }
    DDevDMAMap *m = map_at(ctx, iova);
    if (m && size <= m->size && iova - m->iova <= m->size - size) {
        b->pool = m->pool + iova - m->iova;
    }
    ret = buffer_pool_copy(ctx, b, 0, b->baseline, size, true);
    if (ret) {
        buffer_free(b);
        return ret;
    }
    registration_invalidate(bc, iova, size);
    ctx->epoch++;
    b->generation = ctx->epoch;
    ctx->buffers = g_list_prepend(ctx->buffers, b);
    b->link = ctx->buffers;
    if (ctx->registration_sequence == UINT64_MAX) {
        page_index_disable(ctx);
    } else {
        b->registration_sequence = ++ctx->registration_sequence;
    }
    if (ctx->page_indexed) {
        g_hash_table_insert(ctx->page_buffers, page_key(iova), b);
    }
    if (!ctx->buffers_tail) {
        ctx->buffers_tail = ctx->buffers;
    }
    return 0;
}

int ddev_vfio_dma_command(VFIOContainerBase *bc, unsigned command,
                         hwaddr iova, uint64_t size, unsigned direction)
{
    DDevVFIODMA *ctx;
    DDevDMABuffer *b;
    GList *entry = NULL;
    int ret;
    if (!bc || !bc->ddev_dma) {
        return -ENODEV;
    }
    if (!size || size > 64 * MiB || iova + size < iova || direction > 2) {
        return -EINVAL;
    }
    if (command == DDEV_DMA_REGISTER) {
        return ddev_vfio_dma_register(bc, iova, iova, size, direction);
    }
    ctx = bc->ddev_dma;
    if (ctx->page_indexed) {
        b = buffer_at(ctx, iova);
        if (b && ((b->iova == iova && b->size == size) ||
            ((command == DDEV_DMA_SYNC_CPU || command == DDEV_DMA_SYNC_DEVICE) &&
             size <= b->size && iova - b->iova <= b->size - size))) {
            entry = b->link;
        }
    }
    for (GList *p = ctx->page_indexed ? NULL : ctx->buffers; p; p = p->next) {
        b = p->data;
        if (b->iova == iova && b->size == size) {
            entry = p;
            break;
        }
    }
    /* Range sync requests may cover a subsection of a streaming mapping. */
    if (!ctx->page_indexed && !entry && (command == DDEV_DMA_SYNC_CPU ||
                   command == DDEV_DMA_SYNC_DEVICE)) {
        for (GList *p = ctx->buffers; p; p = p->next) {
            b = p->data;
            if (iova >= b->iova && size <= b->size &&
                iova - b->iova <= b->size - size) {
                entry = p;
                break;
            }
        }
    }
    if (!entry) {
        return -ENOENT;
    }
    b = entry->data;
    switch (command) {
    case DDEV_DMA_UNREGISTER:
        ret = sync_buffer(bc, b, false);
        if (ret) {
            return ret;
        }
        if (!--b->references) {
            ddev_iavf_dma_invalidate_container(bc, iova, size);
            ctx->epoch++;
            if (ctx->buffers_tail == entry) {
                ctx->buffers_tail = entry->prev;
            }
            if (ctx->page_indexed) {
                g_hash_table_remove(ctx->page_buffers, page_key(b->iova));
            }
            ctx->buffers = g_list_delete_link(ctx->buffers, entry);
            buffer_free(b);
        }
        return 0;
    case DDEV_DMA_SYNC_CPU:
    case DDEV_DMA_SYNC_DEVICE: {
        DDevDMABuffer part = buffer_view(b, iova - b->iova, size);

        return sync_buffer(bc, &part, command == DDEV_DMA_SYNC_DEVICE);
    }
    default:
        return -EINVAL;
    }
}

uint64_t ddev_vfio_dma_count(VFIOContainerBase *bc)
{
    return bc && bc->ddev_dma ? g_list_length(bc->ddev_dma->buffers) : 0;
}

uint64_t ddev_vfio_dma_epoch(VFIOContainerBase *bc)
{
    return bc && bc->ddev_dma ? bc->ddev_dma->epoch : 0;
}

/* Read translated CPU-owned bytes without publishing them to hardware. */
int ddev_vfio_dma_read_cpu(VFIOContainerBase *bc, hwaddr iova,
                           void *buffer, uint64_t size)
{
    uint8_t *out = buffer;

    if (!bc || !bc->ddev_dma) {
        return -ENODEV;
    }
    if (!size || size > 64 * MiB || iova + size < iova) {
        return -EINVAL;
    }
    while (size) {
        DDevDMABuffer *found = buffer_at(bc->ddev_dma, iova);
        uint64_t offset, len;
        if (!found) {
            return -ENOENT;
        }
        offset = iova - found->iova;
        len = MIN(size, found->size - offset);
        if (address_space_read(&address_space_memory, found->gpa + offset,
                               MEMTXATTRS_UNSPECIFIED, out, len) != MEMTX_OK) {
            return -EIO;
        }
        out += len;
        iova += len;
        size -= len;
    }
    return 0;
}

/* Read QEMU's already-published baseline, never the live DMA pool. */
int ddev_vfio_dma_read_baseline(VFIOContainerBase *bc, hwaddr iova,
                                void *buffer, uint64_t size)
{
    uint8_t *out = buffer;

    if (!bc || !bc->ddev_dma) {
        return -ENODEV;
    }
    if (!size || size > 64 * MiB || iova + size < iova) {
        return -EINVAL;
    }
    while (size) {
        DDevDMABuffer *found = buffer_at(bc->ddev_dma, iova);
        uint64_t offset, len;
        if (!found) {
            return -ENOENT;
        }
        offset = iova - found->iova;
        len = MIN(size, found->size - offset);
        memcpy(out, found->baseline + offset, len);
        out += len;
        iova += len;
        size -= len;
    }
    return 0;
}

/*
 * Read device staging bytes without publishing them or sampling guest RAM.
 * Queue-aware callers capture completion descriptors before reading payloads.
 */
int ddev_vfio_dma_read_pool(VFIOContainerBase *bc, hwaddr iova,
                            void *destination, uint64_t size)
{
    int ret;

    if (!bc || !bc->ddev_dma) {
        return -ENODEV;
    }
    if (!destination || !size || iova + size < iova) {
        return -EINVAL;
    }
    /*
     * Native single-page reads can validate the registration and reuse its
     * staging pointer with one lookup. The pointer is already maintained by
     * registration/slicing; invalidation retires buffers before pool storage.
     * Cross-page and legacy layouts retain full preflight before any copy.
     */
    if (bc->ddev_dma->page_indexed && size <= 4096 &&
        (iova & 4095) + size <= 4096) {
        DDevDMABuffer *b = buffer_at(bc->ddev_dma, iova);

        if (!b) {
            return -ENOENT;
        }
        if (b->pool && iova >= b->iova &&
            iova - b->iova <= b->size &&
            size <= b->size - (iova - b->iova)) {
            smp_rmb();
            memcpy(destination, b->pool + iova - b->iova, size);
            smp_rmb();
            return 0;
        }
    }
    if (!ddev_vfio_dma_range_covered(bc, iova, size)) {
        return -ENOENT;
    }
    smp_rmb();
    ret = pool_copy(bc->ddev_dma, iova, destination, size, false);
    smp_rmb();
    return ret;
}

/*
 * Sample RX DD, then capture a descriptor under the same registration lifetime.
 * Reuse only an existing native-page pool; no DSM pointer escapes the BQL scope.
 * Keep both read_pool barrier pairs and let the caller recheck the status word.
 */
int ddev_vfio_dma_read_rx_descriptor(VFIOContainerBase *bc, hwaddr iova,
                                      uint8_t *snapshot, uint64_t *status)
{
    static int paired = -1;
    DDevDMABuffer *b;
    DDevDMAMap *m;
    uint8_t bytes[8];
    uint8_t *pool = NULL;
    hwaddr page = iova & ~4095ULL;
    int ret;

    if (paired < 0) {
        const char *mode = getenv("GVM_DDEV_VFIO_RX_DESC_READ_PAIR");

        paired = mode && !strcmp(mode, "1");
    }
    if (!bc || !bc->ddev_dma) {
        return -ENODEV;
    }
    if (!snapshot || !status || iova > UINT64_MAX - 32) {
        return -EINVAL;
    }
    if (paired && bql_locked() && bc->ddev_dma->page_indexed &&
        !(iova & 31)) {
        b = buffer_at(bc->ddev_dma, iova);
        m = b && b->iova == page && b->size == 4096 && b->pool ?
            map_at(bc->ddev_dma, iova) : NULL;
        if (m && m->iova == page && m->size == 4096 && m->pool == b->pool) {
            pool = m->pool + (iova - page);
        }
    }
    if (!pool) {
        ret = ddev_vfio_dma_read_pool(bc, iova + 8, bytes, sizeof(bytes));
        if (ret) {
            return ret;
        }
        *status = ldq_le_p(bytes);
        return (*status & 1) ?
            ddev_vfio_dma_read_pool(bc, iova, snapshot, 32) : 0;
    }
    smp_rmb();
    memcpy(bytes, pool + 8, sizeof(bytes));
    smp_rmb();
    *status = ldq_le_p(bytes);
    if (*status & 1) {
        smp_rmb();
        memcpy(snapshot, pool, 32);
        smp_rmb();
    }
    return 0;
}

/*
 * Submit a caller-owned, validated CPU snapshot without rereading guest RAM.
 * BQL pins registration lifetimes throughout preflight and merge. Reject a
 * device-write-only registration before changing any pool or producer baseline.
 * Preserve device changes outside CPU-modified bytes, as normal range sync does.
 */
int ddev_vfio_dma_submit_snapshot(VFIOContainerBase *bc, hwaddr iova,
                                  const void *snapshot, uint64_t size)
{
    const uint8_t *bytes = snapshot;
    hwaddr end;
    int ret;

    assert(bql_locked());
    if (!bc || !bc->ddev_dma) {
        return -ENODEV;
    }
    if (!snapshot || !size || size > 64 * MiB || iova > UINT64_MAX - size) {
        return -EINVAL;
    }
    if (!ddev_vfio_dma_range_covered(bc, iova, size)) {
        return -ENOENT;
    }
    end = iova + size;
    for (hwaddr pos = iova; pos < end; ) {
        DDevDMABuffer *b = buffer_at(bc->ddev_dma, pos);

        if (b->direction == 2) {
            return -EACCES;
        }
        pos += MIN(end - pos, b->size - (pos - b->iova));
    }
    while (iova < end) {
        DDevDMABuffer *b = buffer_at(bc->ddev_dma, iova);
        uint64_t len = MIN(end - iova, b->size - (iova - b->iova));
        DDevDMABuffer part = buffer_view(b, iova - b->iova, len);

        ret = merge_buffer(bc, &part, (uint8_t *)bytes, true);
        if (ret) {
            return ret;
        }
        iova += len;
        bytes += len;
    }
    smp_wmb();
    return 0;
}

/*
 * RX rearm may read two disjoint buffers from one RAM page in one transaction.
 * Only the original buffer ranges are merged into staging/baselines; bytes in
 * the intervening gap are not published. No pointer survives this invocation.
 */
int ddev_vfio_dma_sync_rx_pair(VFIOContainerBase *bc, hwaddr first,
                                hwaddr second, uint64_t size)
{
    MemoryRegionCache cache = { 0 };
    uint8_t snapshot[4096];
    hwaddr address[2] = { first, second }, lower, upper;
    DDevDMABuffer *b, part[2];
    uint64_t span;
    int ret;

    if (!bc || !bc->ddev_dma) {
        return -ENODEV;
    }
    if (!size || size > 4096 ||
        first > UINT64_MAX - size || second > UINT64_MAX - size) {
        return -EINVAL;
    }
    if (bc->ddev_dma->publication_failed) {
        return -EIO;
    }
    if (!bc->ddev_dma->batched_rx_rearm || !bc->ddev_physical ||
        !bc->ddev_dma->page_indexed || !bql_locked()) {
        goto fallback;
    }
    lower = MIN(first, second);
    upper = MAX(first, second) + size;
    span = upper - lower;
    if (MAX(first, second) - lower < size || span > 4096 ||
        (lower & 4095) + span > 4096) {
        goto fallback;
    }
    b = buffer_at(bc->ddev_dma, first);
    if (!b || b->direction == 2 ||
        buffer_at(bc->ddev_dma, second) != b) {
        goto fallback;
    }
    for (unsigned n = 0; n < 2; n++) {
        if (address[n] < b->iova || address[n] - b->iova > b->size ||
            size > b->size - (address[n] - b->iova)) {
            goto fallback;
        }
        part[n] = buffer_view(b, address[n] - b->iova, size);
    }
    if (((b->gpa + lower - b->iova) & 4095) + span > 4096) {
        goto fallback;
    }
    rcu_read_lock();
    if (address_space_cache_init(&cache, &address_space_memory,
                                  b->gpa + lower - b->iova, span, false) != span ||
        !memory_access_is_direct(cache.mrs.mr, false)) {
        address_space_cache_destroy(&cache);
        rcu_read_unlock();
        goto fallback;
    }
    /* A DSM cache has no direct ptr and retains its mediated read path. */
    ret = address_space_read_cached(&cache, 0, snapshot, span) == MEMTX_OK ?
          0 : -EIO;
    address_space_cache_destroy(&cache);
    rcu_read_unlock();
    for (unsigned n = 0; !ret && n < 2; n++) {
        ret = merge_buffer(bc, &part[n], snapshot + address[n] - lower, true);
    }
    return ret;

fallback:
    ret = ddev_vfio_dma_sync_to_device_range(bc, first, size);
    return ret ? ret : ddev_vfio_dma_sync_to_device_range(bc, second, size);
}

/*
 * Publish only a caller-owned immutable snapshot. Never re-read device memory:
 * doing so could expose a late descriptor completion before its payload.
 * Preflight coverage before the first guest write; merge only changed bytes,
 * preserving CPU modifications and producer baselines outside this range.
 */
int ddev_vfio_dma_publish_snapshot(VFIOContainerBase *bc, hwaddr iova,
                                   const void *snapshot, uint64_t size)
{
    const uint8_t *bytes = snapshot;
    hwaddr end;
    int ret;

    if (!bc || !bc->ddev_dma) {
        return -ENODEV;
    }
    if (!snapshot || !size || iova + size < iova) {
        return -EINVAL;
    }
    if (!ddev_vfio_dma_range_covered(bc, iova, size)) {
        return -ENOENT;
    }
    end = iova + size;
    while (iova < end) {
        DDevDMABuffer *b = buffer_at(bc->ddev_dma, iova);
        uint64_t len = MIN(end - iova, b->size - (iova - b->iova));
        DDevDMABuffer part = buffer_view(b, iova - b->iova, len);

        if (b->direction != 1) {
            ret = merge_buffer(bc, &part, (uint8_t *)bytes, false);
            if (ret) {
                return ret;
            }
        }
        iova += len;
        bytes += len;
    }
    return 0;
}

/*
 * Two immutable RX payload snapshots can borrow one single-page write lease.
 * Merge only their changed bytes: the gap and CPU updates to unchanged bytes
 * remain untouched. The caller publishes completion descriptors afterwards.
 */
static int publish_rx_payload_cached(MemoryRegionCache *cache,
                                      DDevDMABuffer *b,
                                      const uint8_t *snapshot)
{
    uint64_t pos = 0;

    while (pos < b->size) {
        uint64_t start;

        pos = skip_matching_bytes(snapshot, b->baseline, pos, b->size, true);
        start = pos;
        pos = skip_matching_bytes(snapshot, b->baseline, pos, b->size, false);
        if (start == pos) {
            break;
        }
        if (address_space_write_cached(cache, start, snapshot + start,
                                        pos - start) != MEMTX_OK) {
            return -EIO;
        }
        address_space_cache_invalidate(cache, start, pos - start);
        memcpy(b->baseline + start, snapshot + start, pos - start);
    }
    return 0;
}

int ddev_vfio_dma_publish_rx_payload_pair(VFIOContainerBase *bc,
                                           hwaddr first, hwaddr second,
                                           const void *snapshot, uint64_t size)
{
    MemoryRegionCache cache = { 0 };
    const uint8_t *bytes = snapshot;
    hwaddr address[2] = { first, second };
    DDevDMABuffer *b, part[2];
    hwaddr lower, upper;
    uint64_t span;
    bool pinned = false;
    int ret;

    if (!bc || !bc->ddev_dma) {
        return -ENODEV;
    }
    if (!snapshot || !size || size > 4096 ||
        first > UINT64_MAX - size || second > UINT64_MAX - size) {
        return -EINVAL;
    }
    if (bc->ddev_dma->publication_failed) {
        return -EIO;
    }
    if (!bc->ddev_dma->batched_rx_payload ||
        !bc->ddev_dma->pin_publication || !bc->ddev_physical ||
        !bc->ddev_dma->cache_publication || !bql_locked()) {
        goto fallback;
    }
    /* Reject overlapping buffers and leases crossing an IOVA page. */
    lower = MIN(first, second);
    upper = MAX(first, second) + size;
    span = upper - lower;
    if (MAX(first, second) - lower < size || span > 4096 ||
        (lower & 4095) + span > 4096) {
        goto fallback;
    }
    b = buffer_at(bc->ddev_dma, first);
    if (!b || b->direction == 1 ||
        buffer_at(bc->ddev_dma, second) != b) {
        goto fallback;
    }
    for (unsigned n = 0; n < 2; n++) {
        if (address[n] < b->iova || address[n] - b->iova > b->size ||
            size > b->size - (address[n] - b->iova)) {
            goto fallback;
        }
        part[n] = buffer_view(b, address[n] - b->iova, size);
    }
    /* A lease saves work only when both snapshots need publication. */
    if (!memcmp(bytes, part[0].baseline, size) ||
        !memcmp(bytes + size, part[1].baseline, size) ||
        ((b->gpa + lower - b->iova) & 4095) + span > 4096) {
        goto fallback;
    }
    rcu_read_lock();
    if (address_space_cache_init(&cache, &address_space_memory,
                                  b->gpa + lower - b->iova, span, true) != span ||
        !memory_access_is_direct(cache.mrs.mr, true)) {
        address_space_cache_destroy(&cache);
        rcu_read_unlock();
        goto fallback;
    }
    ret = publication_acquire(bc, &cache, span, &pinned);
    if (!ret && !cache.ptr) {
        address_space_cache_destroy(&cache);
        rcu_read_unlock();
        goto fallback;
    }
    for (unsigned n = 0; !ret && n < 2; n++) {
        uint64_t offset = address[n] - lower;
        MemoryRegionCache view = cache;

        view.ptr += offset;
        view.xlat += offset;
        view.len = size;
        ret = publish_rx_payload_cached(&view, &part[n], bytes + n * size);
    }
    if (pinned) {
        int release_ret = publication_unpin(bc, &cache);

        if (release_ret) {
            ret = release_ret;
        }
    }
    address_space_cache_destroy(&cache);
    rcu_read_unlock();
    return ret;

fallback:
    ret = ddev_vfio_dma_publish_snapshot(bc, first, bytes, size);
    return ret ? ret : ddev_vfio_dma_publish_snapshot(bc, second,
                                                       bytes + size, size);
}

/*
 * Three ordered ranges of an immutable X710 32-byte RX writeback. Payload has
 * already been published by the caller. The byte at offset 8 contains DD and
 * must not become visible until both metadata ranges are complete.
 */
static const uint8_t rx_publication_start[] = { 0, 9, 8 };
static const uint8_t rx_publication_end[] = { 8, 32, 9 };

static bool rx_publication_has_three_runs(const uint8_t *snapshot,
                                          const uint8_t *baseline)
{
    unsigned runs = 0;

    for (unsigned i = 0; i < G_N_ELEMENTS(rx_publication_start); i++) {
        uint64_t pos = rx_publication_start[i], end = rx_publication_end[i];

        while (pos < end) {
            uint64_t start;

            pos = skip_matching_bytes(snapshot, baseline, pos, end, true);
            start = pos;
            pos = skip_matching_bytes(snapshot, baseline, pos, end, false);
            if (pos == start) {
                break;
            }
            if (++runs == 3) {
                return true;
            }
        }
    }
    return false;
}

static int publish_rx_cached(MemoryRegionCache *cache, DDevDMABuffer *b,
                              const uint8_t *snapshot)
{
    for (unsigned i = 0; i < G_N_ELEMENTS(rx_publication_start); i++) {
        uint64_t pos = rx_publication_start[i], end = rx_publication_end[i];

        if (i == 2) {
            smp_wmb();
        }
        while (pos < end) {
            uint64_t start;

            pos = skip_matching_bytes(snapshot, b->baseline, pos, end, true);
            start = pos;
            pos = skip_matching_bytes(snapshot, b->baseline, pos, end, false);
            if (pos == start) {
                break;
            }
            if (address_space_write_cached(cache, start, snapshot + start,
                                            pos - start) != MEMTX_OK) {
                return -EIO;
            }
            address_space_cache_invalidate(cache, start, pos - start);
            memcpy(b->baseline + start, snapshot + start, pos - start);
        }
    }
    return 0;
}

static int publish_rx_uncached(VFIOContainerBase *bc, hwaddr iova,
                                const uint8_t *snapshot)
{
    int ret = ddev_vfio_dma_publish_snapshot(bc, iova, snapshot, 8);

    if (!ret) {
        ret = ddev_vfio_dma_publish_snapshot(bc, iova + 9, snapshot + 9, 23);
    }
    if (!ret) {
        smp_wmb();
        ret = ddev_vfio_dma_publish_snapshot(bc, iova + 8, snapshot + 8, 1);
    }
    return ret;
}

/*
 * Share one short-lived translation/DSM lease across the ordered writeback.
 * No pointer or registration is retained across BQL/RCU boundaries. Unsupported
 * layouts keep the original three publications; pin failure never falls back
 * to writing without ownership. Only changed bytes are copied in either path.
 */
int ddev_vfio_dma_publish_rx_descriptor(VFIOContainerBase *bc, hwaddr iova,
                                        const void *snapshot)
{
    MemoryRegionCache cache = { 0 };
    DDevDMABuffer *b, part;
    bool pinned = false;
    int ret;

    if (!bc || !bc->ddev_dma) {
        return -ENODEV;
    }
    if (!snapshot || iova > UINT64_MAX - 32) {
        return -EINVAL;
    }
    if (bc->ddev_dma->publication_failed) {
        return -EIO;
    }
    if (!bc->ddev_dma->ordered_publication || !bc->ddev_physical ||
        !bc->ddev_dma->cache_publication || !bql_locked() || (iova & 31)) {
        return publish_rx_uncached(bc, iova, snapshot);
    }
    b = buffer_at(bc->ddev_dma, iova);
    if (!b || b->direction == 1 || iova - b->iova > b->size ||
        32 > b->size - (iova - b->iova)) {
        return publish_rx_uncached(bc, iova, snapshot);
    }
    part = buffer_view(b, iova - b->iova, 32);
    if (!memcmp(snapshot, part.baseline, 32)) {
        return 0;
    }
    rcu_read_lock();
    if (address_space_cache_init(&cache, &address_space_memory, part.gpa,
                                  32, true) != 32 ||
        !memory_access_is_direct(cache.mrs.mr, true)) {
        address_space_cache_destroy(&cache);
        rcu_read_unlock();
        return publish_rx_uncached(bc, iova, snapshot);
    }
    ret = 0;
    if (rx_publication_has_three_runs(snapshot, part.baseline)) {
        ret = publication_acquire(bc, &cache, 32, &pinned);
    }
    if (!ret) {
        ret = publish_rx_cached(&cache, &part, snapshot);
    }
    if (pinned) {
        int release_ret = publication_unpin(bc, &cache);

        if (release_ret) {
            ret = release_ret;
        }
    }
    address_space_cache_destroy(&cache);
    rcu_read_unlock();
    return ret;
}


/*
 * Publish a contiguous RX completion run using one bounded page lease.
 * The caller has captured immutable writebacks and published every payload.
 * Never span a registration, RAM mapping, host page or BQL/RCU lifetime.
 * Each descriptor still publishes only changed metadata, then its DD byte.
 */
int ddev_vfio_dma_publish_rx_descriptors(VFIOContainerBase *bc, hwaddr iova,
                                         const void *snapshot, unsigned count)
{
    MemoryRegionCache cache = { 0 };
    const uint8_t *bytes = snapshot;
    DDevDMABuffer *b, part;
    uint64_t size = count * 32ULL;
    bool pinned = false;
    int ret;

    if (!bc || !bc->ddev_dma) {
        return -ENODEV;
    }
    if (!snapshot || !count || count > 128 || iova > UINT64_MAX - size) {
        return -EINVAL;
    }
    if (bc->ddev_dma->publication_failed) {
        return -EIO;
    }
    if (!bc->ddev_dma->batched_rx_publication || count == 1 ||
        !bc->ddev_dma->ordered_publication ||
        !bc->ddev_dma->pin_publication || !bc->ddev_physical ||
        !bc->ddev_dma->cache_publication || !bql_locked() || (iova & 31)) {
        goto fallback;
    }
    b = buffer_at(bc->ddev_dma, iova);
    if (!b || b->direction == 1 || iova - b->iova > b->size ||
        size > b->size - (iova - b->iova)) {
        goto fallback;
    }
    part = buffer_view(b, iova - b->iova, size);
    if ((part.gpa & 4095) + size > 4096) {
        goto fallback;
    }
    if (!memcmp(bytes, part.baseline, size)) {
        return 0;
    }
    rcu_read_lock();
    if (address_space_cache_init(&cache, &address_space_memory, part.gpa,
                                  size, true) != size ||
        !memory_access_is_direct(cache.mrs.mr, true)) {
        address_space_cache_destroy(&cache);
        rcu_read_unlock();
        goto fallback;
    }
    ret = publication_acquire(bc, &cache, size, &pinned);
    if (!ret && !cache.ptr) {
        /* No usable local pointer/lease: retain the original ownership path. */
        address_space_cache_destroy(&cache);
        rcu_read_unlock();
        goto fallback;
    }
    for (unsigned n = 0; !ret && n < count; n++) {
        uint64_t offset = n * 32ULL;
        MemoryRegionCache view = cache;
        DDevDMABuffer descriptor = buffer_view(&part, offset, 32);

        /*
         * Borrow the parent's mapping and lease; only the parent is destroyed
         * or unpinned. All dirty accounting uses this descriptor's RAM offset.
         */
        view.ptr += offset;
        view.xlat += offset;
        view.len = 32;
        ret = publish_rx_cached(&view, &descriptor, bytes + offset);
    }
    if (pinned) {
        int release_ret = publication_unpin(bc, &cache);

        if (release_ret) {
            ret = release_ret;
        }
    }
    address_space_cache_destroy(&cache);
    rcu_read_unlock();
    return ret;

fallback:
    for (unsigned n = 0; n < count; n++) {
        ret = ddev_vfio_dma_publish_rx_descriptor(bc, iova + n * 32ULL,
                                                   bytes + n * 32ULL);
        if (ret) {
            return ret;
        }
    }
    return 0;
}

/*
 * RX address caches must distinguish an IOVA's registration lifetimes.
 * Zero rejects non-native layouts, missing pages and device-read-only pages.
 * Unlike registration_sequence (which orders publication), this identity is
 * not renumbered when the page index is reconstructed.
 */
uint64_t ddev_vfio_dma_page_generation(VFIOContainerBase *bc, hwaddr iova)
{
    DDevDMABuffer *b;

    if (!bc || !bc->ddev_dma || !bc->ddev_dma->page_indexed) {
        return 0;
    }
    b = buffer_at(bc->ddev_dma, iova);
    return b && b->direction != 1 ? b->generation : 0;
}

/* Sparse physical DMA: authorization is independent of active pool pages. */
typedef struct DDevRAMRange {
    hwaddr start, end;
    bool readonly;
} DDevRAMRange;

struct DDevVFIORAM {
    GList *ranges;
    bool failed, materializing;
};

static bool ddev_vfio_ram_materializing(VFIOContainerBase *bc)
{
    return bc->ddev_ram && bc->ddev_ram->materializing;
}

static void ddev_vfio_ram_free(VFIOContainerBase *bc)
{
    if (bc->ddev_ram) {
        g_list_free_full(bc->ddev_ram->ranges, g_free);
        g_free(bc->ddev_ram);
        bc->ddev_ram = NULL;
    }
}

static bool ram_extent_valid(hwaddr start, uint64_t size)
{
    return size && !(start & 4095) && !(size & 4095) &&
           size <= UINT64_MAX - start;
}

static DDevRAMRange *ram_range_at(VFIOContainerBase *bc, hwaddr page)
{
    for (GList *p = bc->ddev_ram->ranges; p; p = p->next) {
        DDevRAMRange *r = p->data;

        if (page >= r->start && page < r->end) {
            return r;
        }
    }
    return NULL;
}

int ddev_vfio_ram_add(VFIOContainerBase *bc, hwaddr start, uint64_t size,
                      bool readonly)
{
    DDevRAMRange *r;

    assert(bql_locked());
    if (!bc || !bc->space || bc->space->as != &address_space_memory ||
        !ddev_vfio_dma_enabled()) {
        return -ENOTSUP;
    }
    if (!ram_extent_valid(start, size)) {
        return -EINVAL;
    }
    if (!bc->ddev_ram) {
        bc->ddev_ram = g_new0(struct DDevVFIORAM, 1);
    }
    if (bc->ddev_ram->failed) {
        return -EIO;
    }
    for (GList *p = bc->ddev_ram->ranges; p; p = p->next) {
        r = p->data;
        if (start < r->end && r->start < start + size) {
            return -EBUSY;
        }
    }
    r = g_new(DDevRAMRange, 1);
    *r = (DDevRAMRange) { start, start + size, readonly };
    bc->ddev_ram->ranges = g_list_prepend(bc->ddev_ram->ranges, r);
    return 0;
}

/*
 * Before a queue has been materialized, discover its descriptors through the
 * authorized CPU GPA view. Never dispatch a guessed GPA to an MMIO device or
 * read an entire RAM domain as a substitute for identifying active buffers.
 */
int ddev_vfio_ram_read_cpu(VFIOContainerBase *bc, hwaddr addr, void *data,
                           uint64_t size)
{
    hwaddr end;

    assert(bql_locked());
    if (!bc || !bc->ddev_ram || !bc->space ||
        bc->space->as != &address_space_memory || !ddev_vfio_dma_enabled()) {
        return -ENOTSUP;
    }
    if (bc->ddev_ram->failed) {
        return -EIO;
    }
    if (!data || !size || size > 64 * KiB || size > UINT64_MAX - addr) {
        return -EINVAL;
    }
    end = addr + size;
    for (hwaddr pos = addr; pos < end; ) {
        DDevRAMRange *r = ram_range_at(bc, pos);

        if (!r) {
            return -EACCES;
        }
        pos = MIN(end, r->end);
    }
    return address_space_read(&address_space_memory, addr,
                               MEMTXATTRS_UNSPECIFIED, data, size)
           == MEMTX_OK ? 0 : -EIO;
}

/*
 * Every byte must be authorized before creating the first hardware map.
 * Existing pages retain their registrations and are never part of rollback.
 * RAM permissions, not the previous TX/RX role, determine a page's DMA domain.
 */
int ddev_vfio_ram_materialize(VFIOContainerBase *bc, hwaddr addr, uint64_t size,
                              bool device_writes)
{
    hwaddr start, end, page, *created;
    unsigned count = 0, needed = 0;
    int ret = 0;
    VFIOIOMMUClass *vioc;

    assert(bql_locked());
    if (!bc || !bc->ddev_ram ||
        !bc->space || bc->space->as != &address_space_memory ||
        !ddev_vfio_dma_enabled()) {
        return -ENOTSUP;
    }
    if (bc->ddev_ram->failed) {
        return -EIO;
    }
    if (!size || size > 64 * MiB || addr > UINT64_MAX - size ||
        addr + size > UINT64_MAX - 4095) {
        return -EINVAL;
    }
    if (bc->ddev_ram->materializing) {
        return -EBUSY;
    }
    start = addr & ~UINT64_C(4095);
    end = (addr + size + 4095) & ~UINT64_C(4095);
    for (page = start; page < end; page += 4096) {
        DDevRAMRange *r = ram_range_at(bc, page);
        DDevDMAMap *m = bc->ddev_dma ? map_at(bc->ddev_dma, page) : NULL;

        if (!r || (device_writes && r->readonly)) {
            return -EACCES;
        }
        if (m) {
            DDevDMABuffer *b = buffer_at(bc->ddev_dma, page);

            if (!bc->ddev_dma->page_indexed || m->iova != page ||
                m->size != 4096 || m->readonly != r->readonly || !b ||
                b->iova != page || b->gpa != page || b->size != 4096 ||
                b->direction != (r->readonly ? 1 : 0) || b->pool != m->pool) {
                return -ESTALE;
            }
        } else {
            needed++;
        }
    }
    /* A warm queue reuses its physical pages without allocating rollback state. */
    if (!needed) {
        return 0;
    }
    vioc = VFIO_IOMMU_GET_CLASS(bc);
    created = g_new(hwaddr, needed);
    bc->ddev_ram->materializing = true;
    for (page = start; page < end; page += 4096) {
        DDevRAMRange *r = ram_range_at(bc, page);

        if (bc->ddev_dma && map_at(bc->ddev_dma, page)) {
            continue;
        }
        /* The enabled staging path replaces NULL with its initialized pool. */
        ret = vfio_container_dma_map_iommu(bc, page, page, 4096, NULL,
                                           r->readonly);
        if (ret) {
            goto rollback;
        }
        created[count++] = page;
    }
    bc->ddev_ram->materializing = false;
    g_free(created);
    return 0;
rollback:
    bc->ddev_ram->materializing = false;
    while (count) {
        page = created[--count];
        if (vioc->dma_unmap(bc, page, 4096, NULL) ||
            ddev_vfio_dma_unmap(bc, page, 4096)) {
            /* Keep the pool alive if hardware could still have its mapping. */
            bc->ddev_ram->failed = true;
            ret = -EIO;
            break;
        }
    }
    g_free(created);
    return ret;
}

/* Existing writable identity pages only; never creates or retains a map. */
bool ddev_vfio_ram_identity_range(VFIOContainerBase *bc, hwaddr addr,
                                  uint64_t size)
{
    hwaddr end;

    assert(bql_locked());
    if (!bc || !bc->ddev_physical || !bc->ddev_ram || bc->ddev_ram->failed ||
        bc->ddev_ram->materializing || !bc->space ||
        bc->space->as != &address_space_memory || !bc->ddev_dma ||
        !bc->ddev_dma->page_indexed || !size || size > 64 * MiB ||
        addr > UINT64_MAX - size) {
        return false;
    }
    end = addr + size;
    for (hwaddr pos = addr; pos < end; ) {
        hwaddr page = pos & ~UINT64_C(4095);
        DDevRAMRange *r = ram_range_at(bc, page);
        DDevDMAMap *m = map_at(bc->ddev_dma, page);
        DDevDMABuffer *b = buffer_at(bc->ddev_dma, page);

        if (!r || r->readonly || !m || m->iova != page || m->size != 4096 ||
            m->readonly || !b || b->iova != page || b->gpa != page ||
            b->size != 4096 || b->direction || b->pool != m->pool) {
            return false;
        }
        pos += MIN(end - pos, 4096 - (pos & 4095));
    }
    return true;
}

/*
 * Warm RX pairs share an existing native page mapping. Validate it once.
 * Cold or non-native layouts retain both calls, including their failure order.
 */
int ddev_vfio_ram_materialize_pair(VFIOContainerBase *bc, hwaddr first,
                                   hwaddr second, uint64_t size)
{
    hwaddr lower = MIN(first, second), upper;
    int ret;

    assert(bql_locked());
    if (bc && bc->ddev_dma && bc->ddev_dma->page_indexed &&
        size && size <= 4096 &&
        first <= UINT64_MAX - size && second <= UINT64_MAX - size &&
        first / 4096 == second / 4096 &&
        (first & 4095) + size <= 4096 &&
        (second & 4095) + size <= 4096 &&
        MAX(first, second) - lower >= size &&
        map_at(bc->ddev_dma, lower)) {
        upper = MAX(first, second) + size;
        return ddev_vfio_ram_materialize(bc, lower, upper - lower, true);
    }
    ret = ddev_vfio_ram_materialize(bc, first, size, true);
    if (!ret) {
        ret = ddev_vfio_ram_materialize(bc, second, size, true);
    }
    return ret;
}

/*
 * Backend removal first stops DMA access to every selected active page.
 * Preserve authority on failure and poison the mode: a caller cannot assume
 * retained metadata means that the old hardware mappings are still present.
 */
int ddev_vfio_ram_remove(VFIOContainerBase *bc, hwaddr start, uint64_t size)
{
    VFIOIOMMUClass *vioc;
    GList *next;
    int ret;

    assert(bql_locked());
    if (!bc || !bc->ddev_ram || !ram_extent_valid(start, size)) {
        return -EINVAL;
    }
    if (bc->ddev_ram->failed) {
        return -EIO;
    }
    /* Revoke only owned intervals; a caller must not erase unrelated DMA. */
    for (hwaddr pos = start; pos < start + size; ) {
        DDevRAMRange *r = ram_range_at(bc, pos);

        if (!r) {
            return -EACCES;
        }
        pos = MIN(start + size, r->end);
    }
    vioc = VFIO_IOMMU_GET_CLASS(bc);
    ret = vioc->dma_unmap(bc, start, size, NULL);
    if (!ret) {
        ret = ddev_vfio_dma_unmap(bc, start, size);
    }
    if (ret) {
        bc->ddev_ram->failed = true;
        return ret;
    }
    for (GList *p = bc->ddev_ram->ranges; p; p = next) {
        DDevRAMRange *r = p->data;
        hwaddr lower = MAX(start, r->start);
        hwaddr upper = MIN(start + size, r->end);

        next = p->next;
        if (lower >= upper) {
            continue;
        }
        if (lower > r->start) {
            DDevRAMRange *left = g_new(DDevRAMRange, 1);

            *left = (DDevRAMRange) { r->start, lower, r->readonly };
            bc->ddev_ram->ranges = g_list_prepend(bc->ddev_ram->ranges, left);
        }
        if (upper < r->end) {
            DDevRAMRange *right = g_new(DDevRAMRange, 1);

            *right = (DDevRAMRange) { upper, r->end, r->readonly };
            bc->ddev_ram->ranges = g_list_prepend(bc->ddev_ram->ranges, right);
        }
        bc->ddev_ram->ranges =
            g_list_delete_link(bc->ddev_ram->ranges, p);
        g_free(r);
    }
    return 0;
}
