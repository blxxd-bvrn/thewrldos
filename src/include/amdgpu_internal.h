/* Internal interfaces shared by the AMD GCN/DCE stages:
 *   amdgpu.c      PCI match, BAR5 MMIO map, read-only probe
 *   amdgpu_dce.c  DCE CRTC/primary-plane validation + atomic modeset ops */
#ifndef AMDGPU_INTERNAL_H
#define AMDGPU_INTERNAL_H
#include "amdgpu.h"

#define AMDGPU_MMIO_BYTES 0x00040000u   /* 256 KiB MMIO window */

uint32_t amdgpu_mmio_read(uint32_t off);
void amdgpu_mmio_write(uint32_t off, uint32_t value);
uint64_t amdgpu_bar_physical(void);
uintptr_t amdgpu_bar_mapped(void);
const pci_dev_t *amdgpu_pci(void);

/* DCE stage (amdgpu_dce.c). */
bool amdgpu_dce_validate(void);        /* read-only snapshot/plan report */
bool amdgpu_dce_apply(void);           /* opt-in full DCE modeset with rollback */
bool amdgpu_dce_active(void);
const char *amdgpu_dce_status(void);
void amdgpu_dce_diagnostics(char *out, size_t cap);
#endif
