/* Internal NVIDIA/Nouveau probe interfaces. */
#ifndef NOUVEAU_INTERNAL_H
#define NOUVEAU_INTERNAL_H
#include "nouveau.h"

#define NOUVEAU_BAR0_BYTES 0x01000000u   /* 16 MiB command/MMIO window */

uint32_t nouveau_mmio_read(uint32_t off);
uint64_t nouveau_bar0_physical(void);
uintptr_t nouveau_bar0_mapped(void);
const pci_dev_t *nouveau_pci(void);
#endif
