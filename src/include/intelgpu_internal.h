/* Internal interfaces shared by the Intel Gen9 driver stages:
 *   intelgpu.c         PCI probe, MMIO/forcewake, option parsing, reporting
 *   intelgpu_gtt.c     display-safe GGTT allocation + PTE round-trip
 *   intelgpu_cmd.c     execlist context/submission probe + reset
 *   intelgpu_display.c read-only display probe + same-mode plane flip
 *   intelgpu_3d.c      optional Gen9 3D backend
 * Only intelgpu.h is public to the rest of the kernel. */
#ifndef INTELGPU_INTERNAL_H
#define INTELGPU_INTERNAL_H
#include "intelgpu.h"

#define INTEL_BAR0_BYTES   (16u * 1024u * 1024u)   /* GTTMMADR */
#define INTEL_GTT_OFFSET   0x00800000u             /* Global GTT PTE alias */
#define INTEL_GTT_BYTES    0x00800000u             /* 1,048,576 8-byte PTEs = 4 GiB */
#define INTEL_GTT_ENTRIES  (INTEL_GTT_BYTES / 8u)
#define INTEL_PAGE_BYTES   4096u

/* First 8 MiB of BAR0: registers (only offsets < 8 MiB are allowed). */
uint32_t intelgpu_mmio_read(uint32_t off);
void intelgpu_mmio_write(uint32_t off, uint32_t value);
/* Full BAR0 32-bit access for the GTT PTE table at +8 MiB (bound < 16 MiB). */
uint32_t intelgpu_bar0_read32(uint32_t off);
void intelgpu_bar0_write32(uint32_t off, uint32_t value);

/* Render forcewake handshake (0x0A278 / 0x00D84), bounded and self-contained. */
bool intelgpu_forcewake_get(void);
bool intelgpu_forcewake_put(void);

uint16_t intelgpu_device_id(void);
const char *intelgpu_family(void);
const char *intelgpu_gt(void);
bool intelgpu_is_lp(void);                 /* Apollo/Gemini Lake (Gen9 LP) */
uint64_t intelgpu_bar0_physical(void);
uintptr_t intelgpu_bar0_mapped(void);
const pci_dev_t *intelgpu_pci(void);
bool intelgpu_option_3d(void);             /* intelgpu=3d or all was requested */

/* ---- Global GTT (intelgpu_gtt.c) -------------------------------------- */
typedef struct {
    uint32_t ggtt_va;      /* 32-bit GGTT virtual address (4 KiB aligned) */
    uint32_t pages;        /* mapped 4 KiB pages */
    uint32_t bytes;        /* requested/backing bytes rounded up to a page */
    uint64_t phys;         /* physical address of backing (identity-mapped, < 4 GiB) */
    void *backing;         /* kmalloc_aligned_low() block */
    bool mapped;
} intelgpu_gtt_obj_t;

bool intelgpu_gtt_probe(const pci_dev_t *p);      /* geometry + reservations + BAR2 */
bool intelgpu_gtt_map_bar2(void);                 /* map GMADR chunks on demand */
bool intelgpu_gtt_selftest(void);                 /* PTE + GMADR round-trip, restores PTE */
void intelgpu_gtt_clear_selftest(void);
void intelgpu_gtt_flush(void);
uint64_t intelgpu_gtt_read_pte(uint32_t index);
bool intelgpu_gtt_alloc(intelgpu_gtt_obj_t *obj, uint32_t bytes, uint32_t align_bytes);
void intelgpu_gtt_free(intelgpu_gtt_obj_t *obj);
bool intelgpu_gtt_bar2_window(uint32_t ggtt_va, uint32_t bytes, volatile uint8_t **out);
bool intelgpu_gtt_bar2_mapped(void);
bool intelgpu_gtt_selftest_passed(void);
const char *intelgpu_gtt_status(void);

/* ---- Display (intelgpu_display.c) ------------------------------------- */
bool intelgpu_display_probe(void);        /* read-only topology/guard scan */
bool intelgpu_display_flip(void);         /* opt-in same-mode linear plane flip */
bool intelgpu_display_flip_active(void);
const char *intelgpu_display_status(void);

/* ---- Gen9 modeset (intelgpu_modeset.c) -------------------------------- */
bool intelgpu_modeset_probe(void);        /* read topology/timing into generic core */
bool intelgpu_modeset_validate(void);     /* read-only snapshot/guard/clock report */
bool intelgpu_modeset_apply(uint32_t width, uint32_t height); /* 0,0 = current mode */
bool intelgpu_modeset_active(void);
const char *intelgpu_modeset_status(void);
void intelgpu_modeset_diagnostics(char *out, size_t cap);

/* ---- Render command streamer (intelgpu_cmd.c) ------------------------- */
bool intelgpu_cmd_probe(void);            /* opt-in execlist no-op/fence probe */
bool intelgpu_cmd_ready(void);            /* probe completed and engine verified */
bool intelgpu_cmd_wedged(void);           /* reset/retry failed; do not submit again */
const char *intelgpu_cmd_status(void);
uint32_t intelgpu_cmd_rpcs(void);         /* last computed RPCS (diagnostics/tests) */

/* Persistent batch executor (intelgpu_cmd.c). Appends a GGTT completion
 * fence and MI_BATCH_BUFFER_END to the caller's batch words, runs it on the
 * persistent Gen9 RCS context and returns true only after the fence word is
 * observed. On timeout it resets/retries once; failure wedges the engine.
 * Callers must leave their authoritative buffers untouched on false. */
bool intelgpu_cmd_submit_batch(const uint32_t *batch_words, uint32_t nwords, uint32_t timeout_ms);
uint32_t intelgpu_cmd_last_fence(void);

/* Per-stage diagnostics appended by intelgpu_diagnostics(). */
void intelgpu_gtt_diagnostics(char *out, size_t cap);
void intelgpu_cmd_diagnostics(char *out, size_t cap);
void intelgpu_display_diagnostics(char *out, size_t cap);
void intelgpu_modeset_diagnostics(char *out, size_t cap);
void intelgpu_3d_diagnostics(char *out, size_t cap);

#endif
