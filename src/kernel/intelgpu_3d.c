/* Intel Gen9 3D backend integration point. The RCS/GTT/display stages do not
 * yet provide the Gen9 EU shader compiler and 3D state encoder, so eligible
 * draws stay on the CPU fallback and no gpu3d_backend_t is registered. */
#include "kernel.h"
#include "intelgpu_internal.h"

void intelgpu_3d_diagnostics(char *out, size_t cap) {
    if (!out || !cap) return;
    snprintf(out, cap, "Intel 3D: not enabled (CPU fallback; Gen9 EU/SM3 shader encoder present, 3D state/submission backend pending)\n");
}
