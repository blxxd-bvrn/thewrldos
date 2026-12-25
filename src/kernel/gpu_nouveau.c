/* HAL adapter for legacy NVIDIA/Nouveau. This is scanout-first and fail-closed:
 * memory and scanout are exposed only after the conservative legacy stage has
 * discovered a usable PCRTC layout; raw PFIFO commands are never reported as
 * completed GPU work without a configured channel/fence. */
#include "gpu.h"
#include "gfx.h"
#include "nouveau_internal.h"

static bool legacy_bound;

static int legacy_match(const gpu_device_info_t *info) {
    if (!info || info->vendor_id != GPU_VENDOR_NVIDIA) return 0;
    pci_dev_t p;
    memset(&p, 0, sizeof p);
    p.vendor = info->vendor_id;
    p.device = info->device_id;
    p.cls = info->class_code;
    return nouveau_match(&p) ? 95 : 0;
}
static bool legacy_init(gpu_device_t *dev) {
    if (!dev || legacy_bound || !nouveau_available()) return false;
    bool have_mem = nouveau_mem_ready();
    bool have_cmd = nouveau_cmd_ready();
    bool have_legacy = nouveau_legacy_available();
    if (!have_mem && !have_cmd && !have_legacy) have_legacy = nouveau_legacy_init();
    if (!have_mem && !have_cmd && !have_legacy) return false;
    const pci_dev_t *p = nouveau_pci();
    if (!p || p->bus != dev->pci.bus || p->dev != dev->pci.dev || p->fn != dev->pci.fn) return false;
    legacy_bound = true;
    snprintf(dev->info.name, sizeof dev->info.name, "%s", nouveau_name());
    dev->info.capabilities = GPU_CAP_PROBE | GPU_CAP_CPU_READBACK | GPU_CAP_DMA;
    if (have_legacy) dev->info.capabilities |= GPU_CAP_2D_SCANOUT | GPU_CAP_MODESET;
    dev->info.current_mode.framebuffer = fb_info.addr;
    dev->info.current_mode.dma_address = fb_info.physical;
    return true;
}
static bool legacy_alloc(gpu_device_t *dev, gpu_memory_t *mem, size_t bytes, size_t alignment) {
    (void)dev;
    if (!mem || !bytes || bytes > 64u * 1024u * 1024u) return false;
    if (alignment < 4096) alignment = 4096;
    void *p = kmalloc_aligned_low(bytes, alignment);
    if (!p) return false;
    mem->system = p;
    mem->dma_address = dma_addr(p);
    mem->size = bytes;
    mem->alignment = alignment;
    return true;
}
static bool legacy_free(gpu_device_t *dev, gpu_memory_t *mem) {
    (void)dev;
    if (!mem || !mem->system) return false;
    kfree_aligned(mem->system);
    mem->system = NULL;
    return true;
}
static void *legacy_map(gpu_device_t *dev, gpu_memory_t *mem) {
    (void)dev;
    return mem ? mem->system : NULL;
}
static bool legacy_set_mode(gpu_device_t *dev, gpu_mode_t *mode) {
    (void)dev;
    if (!mode || !mode->width || !mode->height || (mode->bpp && mode->bpp != 32)) return false;
    uintptr_t fb = 0; uint32_t pitch = 0;
    if (!nouveau_legacy_set_mode(mode->width, mode->height, &fb, &pitch)) return false;
    mode->pitch = pitch; mode->bpp = 32;
    mode->framebuffer = fb;
    mode->dma_address = dma_addr((const void *)fb);
    return true;
}
static bool legacy_present(gpu_device_t *dev, int x, int y, int w, int h) {
    (void)dev;
    return nouveau_legacy_present(x, y, w, h);
}
static bool legacy_submit(gpu_device_t *dev, const void *commands, size_t bytes, uint64_t *fence) {
    (void)dev;
    if (fence) *fence = 0;
    if (!commands || !bytes || (bytes & 3u)) return false;
    /* No engine class/copy engine is bound yet, so arbitrary HAL command
     * submission is declined even when the PFIFO GET self-test passed. */
    return nouveau_legacy_submit((const uint32_t *)commands, (uint32_t)(bytes / 4u));
}
static void legacy_diag(gpu_device_t *dev, char *out, size_t cap) {
    (void)dev;
    if (!out || !cap) return;
    char legacy[768];
    legacy[0] = 0;
    nouveau_legacy_diagnostics(legacy, sizeof legacy);
    if (nouveau_mem_ready()) {
        char mem[384], vm[320], cmd[420];
        nouveau_mem_diagnostics(mem, sizeof mem);
        nouveau_vm_diagnostics(vm, sizeof vm);
        nouveau_cmd_diagnostics(cmd, sizeof cmd);
        snprintf(out, cap, "%s\n%s\n%s\n%s", legacy, mem, vm, cmd);
    } else {
        snprintf(out, cap, "%s", legacy);
    }
}
static const gpu_device_ops_t legacy_ops = {
    legacy_alloc, legacy_free, legacy_map, legacy_set_mode, legacy_present,
    legacy_submit, NULL, legacy_diag
};
const gpu_driver_t gpu_nouveau_driver = { "nvidia-legacy-nouveau", legacy_match, legacy_init, &legacy_ops };
