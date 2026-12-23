/* AMD GCN / DCE physical GPU bring-up (read-only probe + opt-in DCE modeset).
 * No driver or modeset is claimed until explicitly requested and validated. */
#ifndef AMDGPU_H
#define AMDGPU_H
#include "kernel.h"
#include "devmgr.h"

bool amdgpu_match(const pci_dev_t *p);
bool amdgpu_probe(const pci_dev_t *p);
bool amdgpu_cmdline_requested(void);
bool amdgpu_available(void);
const char *amdgpu_name(void);
const char *amdgpu_status(void);
int amdgpu_generation(void);          /* GCN family 1..4, 0 = none */
int amdgpu_dce_version(void);         /* 6, 8, 10, 11, 12; 0 = none */
const char *amdgpu_stage_summary(void);
void amdgpu_diagnostics(char *out, size_t cap);
extern const driver_t drv_amdgpu;
#endif
