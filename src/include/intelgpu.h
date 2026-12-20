/* Intel Gen9 integrated-graphics bring-up driver (Skylake, Kaby Lake, Coffee
 * Lake, Comet Lake and Gen9 LP). This stage identifies the iGPU, maps its
 * GTTMMADR BAR, runs the render forcewake handshake and reads the render ring
 * registers for diagnostics. It does not program the display engine, GTT
 * entries, rings or 3D state, so firmware scanout and the CPU renderers stay
 * active. A failed probe leaves WRLD Basic Display in charge. */
#ifndef INTELGPU_H
#define INTELGPU_H
#include "kernel.h"
#include "devmgr.h"

bool intelgpu_match(const pci_dev_t *p);
bool intelgpu_probe(const pci_dev_t *p);
bool intelgpu_available(void);
const char *intelgpu_name(void);       /* e.g. "Intel Skylake GT2" */
const char *intelgpu_status(void);     /* last probe result, one line */
void intelgpu_diagnostics(char *out, size_t cap);
extern const driver_t drv_intelgpu;
#endif
