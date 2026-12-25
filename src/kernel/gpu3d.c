/* GPU offload backend dispatcher. Each backend owns its own wire protocol and
 * lifecycle; frontends (D3D10/11 and WRLD 3D) use only gpu3d_draw(). The shared
 * HAL registry selects the device, while the established gpu3d_backend_t ABI
 * and its CPU-fallback semantics remain unchanged. */
#include "kernel.h"
#include "gpu.h"
#include "gpu3d.h"
#include "intelgpu_internal.h"
#include "amdgpu_internal.h"
#include "amdgpu_3d_backend.h"

bool gpu_accel = true;
static const gpu3d_backend_t *active;
static gpu_device_t *active_device;

static const gpu3d_backend_t *device_backend(const gpu_device_t *dev) {
    if (!dev) return NULL;
    if (dev->driver == &gpu_virtio_driver) return &gpu3d_virgl_backend;
    if (dev->driver == &gpu_svga_driver) return &gpu3d_svga_backend;
    if (dev->driver == &gpu_intel_driver) return &gpu3d_intel_backend;
    if (dev->driver == &gpu_amd_driver) return &gpu3d_amd_backend;
    return NULL;
}

bool gpu3d_hal_init(void) {
    if (active) return true;
    gpu_init();
    /* Keep the original preference exactly: virgl, SVGA3D, opt-in Intel, opt-in AMD. */
    static const gpu_driver_t *const order[] = {
        &gpu_virtio_driver, &gpu_svga_driver, &gpu_intel_driver, &gpu_amd_driver
    };
    for (size_t pass = 0; pass < ARRAY_LEN(order); pass++) {
        for (uint32_t i = 0; i < gpu_device_count(); i++) {
            gpu_device_t *dev = gpu_device_at(i);
            if (!dev || dev->driver != order[pass]) continue;
            const gpu3d_backend_t *backend = device_backend(dev);
            if (!backend) continue;
            if (backend == &gpu3d_intel_backend && (!intelgpu_available() || !intelgpu_option_3d())) continue;
            if (backend == &gpu3d_amd_backend && (!amdgpu_available() || !amdgpu_3d_option_enabled())) continue;
            if (backend->init && backend->init()) {
                active = backend;
                active_device = dev;
                dev->info.capabilities |= GPU_CAP_3D | GPU_CAP_CPU_READBACK;
                if (backend->completed_draws) dev->info.capabilities |= GPU_CAP_FENCE;
                return true;
            }
        }
    }
    return false;
}
void gpu3d_init(void) { (void)gpu3d_hal_init(); }
const char *gpu3d_hal_device_name(void) { return active_device ? active_device->info.name : "none"; }

static bool backend_ready(void) { return active && active->available && active->available(); }
bool gpu3d_available(void) { return gpu_accel && backend_ready(); }
bool gpu3d_float_depth(void) { return gpu3d_available() && active->float_depth && active->float_depth(); }
const char *gpu3d_name(void) { return gpu3d_available() ? active->name : "native CPU"; }
const char *gpu3d_backend_name(void) { return active ? active->name : "none"; }
uint32_t gpu3d_completed_draws(void) { return active && active->completed_draws ? active->completed_draws() : 0; }
bool gpu3d_draw(const gpu3d_draw_t *d) { return gpu3d_available() && active->draw && active->draw(d); }
