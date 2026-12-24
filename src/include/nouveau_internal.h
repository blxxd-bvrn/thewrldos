/* Internal NVIDIA/Nouveau probe interfaces. */
#ifndef NOUVEAU_INTERNAL_H
#define NOUVEAU_INTERNAL_H
#include "nouveau.h"

#define NOUVEAU_BAR0_BYTES 0x01000000u   /* 16 MiB command/MMIO window */

uint32_t nouveau_mmio_read(uint32_t off);
void nouveau_mmio_write(uint32_t off, uint32_t value);
uint64_t nouveau_bar0_physical(void);
uintptr_t nouveau_bar0_mapped(void);
const pci_dev_t *nouveau_pci(void);

/* GSP firmware glue (gsp_nouveau.c); only used by the kernel build. */
bool gsp_nouveau_run(uint16_t device, bool diag);
const char *gsp_nouveau_status(void);
const char *gsp_nouveau_summary(void);
void gsp_nouveau_report(char *out, size_t cap);
#endif
