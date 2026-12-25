/* AMD GCN/DCE HAL adapter. This is display-only: there is no AMD 3D or memory
 * submission implementation to claim. DCE validate/apply remains opt-in and is
 * reused only after the existing modeset stage has successfully activated. */
#include "gpu.h"
#include "amdgpu_internal.h"

static bool amd_bound;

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
    if (amdgpu_dce_active()) dev->info.capabilities |= GPU_CAP_2D_SCANOUT | GPU_CAP_MODESET;
    return true;
}
static bool amd_set_mode(gpu_device_t *dev, gpu_mode_t *mode) {
    (void)dev;
    if (!mode || !amdgpu_dce_active() || !mode->width || !mode->height ||
        mode->width != fb_info.width || mode->height != fb_info.height ||
        (mode->bpp && mode->bpp != 32)) return false;
    /* amdgpu_dce_apply() validates as needed, then commits through ms_ops_t.
     * Arbitrary resizing and new framebuffer allocation are not yet exported by
     * the DCE stage, so only its existing active mode can be reapplied. */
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
static void amd_diagnostics(gpu_device_t *dev, char *out, size_t cap) {
    (void)dev;
    if (!out || !cap) return;
    snprintf(out, cap, "AMD HAL: GCN%d DCE%d; active=%u; 3D=unavailable; %s\n",
             amdgpu_generation(), amdgpu_dce_version(), amdgpu_dce_active() ? 1 : 0,
             amdgpu_dce_status());
}

static const gpu_device_ops_t amd_ops = {
    NULL, NULL, NULL, amd_set_mode, amd_present, NULL, NULL, amd_diagnostics
};
const gpu_driver_t gpu_amd_driver = { "amd-gcn-dce", amd_match, amd_init, &amd_ops };
