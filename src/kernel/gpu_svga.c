/* HAL adapter for VMware SVGA II scanout/FIFO and SVGA3D fences.
 * video.c remains the owner of PCI setup, mode registers and the FIFO. */
#include "gpu.h"
#include "gpu3d.h"

typedef struct {
    bool bound;
    uint64_t submissions;
} svga_hal_state_t;
static svga_hal_state_t S;

static int svga_match(const gpu_device_info_t *info) {
    return info && info->vendor_id == GPU_VENDOR_VMWARE && info->device_id == 0x0405 ? 310 : 0;
}
static bool svga_init(gpu_device_t *dev) {
    if (!dev || S.bound) return false;
    uint32_t caps = 0, fifo_caps = 0, hw = 0;
    if (!video_svga_info(&caps, &fifo_caps, &hw)) return false;
    S.bound = true;
    dev->driver_data = &S;
    snprintf(dev->info.name, sizeof dev->info.name, "VMware SVGA II / SVGA3D");
    dev->info.capabilities = GPU_CAP_PROBE | GPU_CAP_2D_SCANOUT | GPU_CAP_MODESET | GPU_CAP_CPU_READBACK;
    if (caps & 0x00100000u) dev->info.capabilities |= GPU_CAP_DMA;
    if (fifo_caps & 1u) dev->info.capabilities |= GPU_CAP_FENCE;
    if ((caps & 0x00004000u) && (caps & 0x00100000u) && (fifo_caps & 1u) && hw >= 0x20000u)
        dev->info.capabilities |= GPU_CAP_3D;
    return true;
}

static bool svga_alloc(gpu_device_t *dev, gpu_memory_t *mem, size_t bytes, size_t alignment) {
    if (!dev || !(dev->info.capabilities & GPU_CAP_DMA) || !mem || !bytes || bytes > 64u * 1024u * 1024u)
        return false;
    if (alignment < 4096) alignment = 4096;
    void *backing = kmalloc_aligned_low(bytes, alignment);
    if (!backing) return false;
    uint64_t dma = dma_addr(backing);
    if (!dma || dma + bytes < dma || dma + bytes > 0x100000000ull) {
        kfree_aligned(backing);
        return false;
    }
    mem->system = backing;
    mem->dma_address = dma;
    mem->size = bytes;
    mem->alignment = alignment;
    return true;
}
static bool svga_free(gpu_device_t *dev, gpu_memory_t *mem) {
    (void)dev;
    if (!mem || !mem->system) return false;
    kfree_aligned(mem->system);
    mem->system = NULL;
    return true;
}
static void *svga_map(gpu_device_t *dev, gpu_memory_t *mem) {
    (void)dev;
    return mem ? mem->system : NULL;
}

static bool svga_set_mode(gpu_device_t *dev, gpu_mode_t *mode) {
    (void)dev;
    if (!mode || !mode->width || !mode->height || (mode->bpp && mode->bpp != 32) ||
        !video_mode_ok((int)mode->width, (int)mode->height)) return false;
    if (!video_svga_start() || !video_set_mode((int)mode->width, (int)mode->height)) return false;
    mode->width = fb_info.width;
    mode->height = fb_info.height;
    mode->pitch = fb_info.pitch;
    mode->bpp = 32;
    mode->framebuffer = fb_info.addr;
    mode->dma_address = fb_info.physical;
    return true;
}
static bool svga_present(gpu_device_t *dev, int x, int y, int w, int h) {
    (void)dev;
    if (x < 0 || y < 0 || w <= 0 || h <= 0 || (uint32_t)x > fb_info.width ||
        (uint32_t)y > fb_info.height || (uint32_t)w > fb_info.width - (uint32_t)x ||
        (uint32_t)h > fb_info.height - (uint32_t)y || !video_svga_start()) return false;
    uint32_t update[] = { 1, (uint32_t)x, (uint32_t)y, (uint32_t)w, (uint32_t)h };
    return video_svga_submit(update, ARRAY_LEN(update));
}

static bool svga_submit(gpu_device_t *dev, const void *commands, size_t bytes, uint64_t *fence) {
    svga_hal_state_t *s = dev ? (svga_hal_state_t *)dev->driver_data : NULL;
    if (!s || !(dev->info.capabilities & GPU_CAP_FENCE) || !commands || !bytes ||
        (bytes & 3u) || bytes / 4u > 65536u) return false;
    if (!video_svga_submit((const uint32_t *)commands, (uint32_t)(bytes / 4u))) return false;
    s->submissions++;
    if (!(uint32_t)s->submissions) s->submissions++;
    if (fence) *fence = s->submissions;
    return true;
}
static bool svga_fence_wait(gpu_device_t *dev, uint64_t fence, uint32_t timeout_ms) {
    svga_hal_state_t *s = dev ? (svga_hal_state_t *)dev->driver_data : NULL;
    if (!s || !fence || fence > s->submissions || !(dev->info.capabilities & GPU_CAP_FENCE)) return false;
    /* Submit/wait for the newest sequence. SVGA fences are ordered, so this also
     * proves every older HAL submission and avoids moving the host fence back. */
    return video_svga_fence((uint32_t)s->submissions, timeout_ms);
}
static void svga_diagnostics(gpu_device_t *dev, char *out, size_t cap) {
    if (!out || !cap) return;
    uint32_t caps = 0, fifo_caps = 0, hw = 0;
    bool info = video_svga_info(&caps, &fifo_caps, &hw);
    svga_hal_state_t *s = dev ? (svga_hal_state_t *)dev->driver_data : NULL;
    snprintf(out, cap, "SVGA HAL: transport=%u caps=%08x fifo=%08x hw=%08x submissions=%llu\n",
             info ? 1 : 0, caps, fifo_caps, hw, (unsigned long long)(s ? s->submissions : 0));
}

static const gpu_device_ops_t svga_ops = {
    svga_alloc, svga_free, svga_map, svga_set_mode, svga_present,
    svga_submit, svga_fence_wait, svga_diagnostics
};
const gpu_driver_t gpu_svga_driver = { "vmware-svga", svga_match, svga_init, &svga_ops };
