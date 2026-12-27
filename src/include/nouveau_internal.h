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

/* Pre-GSP Pascal (GP10x) VRAM/VMM/PFIFO foundation (nouveau_mem.c,
 * nouveau_cmd.c).  All stages are opt-in and fail closed; physical hardware
 * validation is outstanding.  The BAR0 0x700000 instance-memory window is used
 * for CPU access to VRAM, so no BAR1 programming/coherency assumption is made
 * for CPU copies. */
#define NOUVEAU_VRAM_PAGE          4096u
#define NOUVEAU_VRAM_WINDOW_REG    0x0001700u
#define NOUVEAU_VRAM_WINDOW_BASE   0x00700000u
#define NOUVEAU_VRAM_WINDOW_SIZE   0x00100000u
#define NOUVEAU_PBAR_FLUSH_REG     0x00070000u
#define NOUVEAU_PBAR1_INST_REG     0x0001704u
#define NOUVEAU_PBAR1_BUSY_REG     0x0001710u
#define NOUVEAU_PFIFO_CHAN_REGS    0x00800000u

typedef struct {
    uint64_t offset;               /* byte offset within VRAM (may exceed 4 GiB) */
    uint32_t bytes;                /* page rounded */
    uint64_t vram_addr;            /* GPU VRAM byte address (same as offset) */
    bool live;
} nouveau_vram_obj_t;

bool nouveau_mem_probe(void);
bool nouveau_mem_ready(void);
uint32_t nouveau_vram_total_mb(void);
uint32_t nouveau_vram_usable_mb(void);
bool nouveau_vram_alloc(nouveau_vram_obj_t *obj, uint32_t bytes, uint32_t align);
void nouveau_vram_free(nouveau_vram_obj_t *obj);
bool nouveau_vram_write(const nouveau_vram_obj_t *obj, uint32_t off,
                        const void *src, uint32_t bytes);
bool nouveau_vram_read(const nouveau_vram_obj_t *obj, uint32_t off,
                       void *dst, uint32_t bytes);
void nouveau_vram_flush(void);
const char *nouveau_mem_status(void);
void nouveau_mem_diagnostics(char *out, size_t cap);
void nouveau_mem_reset(void);

bool nouveau_vm_probe(void);
bool nouveau_vm_ready(void);
uint64_t nouveau_vm_root_addr(void);
const char *nouveau_vm_status(void);
void nouveau_vm_diagnostics(char *out, size_t cap);
void nouveau_vm_reset(void);

bool nouveau_cmd_probe(void);
bool nouveau_cmd_ready(void);
bool nouveau_cmd_wedged(void);
bool nouveau_cmd_submit(const uint32_t *words, uint32_t nwords,
                        uint32_t timeout_ms, uint64_t *fence);
uint64_t nouveau_cmd_last_completed(void);
const char *nouveau_cmd_status(void);
void nouveau_cmd_diagnostics(char *out, size_t cap);
void nouveau_cmd_reset(void);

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
bool gsp_nouveau_preflight(uint16_t device);
const char *gsp_nouveau_status(void);
const char *gsp_nouveau_summary(void);
void gsp_nouveau_report(char *out, size_t cap);
#endif
