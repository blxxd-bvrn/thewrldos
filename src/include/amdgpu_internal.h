/* Internal interfaces shared by the AMD GCN stages:
 *   amdgpu.c      PCI match, BAR5 MMIO map, option parsing, read-only probe
 *   amdgpu_mem.c  VRAM allocator/mapping and GART/GPUVM (GMC) manager
 *   amdgpu_cmd.c  PM4 packet encoder, GFX ring init, submission/fence/reset
 *   amdgpu_dce.c  DCE CRTC/primary-plane validation + atomic modeset ops */
#ifndef AMDGPU_INTERNAL_H
#define AMDGPU_INTERNAL_H
#include "amdgpu.h"

#define AMDGPU_MMIO_BYTES 0x00040000u   /* 256 KiB MMIO window (bytes) */
/* AMD GCN register constants are dword indices relative to BAR5; MMIO
 * read/write helpers take byte offsets, so multiply by four at the boundary. */
#define AMDGPU_MM_REG(reg) ((uint32_t)(reg) * 4u)

#define AMDGPU_VRAM_PAGE  4096u
#define AMDGPU_VRAM_ALIGN 4096u

uint32_t amdgpu_mmio_read(uint32_t off);
void amdgpu_mmio_write(uint32_t off, uint32_t value);
uint64_t amdgpu_bar_physical(void);
uintptr_t amdgpu_bar_mapped(void);
const pci_dev_t *amdgpu_pci(void);
bool amdgpu_available(void);
int amdgpu_generation(void);
int amdgpu_dce_version(void);
const char *amdgpu_status(void);

/* DCE stage (amdgpu_dce.c). */
bool amdgpu_dce_validate(void);        /* read-only snapshot/plan report */
bool amdgpu_dce_apply(void);           /* opt-in full DCE modeset with rollback */
bool amdgpu_dce_active(void);
const char *amdgpu_dce_status(void);
void amdgpu_dce_diagnostics(char *out, size_t cap);
/* Read-only active scanout geometry (GPU address, pixels, width, height) used
 * by the VRAM allocator to keep the firmware framebuffer reserved. */
bool amdgpu_dce_scanout_info(uint64_t *addr, uint32_t *pitch_px,
                             uint32_t *width, uint32_t *height);

/* VRAM/GART memory stage (amdgpu_mem.c). */
typedef struct {
    uint32_t offset;               /* byte offset within VRAM */
    uint32_t bytes;                /* page rounded */
    uint64_t mc_addr;              /* GPU memory-controller address */
    void *backing;                 /* CPU mapping through the VRAM aperture */
    bool live;
} amdgpu_vram_obj_t;

bool amdgpu_mem_probe(void);
bool amdgpu_mem_ready(void);
bool amdgpu_vram_selftest_ok(void);
uint32_t amdgpu_vram_total_mb(void);
uint32_t amdgpu_vram_usable_mb(void);
uint64_t amdgpu_vram_mc_base(void);
bool amdgpu_vram_alloc(amdgpu_vram_obj_t *obj, uint32_t bytes, uint32_t align);
void amdgpu_vram_free(amdgpu_vram_obj_t *obj);
bool amdgpu_vram_write(const amdgpu_vram_obj_t *obj, uint32_t off,
                       const void *src, uint32_t bytes);
bool amdgpu_vram_read(const amdgpu_vram_obj_t *obj, uint32_t off,
                      void *dst, uint32_t bytes);
void amdgpu_vram_flush(void);
const char *amdgpu_mem_status(void);
void amdgpu_mem_diagnostics(char *out, size_t cap);

typedef struct {
    uint64_t va;                   /* GART virtual address (GPU MC address) */
    uint64_t phys;                 /* system physical backing base */
    uint32_t pages;
    uint32_t bytes;
    void *backing;                 /* kmalloc_aligned_low backing */
    bool live;
} amdgpu_gart_obj_t;

bool amdgpu_gart_probe(void);
bool amdgpu_gart_ready(void);
bool amdgpu_gart_selftest_ok(void);
uint64_t amdgpu_gart_start(void);
uint64_t amdgpu_gart_end(void);
uint64_t amdgpu_gart_table_mc(void);
bool amdgpu_gart_alloc(amdgpu_gart_obj_t *obj, uint32_t bytes, uint32_t align);
void amdgpu_gart_free(amdgpu_gart_obj_t *obj);
const char *amdgpu_gart_status(void);
void amdgpu_gart_diagnostics(char *out, size_t cap);

/* PM4 / GFX command processor stage (amdgpu_cmd.c). */
uint32_t amdgpu_pm4_pkt3(uint32_t opcode, uint32_t payload_dwords);
uint32_t amdgpu_pm4_nop(void);
uint32_t amdgpu_pm4_ib_opcode(int generation);
bool amdgpu_pm4_emit_indirect(uint32_t *out, uint32_t cap_words, int generation,
                              uint64_t addr, uint32_t length_dw, uint32_t vmid,
                              uint32_t *out_words);
bool amdgpu_pm4_emit_eop_fence(uint32_t *out, uint32_t cap_words, int generation,
                               uint64_t addr, uint32_t seq, uint32_t *out_words);
bool amdgpu_cmd_probe(void);
bool amdgpu_cmd_ready(void);
bool amdgpu_cmd_wedged(void);
bool amdgpu_cmd_submit_batch(const uint32_t *words, uint32_t nwords, uint32_t timeout_ms);
uint32_t amdgpu_cmd_last_fence(void);
const char *amdgpu_cmd_status(void);
void amdgpu_cmd_diagnostics(char *out, size_t cap);
#endif
