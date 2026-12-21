/* GPU offload backend dispatcher. Each backend owns its own wire protocol and
 * lifecycle; frontends (D3D10/11 and WRLD 3D) use only gpu3d_draw(). */
#include "kernel.h"
#include "gpu3d.h"
#include "intelgpu_internal.h"

bool gpu_accel = true;
static const gpu3d_backend_t *active;

void gpu3d_init(void) {
    if (active) return;
    if (gpu3d_virgl_backend.init && gpu3d_virgl_backend.init()) { active = &gpu3d_virgl_backend; return; }
    if (gpu3d_svga_backend.init && gpu3d_svga_backend.init()) { active = &gpu3d_svga_backend; return; }
    if (intelgpu_available() && intelgpu_option_3d() &&
        gpu3d_intel_backend.init && gpu3d_intel_backend.init()) { active = &gpu3d_intel_backend; return; }
}
static bool backend_ready(void) { return active && active->available && active->available(); }
bool gpu3d_available(void) { return gpu_accel && backend_ready(); }
bool gpu3d_float_depth(void) { return gpu3d_available() && active->float_depth && active->float_depth(); }
const char *gpu3d_name(void) { return gpu3d_available() ? active->name : "native CPU"; }
const char *gpu3d_backend_name(void) { return active ? active->name : "none"; }
uint32_t gpu3d_completed_draws(void) { return active && active->completed_draws ? active->completed_draws() : 0; }
bool gpu3d_draw(const gpu3d_draw_t *d) { return gpu3d_available() && active->draw && active->draw(d); }
