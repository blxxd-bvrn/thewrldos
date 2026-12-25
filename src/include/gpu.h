/* Shared GPU hardware abstraction layer.
 *
 * The HAL is a thin adapter over the existing display and 3D drivers. It does
 * not probe or claim PCI hardware by itself: video.c and the vendor drivers
 * retain ownership of discovery, registers and command protocols. Every
 * operation fails closed so callers can retain their CPU rendering path.
 *
 * gpu_set_mode() fills in the framebuffer/pitch fields of gpu_mode_t on
 * success. gpu_present() damages the device's current scanout framebuffer.
 * gpu_submit() submits a backend-native command buffer; fence zero means that
 * no completion token was produced. Memory is contiguous system RAM with a
 * DMA address and, where applicable, a device virtual address (Intel GGTT).
 */
#ifndef GPU_H
#define GPU_H
#include "kernel.h"

/* PCI vendor IDs are used directly so diagnostics remain unambiguous. */
enum {
    GPU_VENDOR_UNKNOWN = 0,
    GPU_VENDOR_AMD     = 0x1002,
    GPU_VENDOR_NVIDIA  = 0x10DE,
    GPU_VENDOR_VMWARE  = 0x15AD,
    GPU_VENDOR_VIRTIO  = 0x1AF4,
    GPU_VENDOR_INTEL   = 0x8086
};

#define GPU_CAP_PROBE        (1u << 0)  /* device identified by an existing driver */
#define GPU_CAP_2D_SCANOUT   (1u << 1)
#define GPU_CAP_MODESET      (1u << 2)
#define GPU_CAP_3D           (1u << 3)
#define GPU_CAP_FENCE        (1u << 4)
#define GPU_CAP_DMA          (1u << 5)
#define GPU_CAP_CPU_READBACK (1u << 6)
#define GPU_CAP_EGL_IMAGE    (1u << 7)  /* reserved; no current adapter claims it */

#define GPU_MAX_DEVICES 8

typedef struct {
    uint32_t width, height;
    uint32_t pitch, bpp, refresh_hz;
    uintptr_t framebuffer;             /* CPU address, filled by set_mode */
    uint64_t dma_address;              /* scanout address when one exists */
} gpu_mode_t;

typedef struct gpu_device gpu_device_t;

typedef struct {
    gpu_device_t *device;
    void *system;                      /* contiguous CPU backing */
    uint64_t dma_address;
    uint64_t gpu_address;              /* GGTT VA on Intel, otherwise zero */
    size_t size, alignment;
    void *driver_data;
    bool allocated;
} gpu_memory_t;

typedef struct {
    char name[64];
    char driver[32];
    uint16_t vendor_id, device_id;
    uint8_t bus, slot, function, class_code, subclass;
    uint32_t capabilities;
    uint64_t memory_bytes;             /* zero when unknown */
    gpu_mode_t current_mode;
} gpu_device_info_t;

typedef struct {
    bool (*alloc)(gpu_device_t *dev, gpu_memory_t *mem, size_t bytes, size_t alignment);
    bool (*free)(gpu_device_t *dev, gpu_memory_t *mem);
    void *(*map)(gpu_device_t *dev, gpu_memory_t *mem);
    bool (*set_mode)(gpu_device_t *dev, gpu_mode_t *mode);
    bool (*present)(gpu_device_t *dev, int x, int y, int w, int h);
    bool (*submit)(gpu_device_t *dev, const void *commands, size_t bytes, uint64_t *fence);
    bool (*fence_wait)(gpu_device_t *dev, uint64_t fence, uint32_t timeout_ms);
    void (*diagnostics)(gpu_device_t *dev, char *out, size_t cap);
} gpu_device_ops_t;

typedef struct {
    const char *name;
    /* Zero is no match. Larger scores win: paravirtual, Intel, AMD, generic. */
    int (*match)(const gpu_device_info_t *info);
    bool (*init)(gpu_device_t *dev);
    const gpu_device_ops_t *ops;
} gpu_driver_t;

struct gpu_device {
    gpu_device_info_t info;
    pci_dev_t pci;
    const gpu_driver_t *driver;
    const gpu_device_ops_t *ops;
    void *driver_data;
    int match_score;
    bool initialized;
};

extern const gpu_driver_t gpu_virtio_driver;
extern const gpu_driver_t gpu_svga_driver;
extern const gpu_driver_t gpu_intel_driver;
extern const gpu_driver_t gpu_amd_driver;
extern const gpu_driver_t gpu_nouveau_driver;
extern const gpu_driver_t gpu_gsp_driver;

/* Enumerate cached PCI display devices and select their best existing driver.
 * This performs no PCI configuration writes and does not invoke vendor probes. */
void gpu_init(void);
/* Register one cached PCI record early; normally gpu_init() is sufficient. */
bool gpu_probe(const pci_dev_t *pci);

gpu_device_t *gpu_best_device(void);
/* Generic inventory-only records are not usable GPU backends. */
bool gpu_device_is_accelerated(gpu_device_t *device);
uint32_t gpu_device_count(void);
gpu_device_t *gpu_device_at(uint32_t index);
const gpu_device_info_t *gpu_device_info(gpu_device_t *device);

bool gpu_memory_alloc(gpu_device_t *device, size_t bytes, size_t alignment, gpu_memory_t *out);
bool gpu_memory_free(gpu_memory_t *memory);
void *gpu_memory_map(gpu_memory_t *memory);
bool gpu_set_mode(gpu_device_t *device, gpu_mode_t *mode);
bool gpu_present(gpu_device_t *device, int x, int y, int w, int h);
bool gpu_submit(gpu_device_t *device, const void *commands, size_t bytes, uint64_t *fence);
bool gpu_fence_wait(gpu_device_t *device, uint64_t fence, uint32_t timeout_ms);
void gpu_diagnostics(char *out, size_t cap);

#endif
