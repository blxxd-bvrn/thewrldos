/* HAL adapter for the existing VirtIO GPU scanout and virgl transport.
 * No PCI transport setup is repeated here; video.c/virtgpu.c own it. */
#include "gpu.h"
#include "virtgpu.h"

typedef struct {
    bool bound;
    uint64_t submissions;
    uint32_t transfers_at_last_submit;
} virtio_hal_state_t;
static virtio_hal_state_t V;

static int virtio_match(const gpu_device_info_t *info) {
    if (!info || info->vendor_id != GPU_VENDOR_VIRTIO) return 0;
    return info->device_id == 0x1050 || info->device_id == 0x1010 ? 320 : 0;
}

static bool virtio_init(gpu_device_t *dev) {
    if (!dev || V.bound || (!virtgpu_available() && !virtgpu_virgl_available())) return false;
    V.bound = true;
    dev->driver_data = &V;
    snprintf(dev->info.name, sizeof dev->info.name, "VirtIO GPU (virtio-gpu/virgl)");
    dev->info.capabilities = GPU_CAP_PROBE | GPU_CAP_DMA | GPU_CAP_CPU_READBACK;
    if (virtgpu_available()) dev->info.capabilities |= GPU_CAP_2D_SCANOUT | GPU_CAP_MODESET;
    if (virtgpu_virgl_available()) dev->info.capabilities |= GPU_CAP_3D | GPU_CAP_FENCE;
    dev->info.current_mode.framebuffer = fb_info.addr;
    dev->info.current_mode.dma_address = fb_info.physical;
    return true;
}

static bool virtio_alloc(gpu_device_t *dev, gpu_memory_t *mem, size_t bytes, size_t alignment) {
    (void)dev;
    if (!mem || !bytes || bytes > 256u * 1024u * 1024u) return false;
    if (alignment < 4096) alignment = 4096;
    void *backing = kmalloc_aligned(bytes, alignment);
    if (!backing) return false;
    mem->system = backing;
    mem->dma_address = dma_addr(backing);
    mem->size = bytes;
    mem->alignment = alignment;
    return true;
}
static bool virtio_free(gpu_device_t *dev, gpu_memory_t *mem) {
    (void)dev;
    if (!mem || !mem->system) return false;
    kfree_aligned(mem->system);
    mem->system = NULL;
    return true;
}
static void *virtio_map(gpu_device_t *dev, gpu_memory_t *mem) {
    (void)dev;
    return mem ? mem->system : NULL;
}

static bool virtio_set_mode(gpu_device_t *dev, gpu_mode_t *mode) {
    (void)dev;
    if (!mode || !mode->width || !mode->height || mode->width > 32768 || mode->height > 32768 ||
        (mode->bpp && mode->bpp != 32)) return false;
    uintptr_t fb = 0;
    uint32_t pitch = 0;
    if (!virtgpu_set_mode((int)mode->width, (int)mode->height, &fb, &pitch)) return false;
    mode->pitch = pitch;
    mode->bpp = 32;
    mode->framebuffer = fb;
    mode->dma_address = dma_addr((const void *)fb);
    return true;
}
static bool virtio_present(gpu_device_t *dev, int x, int y, int w, int h) {
    (void)dev;
    if (!virtgpu_available() || w <= 0 || h <= 0) return false;
    uint32_t before = virtgpu_completed_transfers();
    virtgpu_update(x, y, w, h);
    /* virtgpu_update() is void, so both liveness and its completion counter are
     * checked. A clipped/empty or failed flush is never reported as success. */
    return virtgpu_available() && virtgpu_completed_transfers() != before;
}

static bool virtio_submit(gpu_device_t *dev, const void *commands, size_t bytes, uint64_t *fence) {
    virtio_hal_state_t *s = dev ? (virtio_hal_state_t *)dev->driver_data : NULL;
    if (!s || !virtgpu_virgl_available() || bytes > 65536) return false;
    if (!virtgpu_submit_3d(commands, (uint32_t)bytes)) return false;
    s->submissions++;
    if (!s->submissions) s->submissions++;
    s->transfers_at_last_submit = virtgpu_completed_transfers();
    if (fence) *fence = s->submissions;
    return true;
}
static bool virtio_fence_wait(gpu_device_t *dev, uint64_t fence, uint32_t timeout_ms) {
    virtio_hal_state_t *s = dev ? (virtio_hal_state_t *)dev->driver_data : NULL;
    if (!s || !fence || fence > s->submissions || !virtgpu_virgl_available()) return false;
    /* virtio's SUBMIT_3D response acknowledges queueing, not GPU retirement.
     * A subsequent completed transfer/flush is the only exported ordered
     * completion evidence. Until one is observed, fail rather than fake a
     * completed fence. The existing high-level virgl backend performs its own
     * synchronous 3D readback and does not depend on this conservative token. */
    uint32_t start = timer_ticks(), polls = 0;
    for (;;) {
        if (virtgpu_completed_transfers() != s->transfers_at_last_submit) return true;
        if ((uint32_t)(timer_ticks() - start) >= timeout_ms || ++polls >= 2000000u) return false;
        __asm__ volatile("pause" ::: "memory");
    }
}
static void virtio_diagnostics(gpu_device_t *dev, char *out, size_t cap) {
    virtio_hal_state_t *s = dev ? (virtio_hal_state_t *)dev->driver_data : NULL;
    if (!out || !cap) return;
    snprintf(out, cap,
             "VirtIO HAL: scanout=%u virgl=%u completed_transfers=%u submissions=%llu transfer_epoch=%u\n",
             virtgpu_available() ? 1 : 0, virtgpu_virgl_available() ? 1 : 0,
             virtgpu_completed_transfers(), (unsigned long long)(s ? s->submissions : 0),
             s ? s->transfers_at_last_submit : 0);
}

static const gpu_device_ops_t virtio_ops = {
    virtio_alloc, virtio_free, virtio_map, virtio_set_mode, virtio_present,
    virtio_submit, virtio_fence_wait, virtio_diagnostics
};
const gpu_driver_t gpu_virtio_driver = { "virtio-gpu", virtio_match, virtio_init, &virtio_ops };
