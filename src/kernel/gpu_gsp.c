/* HAL adapter for modern NVIDIA GSP (Turing/Ampere/Ada). It reuses the existing
 * firmware loader and RPC core. The adapter reports only the stages that really
 * completed: firmware/layout preparation, boot when GSP-RM reports init done,
 * and DMA-backed system memory. It never fakes 3D completion or display modeset. */
#include "gpu.h"
#include "gfx.h"
#include "nouveau_internal.h"

static bool gsp_bound;

static int gsp_match(const gpu_device_info_t *info) {
    if (!info || info->vendor_id != GPU_VENDOR_NVIDIA) return 0;
    pci_dev_t p;
    memset(&p, 0, sizeof p);
    p.vendor = info->vendor_id;
    p.device = info->device_id;
    p.cls = info->class_code;
    if (!nouveau_match(&p)) return 0;
    /* Legacy and GSP devices share the vendor table. nouveau_generation is set
     * by the existing probe; use the firmware status to identify this family. */
    if (!nouveau_available()) return 0;
    const char *st = gsp_nouveau_status();
    return st && (strstr(st, "GSP") || strstr(st, "firmware")) ? 90 : 0;
}
static bool gsp_init(gpu_device_t *dev) {
    if (!dev || gsp_bound || !nouveau_available()) return false;
    const pci_dev_t *p = nouveau_pci();
    if (!p || p->bus != dev->pci.bus || p->dev != dev->pci.dev || p->fn != dev->pci.fn) return false;
    const char *summary = gsp_nouveau_summary();
    if (!summary || strstr(summary, "not active")) return false;
    gsp_bound = true;
    snprintf(dev->info.name, sizeof dev->info.name, "NVIDIA GSP (%s)", nouveau_name());
    dev->info.capabilities = GPU_CAP_PROBE | GPU_CAP_CPU_READBACK | GPU_CAP_DMA;
    if (strstr(summary, "GSP firmware booted")) dev->info.capabilities |= GPU_CAP_FENCE;
    /* Display modeset and 3D remain unclaimed until GSP-RM display/resource RPCs
     * are implemented. Basic Display continues to present the composed image. */
    dev->info.current_mode.framebuffer = fb_info.addr;
    dev->info.current_mode.dma_address = fb_info.physical;
    return true;
}
static bool gsp_alloc(gpu_device_t *dev, gpu_memory_t *mem, size_t bytes, size_t alignment) {
    (void)dev;
    if (!mem || !bytes || bytes > 128u * 1024u * 1024u) return false;
    if (alignment < 4096) alignment = 4096;
    void *p = kmalloc_aligned_low(bytes, alignment);
    if (!p) return false;
    mem->system = p;
    mem->dma_address = dma_addr(p);
    mem->size = bytes;
    mem->alignment = alignment;
    return true;
}
static bool gsp_free(gpu_device_t *dev, gpu_memory_t *mem) {
    (void)dev;
    if (!mem || !mem->system) return false;
    kfree_aligned(mem->system);
    mem->system = NULL;
    return true;
}
static void *gsp_map(gpu_device_t *dev, gpu_memory_t *mem) {
    (void)dev;
    return mem ? mem->system : NULL;
}
static void gsp_diag(gpu_device_t *dev, char *out, size_t cap) {
    (void)dev;
    if (!out || !cap) return;
    char rep[640];
    gsp_nouveau_report(rep, sizeof rep);
    snprintf(out, cap, "NVIDIA GSP HAL: %s; %s; DMA memory available; display/3D not claimed; %s\n",
             gsp_nouveau_status(), gsp_nouveau_summary(), rep);
}
static const gpu_device_ops_t gsp_ops = {
    gsp_alloc, gsp_free, gsp_map, NULL, NULL, NULL, NULL, gsp_diag
};
const gpu_driver_t gpu_gsp_driver = { "nvidia-gsp", gsp_match, gsp_init, &gsp_ops };
