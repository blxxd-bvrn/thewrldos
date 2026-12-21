/* Intel Gen9 integrated-graphics driver (Skylake, Kaby Lake, Coffee Lake,
 * Comet Lake and Gen9 LP). The default boot is a read-only probe: PCI/BAR0
 * mapping, render forcewake and RCS ring diagnostics. Opt-in command-line
 * stages (intelgpu=gtt|submit|display|all) add a display-safe GGTT allocator
 * and PTE/GMADR self-test, a minimal execlist submission/reset probe, and a
 * same-mode primary-plane flip to a WRLD-owned GGTT framebuffer with rollback.
 * A Gen9 EU/SM3 shader compiler exists in intelgpu_3d_eu.c, but the 3D state
 * and submission backend is not wired yet; GPU draws stay on the CPU fallback.
 * Firmware scanout/WRLD Basic Display remain available throughout, and any
 * failed or unsupported stage leaves them in charge. */
#ifndef INTELGPU_H
#define INTELGPU_H
#include "kernel.h"
#include "devmgr.h"

bool intelgpu_match(const pci_dev_t *p);
bool intelgpu_probe(const pci_dev_t *p);
bool intelgpu_available(void);
const char *intelgpu_name(void);       /* e.g. "Intel Skylake GT2" */
const char *intelgpu_status(void);     /* last probe result, one line */
bool intelgpu_stage_gtt_passed(void);
bool intelgpu_stage_cmd_ready(void);
bool intelgpu_stage_display_active(void);
bool intelgpu_stage_3d_ready(void);
const char *intelgpu_stage_summary(void);
const char *intelgpu_device_detail(void);
void intelgpu_diagnostics(char *out, size_t cap);
extern const driver_t drv_intelgpu;
#endif
