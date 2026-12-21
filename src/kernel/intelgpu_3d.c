/* Intel Gen9 3D backend integration point. The state encoder and minimal
 * gpu3d_backend_t live in intelgpu_3d_backend.c; gpu3d.c selects it only when
 * intelgpu=3d/all was requested and the RCS probe succeeded. Unsupported
 * draws return false and stay on the CPU renderer. */
#include "kernel.h"
#include "intelgpu_internal.h"
#include "intelgpu_3d_backend.h"

void intelgpu_3d_diagnostics(char *out, size_t cap) {
    intelgpu_3d_diagnostics_internal(out, cap);
}
