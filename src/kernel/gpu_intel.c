/* Intel Gen9 HAL adapter. Existing intelgpu stages retain all opt-in policy:
 * GTT objects require the passed GTT self-test, batch submission requires a
 * ready RCS, and display operations only reuse an already activated stage. */
#include "gpu.h"
#include "gpu3d.h"
#include "intelgpu_internal.h"

static bool intel_bound;

static int intel_match(const gpu_device_info_t *info) {
    if (!info) return 0;
    pci_dev_t p;
    memset(&p, 0, sizeof p);
    p.vendor = info->vendor_id;
    p.device = info->device_id;
    p.cls = info->class_code;
    return intelgpu_match(&p) ? 200 : 0;
}
static bool intel_init(gpu_device_t *dev) {
    if (!dev || intel_bound || !intelgpu_available()) return false;
    const pci_dev_t *probed = intelgpu_pci();
    if (!probed || probed->bus != dev->pci.bus || probed->dev != dev->pci.dev || probed->fn != dev->pci.fn)
        return false;
    intel_bound = true;
    snprintf(dev->info.name, sizeof dev->info.name, "%s", intelgpu_name());
    dev->info.capabilities = GPU_CAP_PROBE | GPU_CAP_CPU_READBACK;
    if (intelgpu_gtt_selftest_passed()) dev->info.capabilities |= GPU_CAP_DMA;
    if (intelgpu_display_flip_active()) dev->info.capabilities |= GPU_CAP_2D_SCANOUT;
    if (intelgpu_modeset_active()) dev->info.capabilities |= GPU_CAP_2D_SCANOUT | GPU_CAP_MODESET;
    if (intelgpu_cmd_ready()) dev->info.capabilities |= GPU_CAP_3D | GPU_CAP_FENCE;
    return true;
}

static bool intel_alloc(gpu_device_t *dev, gpu_memory_t *mem, size_t bytes, size_t alignment) {
    (void)dev;
    if (!mem || !bytes || bytes > 0x7FFF0000u || !intelgpu_gtt_selftest_passed()) return false;
    if (alignment < 4096) alignment = 4096;
    if (alignment > 0x80000000u) return false;
    intelgpu_gtt_obj_t *obj = (intelgpu_gtt_obj_t *)kmalloc(sizeof *obj);
    if (!obj) return false;
    if (!intelgpu_gtt_alloc(obj, (uint32_t)bytes, (uint32_t)alignment)) {
        kfree(obj);
        return false;
    }
    mem->system = obj->backing;
    mem->dma_address = obj->phys;
    mem->gpu_address = obj->ggtt_va;
    mem->size = bytes;
    mem->alignment = alignment;
    mem->driver_data = obj;
    return true;
}
static bool intel_free(gpu_device_t *dev, gpu_memory_t *mem) {
    (void)dev;
    if (!mem || !mem->driver_data) return false;
    intelgpu_gtt_obj_t *obj = (intelgpu_gtt_obj_t *)mem->driver_data;
    intelgpu_gtt_free(obj);
    kfree(obj);
    mem->driver_data = NULL;
    mem->system = NULL;
    return true;
}
static void *intel_map(gpu_device_t *dev, gpu_memory_t *mem) {
    (void)dev;
    return mem ? mem->system : NULL;
}

static void intel_mode_from_fb(gpu_mode_t *mode) {
    mode->width = fb_info.width;
    mode->height = fb_info.height;
    mode->pitch = fb_info.pitch;
    mode->bpp = fb_info.bpp;
    mode->framebuffer = fb_info.addr;
    mode->dma_address = fb_info.physical;
}
static bool intel_set_mode(gpu_device_t *dev, gpu_mode_t *mode) {
    (void)dev;
    if (!mode || !mode->width || !mode->height || (mode->bpp && mode->bpp != 32)) return false;
    bool ok = false;
    if (intelgpu_modeset_active()) {
        ok = intelgpu_modeset_apply(mode->width, mode->height);
    } else if (intelgpu_display_flip_active()) {
        /* The legacy display stage is deliberately same-mode only. */
        ok = mode->width == fb_info.width && mode->height == fb_info.height && intelgpu_display_flip();
    }
    if (!ok) return false;
    intel_mode_from_fb(mode);
    return true;
}
static bool intel_present(gpu_device_t *dev, int x, int y, int w, int h) {
    (void)dev;
    if ((!intelgpu_display_flip_active() && !intelgpu_modeset_active()) || !fb_info.addr ||
        x < 0 || y < 0 || w <= 0 || h <= 0 || (uint32_t)x > fb_info.width ||
        (uint32_t)y > fb_info.height || (uint32_t)w > fb_info.width - (uint32_t)x ||
        (uint32_t)h > fb_info.height - (uint32_t)y) return false;
    /* The WRLD GGTT framebuffer is coherent system backing; damage needs no
     * extra hardware command after the CPU writes become visible. */
    __sync_synchronize();
    return true;
}

static bool intel_submit(gpu_device_t *dev, const void *commands, size_t bytes, uint64_t *fence) {
    (void)dev;
    if (!commands || !bytes || (bytes & 3u) || bytes > 128u * 1024u || !intelgpu_cmd_ready() ||
        intelgpu_cmd_wedged()) return false;
    if (!intelgpu_cmd_submit_batch((const uint32_t *)commands, (uint32_t)(bytes / 4u), 2000)) return false;
    uint32_t completed = intelgpu_cmd_last_fence();
    if (fence) *fence = completed;
    return completed != 0;
}
static bool intel_fence_wait(gpu_device_t *dev, uint64_t fence, uint32_t timeout_ms) {
    (void)dev; (void)timeout_ms;
    if (!fence || (fence >> 32)) return false;
    /* intelgpu_cmd_submit_batch() returns only after its GGTT fence is observed. */
    return (int32_t)(intelgpu_cmd_last_fence() - (uint32_t)fence) >= 0;
}
static void intel_diagnostics(gpu_device_t *dev, char *out, size_t cap) {
    (void)dev;
    if (!out || !cap) return;
    snprintf(out, cap, "Intel HAL: %s; stages: %s; last_fence=%08x\n",
             intelgpu_status(), intelgpu_stage_summary(), intelgpu_cmd_last_fence());
}

static const gpu_device_ops_t intel_ops = {
    intel_alloc, intel_free, intel_map, intel_set_mode, intel_present,
    intel_submit, intel_fence_wait, intel_diagnostics
};
const gpu_driver_t gpu_intel_driver = { "intel-gen9", intel_match, intel_init, &intel_ops };
