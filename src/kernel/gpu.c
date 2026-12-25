/* Shared GPU registry and fail-closed public entry points.
 *
 * Discovery uses the cached PCI inventory only. Adapters bind to devices that
 * their existing drivers have already probed; the generic record is just an
 * inventory/fallback record and has no acceleration operations.
 */
#include "gpu.h"

static gpu_device_t devices[GPU_MAX_DEVICES];
static uint32_t device_count;
static bool enumeration_done;

static int generic_match(const gpu_device_info_t *info) {
    return info && info->class_code == 3 ? 10 : 0;
}
static bool generic_init(gpu_device_t *dev) {
    if (!dev) return false;
    /* This is deliberately only an inventory record. No mode, memory, present
     * or submit callback is installed for an unsupported adapter. */
    dev->info.capabilities = GPU_CAP_PROBE;
    return true;
}
static const gpu_driver_t generic_driver = {
    "generic-display", generic_match, generic_init, NULL
};
static const gpu_driver_t *const drivers[] = {
    &gpu_virtio_driver, &gpu_svga_driver, &gpu_intel_driver, &gpu_amd_driver, &gpu_nouveau_driver, &gpu_gsp_driver, &generic_driver
};

static void mode_from_firmware(gpu_mode_t *mode) {
    if (!mode) return;
    memset(mode, 0, sizeof *mode);
    mode->width = fb_info.width;
    mode->height = fb_info.height;
    mode->pitch = fb_info.pitch;
    mode->bpp = fb_info.bpp;
    mode->framebuffer = fb_info.addr;
    mode->dma_address = fb_info.physical;
}

static bool same_pci(const pci_dev_t *a, const pci_dev_t *b) {
    return a->bus == b->bus && a->dev == b->dev && a->fn == b->fn;
}

bool gpu_probe(const pci_dev_t *pci) {
    if (!pci || pci->cls != 3) return false;
    for (uint32_t i = 0; i < device_count; i++)
        if (same_pci(&devices[i].pci, pci)) return devices[i].initialized;
    if (device_count >= GPU_MAX_DEVICES) return false;

    gpu_device_t *dev = &devices[device_count];
    memset(dev, 0, sizeof *dev);
    dev->pci = *pci;
    gpu_device_info_t base;
    memset(&base, 0, sizeof base);
    snprintf(base.name, sizeof base.name, "GPU %04x:%04x", pci->vendor, pci->device);
    base.vendor_id = pci->vendor;
    base.device_id = pci->device;
    base.bus = pci->bus;
    base.slot = pci->dev;
    base.function = pci->fn;
    base.class_code = pci->cls;
    base.subclass = pci->sub;
    mode_from_firmware(&base.current_mode);
    dev->info = base;

    int scores[ARRAY_LEN(drivers)];
    bool tried[ARRAY_LEN(drivers)];
    for (size_t i = 0; i < ARRAY_LEN(drivers); i++) {
        scores[i] = drivers[i]->match ? drivers[i]->match(&base) : 0;
        tried[i] = false;
    }
    for (;;) {
        int best = -1;
        for (size_t i = 0; i < ARRAY_LEN(drivers); i++)
            if (!tried[i] && scores[i] > 0 && (best < 0 || scores[i] > scores[best])) best = (int)i;
        if (best < 0) break;
        size_t i = (size_t)best;
        tried[i] = true;
        dev->info = base;               /* discard partial state from a failed adapter */
        dev->driver = drivers[i];
        dev->ops = drivers[i]->ops;
        dev->match_score = scores[i];
        dev->driver_data = NULL;
        snprintf(dev->info.driver, sizeof dev->info.driver, "%s", drivers[i]->name);
        if (drivers[i]->init && drivers[i]->init(dev)) {
            dev->initialized = true;
            device_count++;
            return true;
        }
    }
    memset(dev, 0, sizeof *dev);
    return false;
}

void gpu_init(void) {
    if (enumeration_done) return;
    enumeration_done = true;
    pci_dev_t *list = NULL;
    int n = pci_list(&list);
    if (!list || n <= 0) return;
    for (int i = 0; i < n && device_count < GPU_MAX_DEVICES; i++)
        if (list[i].cls == 3) (void)gpu_probe(&list[i]);
}

/* True only for a real vendor adapter. A generic display record exists for
 * diagnostics and firmware fallback, but cannot be used as a GPU backend. */
bool gpu_device_is_accelerated(gpu_device_t *device) {
    return device && device->initialized && device->driver && device->ops &&
           device->match_score > 10 && device->info.capabilities != GPU_CAP_PROBE;
}

gpu_device_t *gpu_best_device(void) {
    gpu_init();
    gpu_device_t *best = NULL;
    for (uint32_t i = 0; i < device_count; i++)
        if (devices[i].initialized && (!best || devices[i].match_score > best->match_score)) best = &devices[i];
    return best;
}
uint32_t gpu_device_count(void) { gpu_init(); return device_count; }
gpu_device_t *gpu_device_at(uint32_t index) {
    gpu_init();
    return index < device_count && devices[index].initialized ? &devices[index] : NULL;
}
const gpu_device_info_t *gpu_device_info(gpu_device_t *device) {
    return device && device->initialized ? &device->info : NULL;
}

bool gpu_memory_alloc(gpu_device_t *device, size_t bytes, size_t alignment, gpu_memory_t *out) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (!device || !device->initialized || !device->ops || !device->ops->alloc || !bytes) return false;
    if (!alignment) alignment = 4096;
    if (alignment & (alignment - 1u)) return false;
    if (!device->ops->alloc(device, out, bytes, alignment)) {
        memset(out, 0, sizeof *out);
        return false;
    }
    out->device = device;
    out->allocated = true;
    return true;
}
bool gpu_memory_free(gpu_memory_t *memory) {
    if (!memory || !memory->allocated || !memory->device || !memory->device->ops ||
        !memory->device->ops->free) return false;
    gpu_device_t *dev = memory->device;
    if (!dev->ops->free(dev, memory)) return false;
    memset(memory, 0, sizeof *memory);
    return true;
}
void *gpu_memory_map(gpu_memory_t *memory) {
    if (!memory || !memory->allocated || !memory->device || !memory->device->ops ||
        !memory->device->ops->map) return NULL;
    return memory->device->ops->map(memory->device, memory);
}
bool gpu_set_mode(gpu_device_t *device, gpu_mode_t *mode) {
    if (!device || !device->initialized || !device->ops || !device->ops->set_mode || !mode) return false;
    if (!device->ops->set_mode(device, mode)) return false;
    device->info.current_mode = *mode;
    return true;
}
bool gpu_present(gpu_device_t *device, int x, int y, int w, int h) {
    return device && device->initialized && device->ops && device->ops->present &&
           device->ops->present(device, x, y, w, h);
}
bool gpu_submit(gpu_device_t *device, const void *commands, size_t bytes, uint64_t *fence) {
    if (fence) *fence = 0;
    return device && device->initialized && device->ops && device->ops->submit && commands && bytes &&
           device->ops->submit(device, commands, bytes, fence);
}
bool gpu_fence_wait(gpu_device_t *device, uint64_t fence, uint32_t timeout_ms) {
    return device && device->initialized && device->ops && device->ops->fence_wait && fence &&
           device->ops->fence_wait(device, fence, timeout_ms);
}

static void diag_append(char *out, size_t cap, const char *fmt, ...) {
    if (!out || !cap) return;
    size_t used = strlen(out);
    if (used >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out + used, cap - used, fmt, ap);
    va_end(ap);
}
void gpu_diagnostics(char *out, size_t cap) {
    if (!out || !cap) return;
    out[0] = 0;
    gpu_init();
    gpu_device_t *best = gpu_best_device();
    diag_append(out, cap, "GPU HAL: %u device(s), best=%s\n", device_count,
                best ? best->info.name : "none (CPU fallback)");
    for (uint32_t i = 0; i < device_count; i++) {
        gpu_device_t *dev = &devices[i];
        diag_append(out, cap,
                    "GPU[%u]: %s; driver=%s; PCI %02x:%02x.%u %04x:%04x; score=%d; caps=%08x\n",
                    i, dev->info.name, dev->info.driver, dev->pci.bus, dev->pci.dev, dev->pci.fn,
                    dev->pci.vendor, dev->pci.device, dev->match_score, dev->info.capabilities);
        if (dev->ops && dev->ops->diagnostics) {
            char detail[2048];
            detail[0] = 0;
            dev->ops->diagnostics(dev, detail, sizeof detail);
            if (detail[0]) diag_append(out, cap, "%s%s", detail,
                                       detail[strlen(detail) - 1] == '\n' ? "" : "\n");
        }
    }
    if (!device_count) diag_append(out, cap, "GPU HAL: no accelerated device; CPU fallback remains active\n");
}
