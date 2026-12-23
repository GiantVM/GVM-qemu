/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "qemu/memalign.h"
#include "exec/target_page.h"
#include "exec/page-vary.h"
#include "hw/boards.h"
#include "sysemu/kvm.h"
#include "gvm/device/dma.h"

/* Direct RAM pointers are not coherent across RDMA DSM replicas. */
bool dsm_ram_access(void)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    return kvm_enabled() && ms->local_cpus != ms->smp.cpus && !ms->shm_path;
}

MemTxResult dsm_ram_copy(void *host, void *buffer, size_t length,
                               bool write)
{
    struct kvm_dsm_memcpy copy = {
        .write = write, .host_virt_addr = (uintptr_t)host,
        .userspace_addr = (uintptr_t)buffer, .length = length,
    };
    int ret = kvm_vm_ioctl(kvm_state, KVM_DSM_MEMCPY, &copy);
    if (ret) {
        if (!write) {
            memset(buffer, 0, length);
        }
        error_report("DSM RAM copy failed: %s",
                     strerror(ret < 0 ? -ret : EFAULT));
        return MEMTX_ERROR;
    }
    return MEMTX_OK;
}

/* Only short-lived scatter/gather buffers can use a snapshot. Ring caches,
 * shared VMM mappings and device-owned persistent mappings stay direct.
 */
typedef struct GvmDMAMap {
    MemoryRegion *mr;
    ram_addr_t offset;
    void *ram;
    hwaddr len;
    bool write;
} GvmDMAMap;

G_LOCK_DEFINE_STATIC(gvm_dma_maps);
static GHashTable *gvm_dma_maps;
static size_t gvm_dma_bytes;

static int gvm_dma_copy(void *ram, void *data, hwaddr len, bool write)
{
    struct kvm_dsm_memcpy copy = {
        .write = write,
        .host_virt_addr = (uintptr_t)ram,
        .userspace_addr = (uintptr_t)data,
        .length = len,
    };

    return kvm_vm_ioctl(kvm_state, KVM_GVM_DMA_COPY, &copy);
}

/* Return NULL to use the legacy pin, or the direct/staged mapping. */
static void *try_map(MemoryRegion *mr, ram_addr_t offset, void *ram,
                         hwaddr len, bool write)
{
    struct kvm_dsm_mempin pin = {
        .write = write,
        .host_virt_addr = (uintptr_t)ram,
        .length = len,
    };
    GvmDMAMap *map;
    void *data;
    int ret = kvm_vm_ioctl(kvm_state, KVM_GVM_DMA_TRY_PIN, &pin);

    if (!ret) {
        return ram;
    }
    if (ret != -EAGAIN) {
        return NULL;
    }

    G_LOCK(gvm_dma_maps);
    if (len > 64 * MiB - gvm_dma_bytes) {
        G_UNLOCK(gvm_dma_maps);
        return NULL;
    }
    gvm_dma_bytes += len;
    G_UNLOCK(gvm_dma_maps);

    data = qemu_memalign(TARGET_PAGE_SIZE, len);
    if (write) {
        /* RX returns the initialized prefix. Never expose allocator bytes. */
        memset(data, 0, len);
    } else {
        ret = gvm_dma_copy(ram, data, len, false);
        if (ret) {
            error_report("GiantVM DMA read failed (%d)", ret);
            exit(EXIT_FAILURE);
        }
    }
    map = g_new(GvmDMAMap, 1);
    *map = (GvmDMAMap) { mr, offset, ram, len, write };
    G_LOCK(gvm_dma_maps);
    if (!gvm_dma_maps) {
        gvm_dma_maps = g_hash_table_new(g_direct_hash, g_direct_equal);
    }
    g_hash_table_insert(gvm_dma_maps, data, map);
    G_UNLOCK(gvm_dma_maps);
    return data;
}

MemoryRegion *gvm_dma_unmap(void *data, hwaddr len, bool write, hwaddr used,
                            ram_addr_t *offset)
{
    GvmDMAMap *map;
    MemoryRegion *mr;

    G_LOCK(gvm_dma_maps);
    map = g_hash_table_lookup(gvm_dma_maps, data);
    assert(map && map->write == write && len <= map->len && used <= len);
    g_hash_table_remove(gvm_dma_maps, data);
    G_UNLOCK(gvm_dma_maps);

    if (write && used) {
        int ret = gvm_dma_copy(map->ram, data, used, true);

        if (ret) {
            /* Never publish a completion after an ambiguous write. */
            error_report("GiantVM DMA write failed (%d)", ret);
            exit(EXIT_FAILURE);
        }
    }
    mr = map->mr;
    *offset = map->offset;
    qemu_vfree(data);
    G_LOCK(gvm_dma_maps);
    gvm_dma_bytes -= map->len;
    G_UNLOCK(gvm_dma_maps);
    g_free(map);
    return mr;
}

static int set_pin(void *ram, hwaddr len, bool write, bool unpin)
{
    struct kvm_dsm_mempin pin = {
        .write = write, .unpin = unpin,
        .host_virt_addr = (uintptr_t)ram, .length = len,
    };

    return kvm_vm_ioctl(kvm_state, KVM_DSM_MEMPIN, &pin);
}

void *gvm_dma_map(MemoryRegion *mr, ram_addr_t offset, void *ram, hwaddr len,
                  bool write, bool transient, bool writes_prefix)
{
    int ret;

    /* A short block read may leave bytes untouched. Keep those mappings
     * direct unless the device promises to report the initialized prefix.
     */
    if (transient && MACHINE(qdev_get_machine())->gvm_dma &&
        (!write || writes_prefix || len == 1)) {
        void *data = try_map(mr, offset, ram, len, write);

        if (data) {
            return data;
        }
    }
    ret = set_pin(ram, len, write, false);
    if (ret < 0) {
        error_report("KVM_DSM_MEMPIN failed %d", ret);
        exit(EXIT_FAILURE);
    }
    return ram;
}

void gvm_dma_unpin(void *ram, hwaddr len, bool write)
{
    int ret = set_pin(ram, len, write, true);

    if (ret < 0) {
        error_report("KVM_DSM_MEMPIN unpin failed %d", ret);
    }
}
