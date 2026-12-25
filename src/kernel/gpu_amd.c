/* AMD GCN1..GCN4 HAL adapter. Reuses the opt-in probe, VRAM/GART, PM4/GFX
 * ring and DCE stages; every operation fails closed when its stage is not
 * ready.  No GPU 3D shader backend is claimed: the CPU renderer remains the
 * 3D fallback while native PM4 submission is exposed through gpu_submit(). */
#include "gpu.h"
#include "amdgpu_internal.h"
#include "amdgpu_3d_backend.h"

static bool amd_bound;

typedef struct {
    bool use_gart;
    union {
        amdgpu_vram_obj_t vram;
        amdgpu_gart_obj_t gart;
    } u;
} amd_mem_wrap_t;

static int amd_match(const gpu_device_info_t *info) {
    if (!info) return 0;
    pci_dev_t p;
    memset(&p, 0, sizeof p);
    p.vendor = info->vendor_id;
    p.device = info->device_id;
    p.cls = info->class_code;
    return amdgpu_match(&p) ? 100 : 0;
}
static bool amd_init(gpu_device_t *dev) {
    if (!dev || amd_bound || !amdgpu_available()) return false;
    const pci_dev_t *probed = amdgpu_pci();
    if (!probed || probed->bus != dev->pci.bus || probed->dev != dev->pci.dev || probed->fn != dev->pci.fn)
        return false;
    amd_bound = true;
    snprintf(dev->info.name, sizeof dev->info.name, "%s", amdgpu_name());
    dev->info.capabilities = GPU_CAP_PROBE | GPU_CAP_CPU_READBACK;
    if (amdgpu_vram_selftest_ok() || amdgpu_gart_selftest_ok())
        dev->info.capabilities |= GPU_CAP_DMA;
    if (amdgpu_dce_active()) dev->info.capabilities |= GPU_CAP_2D_SCANOUT | GPU_CAP_MODESET;
    if (amdgpu_cmd_ready()) dev->info.capabilities |= GPU_CAP_FENCE;
    if (amdgpu_3d_available()) dev->info.capabilities |= GPU_CAP_3D | GPU_CAP_CPU_READBACK;
    return true;
}

static bool amd_alloc(gpu_device_t *dev, gpu_memory_t *mem, size_t bytes, size_t alignment) {
    (void)dev;
    if (!mem || !bytes || bytes > 0x7FFF0000u) return false;
    if (alignment < 4096) alignment = 4096;
    if (alignment & (alignment - 1u)) return false;
    bool use_gart = amdgpu_gart_ready() && bytes <= 0x0FF00000u;
    if (!use_gart && (!amdgpu_mem_ready() || bytes > (16u * 1024u * 1024u))) return false;
    amd_mem_wrap_t *w = (amd_mem_wrap_t *)kmalloc(sizeof *w);
    if (!w) return false;
    memset(w, 0, sizeof *w);
    w->use_gart = use_gart;
    if (use_gart) {
        if (!amdgpu_gart_alloc(&w->u.gart, (uint32_t)bytes, (uint32_t)alignment)) {
            kfree(w);
            return false;
        }
        mem->system = w->u.gart.backing;
        mem->dma_address = w->u.gart.phys;
        mem->gpu_address = w->u.gart.va;
    } else {
        if (!amdgpu_vram_alloc(&w->u.vram, (uint32_t)bytes, (uint32_t)alignment)) {
            kfree(w);
            return false;
        }
        mem->system = w->u.vram.backing;
        mem->dma_address = w->u.vram.mc_addr;
        mem->gpu_address = w->u.vram.mc_addr;
    }
    mem->size = bytes;
    mem->alignment = alignment;
    mem->driver_data = w;
    return true;
}
static bool amd_free(gpu_device_t *dev, gpu_memory_t *mem) {
    (void)dev;
    if (!mem || !mem->driver_data) return false;
    amd_mem_wrap_t *w = (amd_mem_wrap_t *)mem->driver_data;
    if (w->use_gart) amdgpu_gart_free(&w->u.gart);
    else amdgpu_vram_free(&w->u.vram);
    kfree(w);
    mem->driver_data = NULL;
    mem->system = NULL;
    return true;
}
static void *amd_map(gpu_device_t *dev, gpu_memory_t *mem) {
    (void)dev;
    return mem ? mem->system : NULL;
}
static bool amd_set_mode(gpu_device_t *dev, gpu_mode_t *mode) {
    (void)dev;
    if (!mode || !amdgpu_dce_active() || !mode->width || !mode->height ||
        mode->width != fb_info.width || mode->height != fb_info.height ||
        (mode->bpp && mode->bpp != 32)) return false;
    if (!amdgpu_dce_apply()) return false;
    mode->width = fb_info.width;
    mode->height = fb_info.height;
    mode->pitch = fb_info.pitch;
    mode->bpp = fb_info.bpp;
    mode->framebuffer = fb_info.addr;
    mode->dma_address = fb_info.physical;
    return true;
}
static bool amd_present(gpu_device_t *dev, int x, int y, int w, int h) {
    (void)dev;
    if (!amdgpu_dce_active() || !fb_info.addr || x < 0 || y < 0 || w <= 0 || h <= 0 ||
        (uint32_t)x > fb_info.width || (uint32_t)y > fb_info.height ||
        (uint32_t)w > fb_info.width - (uint32_t)x || (uint32_t)h > fb_info.height - (uint32_t)y)
        return false;
    __sync_synchronize();
    return true;
}
static bool amd_submit(gpu_device_t *dev, const void *commands, size_t bytes, uint64_t *fence) {
    (void)dev;
    if (!commands || !bytes || (bytes & 3u) || bytes > 128u * 1024u ||
        !amdgpu_cmd_ready() || amdgpu_cmd_wedged()) return false;
    if (!amdgpu_cmd_submit_batch((const uint32_t *)commands, (uint32_t)(bytes / 4u), 2000))
        return false;
    uint32_t completed = amdgpu_cmd_last_fence();
    if (fence) *fence = completed;
    return completed != 0;
}
static bool amd_fence_wait(gpu_device_t *dev, uint64_t fence, uint32_t timeout_ms) {
    (void)dev; (void)timeout_ms;
    if (!fence || (fence >> 32)) return false;
    /* Submissions return only after the GPU-written EOP fence is observed. */
    return amdgpu_cmd_ready() &&
           (int32_t)(amdgpu_cmd_last_fence() - (uint32_t)fence) >= 0;
}
static void amd_diagnostics(gpu_device_t *dev, char *out, size_t cap) {
    (void)dev;
    if (!out || !cap) return;
    snprintf(out, cap,
             "AMD HAL: GCN%d DCE%d; active=%u; VRAM=%uM/%uM; GART=%u; CMD=%u(wedged=%u,fence=%08x); 3D=%s; %s\n",
             amdgpu_generation(), amdgpu_dce_version(), amdgpu_dce_active() ? 1u : 0u,
             amdgpu_vram_usable_mb(), amdgpu_vram_total_mb(),
             amdgpu_gart_ready() ? 1u : 0u, amdgpu_cmd_ready() ? 1u : 0u,
             amdgpu_cmd_wedged() ? 1u : 0u, amdgpu_cmd_last_fence(),
             amdgpu_3d_available() ? "GCN SM3 backend" : "CPU fallback",
             amdgpu_status());
    if (amdgpu_3d_available() || amdgpu_3d_selftest_passed() || amdgpu_3d_option_enabled()) {
        size_t used = strlen(out);
        if (used + 1u < cap) {
            out[used++] = '\n'; out[used] = 0;
            amdgpu_3d_diagnostics(out + used, cap - used);
        }
    }
}

static const gpu_device_ops_t amd_ops = {
    amd_alloc, amd_free, amd_map, amd_set_mode, amd_present,
    amd_submit, amd_fence_wait, amd_diagnostics
};
const gpu_driver_t gpu_amd_driver = { "amd-gcn-dce", amd_match, amd_init, &amd_ops };
