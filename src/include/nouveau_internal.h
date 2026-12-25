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

/* Conservative legacy scanout/PFIFO stage (nouveau_legacy.c). It reuses the
 * existing read-only probe and never resets clocks or invents completion fences. */
bool nouveau_legacy_init(void);
bool nouveau_legacy_available(void);
bool nouveau_legacy_scanout_active(void);
bool nouveau_legacy_submit_available(void);
bool nouveau_legacy_set_mode(uint32_t width, uint32_t height, uintptr_t *fb, uint32_t *pitch);
bool nouveau_legacy_present(int x, int y, int w, int h);
bool nouveau_legacy_submit(const uint32_t *words, uint32_t count);
const char *nouveau_legacy_status(void);
void nouveau_legacy_diagnostics(char *out, size_t cap);

/* GSP firmware glue (gsp_nouveau.c); only used by the kernel build. */
bool gsp_nouveau_run(uint16_t device, bool diag);
const char *gsp_nouveau_status(void);
const char *gsp_nouveau_summary(void);
void gsp_nouveau_report(char *out, size_t cap);
#endif
