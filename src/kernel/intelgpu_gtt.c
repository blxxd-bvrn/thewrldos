/* Intel Gen9 display-safe Global GTT allocation and PTE round-trip.
 *
 * Gen8+ has a flat 4 KiB Global GTT: one 8-byte PTE per 4 KiB of a 32-bit
 * GGTT address space, PTE = physical_page | PRESENT (bit 0). On Gen9 the
 * table is exposed at BAR0 + 8 MiB (BAR0 is 16 MiB) and GTTMMADR BAR0's
 * sibling BAR2 (GMADR) maps the CPU-visible prefix of the same GGTT.
 *
 * Nothing here touches a PTE that is present or reserved for the active
 * display planes/cursors. The self-test allocates a fresh scratch page,
 * requires every target PTE to be zero, maps it, verifies a GMADR
 * round-trip, then restores it to zero. An unresponsive display/MMIO or a
 * non-zero PTE fails closed. All GPU-visible allocations stay in normal
 * low kernel RAM (identity-mapped, coherent) rather than stolen memory.
 */
#include "kernel.h"
#include "intelgpu_internal.h"

#define GTT_PTE_PRESENT       1ull
#define GTT_PTE_ADDR_MASK     (~0xFFFull)
#define GTT_GGMS_SHIFT        6u
#define GTT_GGMS_MASK         3u
#define GTT_LOW_RESERVE       0x00100000ull          /* WOPCM / page 0 */
#define GTT_GUC_TOP           0xFEE00000ull
#define GTT_GUC_RESERVE_SIZE  0x01200000ull          /* 18 MiB top reserve */
#define GTT_PLANE_STRIDE_MAX  0x8000u                /* 32 KiB */
#define GTT_CURSOR_MAX        0x00040000u            /* 256x256x4 */
#define GTT_TILED_MAX         (64ull * 1024 * 1024)  /* conservative tiled bound */
#define GTT_FLUSH_REG         0x101008u              /* GFX_FLSH_CNTL_GEN6 */
#define GTT_FLUSH_BIT         1u
#define GTT_BAR2_WINDOW       (16u * 1024 * 1024)    /* max one paging_map_mmio */
#define GTT_MAX_CHUNKS        32u                     /* covers up to a 512 MiB aperture */
#define GTT_MAX_RESERVED      32u

#define PLANE_CTL(pipe, plane)   (0x70180u + (uint32_t)(pipe) * 0x1000u + (uint32_t)(plane) * 0x100u)
#define PLANE_STRIDE(pipe, plane)(0x70188u + (uint32_t)(pipe) * 0x1000u + (uint32_t)(plane) * 0x100u)
#define PLANE_SIZE(pipe, plane)  (0x70190u + (uint32_t)(pipe) * 0x1000u + (uint32_t)(plane) * 0x100u)
#define PLANE_SURF(pipe, plane)  (0x7019Cu + (uint32_t)(pipe) * 0x1000u + (uint32_t)(plane) * 0x100u)
#define PLANE_SURFLIVE(pipe, plane)(0x701ACu + (uint32_t)(pipe) * 0x1000u + (uint32_t)(plane) * 0x100u)
#define CURSOR_CTL(pipe)         (0x70080u + (uint32_t)(pipe) * 0x1000u)
#define CURSOR_BASE(pipe)        (0x70084u + (uint32_t)(pipe) * 0x1000u)
#define CURSOR_LIVE(pipe)        (0x700ACu + (uint32_t)(pipe) * 0x1000u)
#define PLANE_SURF_MASK          0xFFFFF000u

typedef struct { uint64_t start, end; } gtt_range_t;

static bool gtt_ready;
static bool gtt_bar2_ok;
static bool gtt_selftest_done, gtt_selftest_ok;
static uint64_t gtt_pte_bytes, gtt_size, gtt_mappable_end, gtt_bar2_phys, gtt_bar2_size;
static uint32_t gtt_pte_count;
static struct { uint32_t base, bytes; uintptr_t map; } gtt_chunks[GTT_MAX_CHUNKS];
static uint32_t gtt_alloc_cursor;                  /* next search ceiling (PTE index) */
static gtt_range_t gtt_reserved[GTT_MAX_RESERVED];
static uint32_t gtt_reserved_count;
static uint32_t gtt_owned_objects, gtt_owned_pages;
static char gtt_status[192] = "not probed";
static char gtt_reason[128];

static void gtt_set_status(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(gtt_status, sizeof gtt_status, fmt, ap);
    va_end(ap);
}
static void gtt_set_reason(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(gtt_reason, sizeof gtt_reason, fmt, ap);
    va_end(ap);
}

#ifndef INTELGPU_HOST_TEST
static volatile uint8_t *gtt_gmadr_ptr(uint32_t va, uint32_t off);
#endif
#ifdef INTELGPU_HOST_TEST
uint32_t intelgpu_test_gmadr_read(uint32_t va, uint32_t off);
void intelgpu_test_gmadr_write(uint32_t va, uint32_t off, uint32_t value);
static uint32_t gmadr_read(uint32_t va, uint32_t off) { return intelgpu_test_gmadr_read(va, off); }
static void gmadr_write(uint32_t va, uint32_t off, uint32_t value) { intelgpu_test_gmadr_write(va, off, value); }
static void gtt_cpu_flush(void) { }
#else
static uint32_t gmadr_read(uint32_t va, uint32_t off) {
    volatile uint8_t *p = gtt_gmadr_ptr(va, off);
    return p ? *(volatile uint32_t *)p : 0xFFFFFFFFu;
}
static void gmadr_write(uint32_t va, uint32_t off, uint32_t value) {
    volatile uint8_t *p = gtt_gmadr_ptr(va, off);
    if (p) *(volatile uint32_t *)p = value;
}
static void gtt_cpu_flush(void) {
    __asm__ volatile("wbinvd; mfence" ::: "memory");
}
#endif

#ifndef INTELGPU_HOST_TEST
/* Map one 16 MiB window of GMADR on demand. BAR2 maps the CPU-visible
 * prefix of the GGTT from offset 0, so chunk N covers GGTT VA N*16 MiB. */
static volatile uint8_t *gtt_gmadr_ptr(uint32_t va, uint32_t off) {
    if (!gtt_bar2_ok || (uint64_t)va + off + 4u > gtt_bar2_size || off > 0xFFCu ||
        ((uint64_t)va + off) + 4u > gtt_mappable_end || ((va + off) & 3u)) return NULL;
    uint32_t idx = (uint32_t)(va / GTT_BAR2_WINDOW);
    if (idx >= GTT_MAX_CHUNKS) return NULL;
    if (!gtt_chunks[idx].map) {
        uint32_t base = idx * GTT_BAR2_WINDOW;
        uint32_t bytes = GTT_BAR2_WINDOW;
        if ((uint64_t)base + bytes > gtt_bar2_size) bytes = (uint32_t)(gtt_bar2_size - base);
        if (!bytes) return NULL;
        uint64_t phys = gtt_bar2_phys + base;
        uintptr_t m = paging_map_mmio(phys, bytes);
        if (!m) return NULL;
        gtt_chunks[idx].base = base; gtt_chunks[idx].bytes = bytes; gtt_chunks[idx].map = m;
    }
    uint32_t delta = va - gtt_chunks[idx].base;
    if (delta + off + 4u > gtt_chunks[idx].bytes) return NULL;
    return (volatile uint8_t *)(gtt_chunks[idx].map + delta + off);
}
#endif

uint64_t intelgpu_gtt_read_pte(uint32_t index) {
    if (!gtt_ready || index >= gtt_pte_count) return 0;
    uint32_t off = INTEL_GTT_OFFSET + index * 8u;
    uint32_t lo = intelgpu_bar0_read32(off);
    uint32_t hi = intelgpu_bar0_read32(off + 4u);
    return ((uint64_t)hi << 32) | lo;
}

static void gtt_write_pte_raw(uint32_t index, uint64_t pte) {
    uint32_t off = INTEL_GTT_OFFSET + index * 8u;
    /* Present/payload lives in the low dword: write high first when mapping.
     * For a clear the low dword is cleared first by the caller path below. */
    intelgpu_bar0_write32(off + 4u, (uint32_t)(pte >> 32));
    intelgpu_bar0_write32(off, (uint32_t)pte);
}
static void gtt_clear_pte_raw(uint32_t index) {
    uint32_t off = INTEL_GTT_OFFSET + index * 8u;
    intelgpu_bar0_write32(off, 0);          /* unpresent first */
    intelgpu_bar0_write32(off + 4u, 0);
}

void intelgpu_gtt_flush(void) {
    /* GFX_FLSH_CNTL_GEN6 is outside the Gen9 forcewake ranges. */
    __asm__ volatile("mfence" ::: "memory");
    __sync_synchronize();
    intelgpu_mmio_write(GTT_FLUSH_REG, GTT_FLUSH_BIT);
    (void)intelgpu_mmio_read(GTT_FLUSH_REG);
}

static bool range_overlaps(uint64_t start, uint64_t end) {
    for (uint32_t i = 0; i < gtt_reserved_count; i++)
        if (start < gtt_reserved[i].end && end > gtt_reserved[i].start) return true;
    return false;
}
static bool reserve_range(uint64_t start, uint64_t end) {
    if (end <= start || start >= gtt_size) return true;
    if (end > gtt_size) end = gtt_size;
    start &= ~0xFFFull;
    end = (end + 0xFFFull) & ~0xFFFull;
    if (end <= start) return true;
    /* Merge with overlapping/adjacent reservations when possible. */
    for (uint32_t i = 0; i < gtt_reserved_count; i++) {
        if (start <= gtt_reserved[i].end && end >= gtt_reserved[i].start) {
            if (start < gtt_reserved[i].start) gtt_reserved[i].start = start;
            if (end > gtt_reserved[i].end) gtt_reserved[i].end = end;
            return true;
        }
    }
    if (gtt_reserved_count >= GTT_MAX_RESERVED) {
        gtt_set_reason("display reservation table full");
        return false;
    }
    gtt_reserved[gtt_reserved_count].start = start;
    gtt_reserved[gtt_reserved_count].end = end;
    gtt_reserved_count++;
    return true;
}

/* Size a memory BAR safely: decode is disabled while writing all-ones, then
 * the original address and command register are restored before any use. */
static bool pci_bar_size64(const pci_dev_t *p, int bar, uint64_t *out, bool *is64_out) {
    uint8_t off = (uint8_t)(0x10 + bar * 4);
    uint32_t orig_lo = pci_cfg_read(p->bus, p->dev, p->fn, off);
    if ((orig_lo & 1u) || orig_lo == 0xFFFFFFFFu) return false;
    bool is64 = (orig_lo & 6u) == 4u;
    uint32_t orig_hi = is64 ? pci_cfg_read(p->bus, p->dev, p->fn, (uint8_t)(off + 4)) : 0;
    if (is64 && orig_hi == 0xFFFFFFFFu) return false;
    uint32_t cmd_full = pci_cfg_read(p->bus, p->dev, p->fn, 0x04);
    uint32_t cmd = cmd_full & 0xFFFFu;
    pci_cfg_write(p->bus, p->dev, p->fn, 0x04, cmd & ~2u);       /* memory decode off */
    pci_cfg_write(p->bus, p->dev, p->fn, off, 0xFFFFFFFFu);
    if (is64) pci_cfg_write(p->bus, p->dev, p->fn, (uint8_t)(off + 4), 0xFFFFFFFFu);
    uint32_t lo = pci_cfg_read(p->bus, p->dev, p->fn, off) & ~0xFu;
    uint32_t hi = is64 ? pci_cfg_read(p->bus, p->dev, p->fn, (uint8_t)(off + 4)) : 0;
    pci_cfg_write(p->bus, p->dev, p->fn, off, orig_lo);
    if (is64) pci_cfg_write(p->bus, p->dev, p->fn, (uint8_t)(off + 4), orig_hi);
    pci_cfg_write(p->bus, p->dev, p->fn, 0x04, cmd);
    (void)cmd_full;
    uint64_t mask = is64 ? (((uint64_t)hi << 32) | lo) : (uint64_t)lo;
    if (!mask) return false;
    uint64_t size = is64 ? (~mask + 1ull) : ((uint64_t)(uint32_t)(~lo) + 1ull);
    if (!size || (size & (size - 1)) || size < GTT_BAR2_WINDOW) return false;
    *out = size;
    if (is64_out) *is64_out = is64;
    return true;
}

/* Read-only reservation of every active/stale display surface. Fails closed
 * on an unresponsive MMIO register. */
static bool reserve_display_surfaces(void) {
    for (int pipe = 0; pipe < 3; pipe++) {
        for (int plane = 0; plane < 3; plane++) {
            uint32_t ctl = intelgpu_mmio_read(PLANE_CTL(pipe, plane));
            uint32_t stride = intelgpu_mmio_read(PLANE_STRIDE(pipe, plane));
            uint32_t size = intelgpu_mmio_read(PLANE_SIZE(pipe, plane));
            uint32_t surf = intelgpu_mmio_read(PLANE_SURF(pipe, plane));
            uint32_t live = intelgpu_mmio_read(PLANE_SURFLIVE(pipe, plane));
            if (ctl == 0xFFFFFFFFu || stride == 0xFFFFFFFFu || size == 0xFFFFFFFFu ||
                surf == 0xFFFFFFFFu || live == 0xFFFFFFFFu) {
                gtt_set_reason("display plane registers unreadable (all ones)");
                return false;
            }
            uint32_t bases[2] = { surf & PLANE_SURF_MASK, live & PLANE_SURF_MASK };
            bool enabled = (ctl & 0x80000000u) != 0;
            for (int b = 0; b < 2; b++) {
                if (!bases[b]) continue;
                uint64_t bytes = 0x1000ull;             /* stale/pending: one guard page */
                if (enabled) {
                    uint32_t tiling = (ctl >> 10) & 7u;
                    if (tiling == 0) {
                        uint32_t pitch = (stride & 0xFFFu) * 64u;
                        uint64_t h = ((uint64_t)size >> 16) + 1ull;
                        uint64_t w = (size & 0xFFFFu) + 1ull;
                        uint64_t min_bytes = w * h * 4ull;
                        bytes = (uint64_t)pitch * h;
                        if (bytes < min_bytes) bytes = min_bytes;
                        if (!bytes || pitch > GTT_PLANE_STRIDE_MAX || h > 16384 || w > 16384)
                            bytes = GTT_TILED_MAX;
                    } else {
                        bytes = GTT_TILED_MAX;
                    }
                }
                if (bytes > gtt_size || bases[b] >= gtt_size || gtt_size - bases[b] < bytes)
                    bytes = gtt_size - bases[b];
                if (!reserve_range(bases[b], bases[b] + bytes + 0x1000ull)) return false;
            }
        }
        uint32_t cntr = intelgpu_mmio_read(CURSOR_CTL(pipe));
        uint32_t base = intelgpu_mmio_read(CURSOR_BASE(pipe));
        uint32_t live = intelgpu_mmio_read(CURSOR_LIVE(pipe));
        if (cntr == 0xFFFFFFFFu || base == 0xFFFFFFFFu || live == 0xFFFFFFFFu) {
            gtt_set_reason("display cursor registers unreadable (all ones)");
            return false;
        }
        uint32_t cb[2] = { base & PLANE_SURF_MASK, live & PLANE_SURF_MASK };
        bool enabled = (cntr & 0x27u) != 0 || (cntr & 0x80000000u) != 0;
        for (int b = 0; b < 2; b++) {
            if (!cb[b]) continue;
            uint64_t bytes = enabled ? GTT_CURSOR_MAX : 0x1000ull;
            if (bytes > gtt_size || cb[b] >= gtt_size || gtt_size - cb[b] < bytes) bytes = gtt_size - cb[b];
            if (!reserve_range(cb[b], cb[b] + bytes + 0x1000ull)) return false;
        }
    }
    return true;
}

bool intelgpu_gtt_map_bar2(void) {
    const pci_dev_t *p = intelgpu_pci();
    gtt_bar2_ok = false;
    gtt_bar2_size = 0;
    memset(gtt_chunks, 0, sizeof gtt_chunks);
    if (!p) { gtt_set_status("GTT unavailable: no PCI device"); return false; }
    bool is_io = true;
    uint64_t bar2 = pci_bar64(p, 2, &is_io);
    if (is_io || !bar2 || bar2 + GTT_BAR2_WINDOW < bar2) {
        gtt_set_status("GTT: GMADR BAR2 missing/not memory (%llx)", (unsigned long long)bar2);
        return false;
    }
    uint64_t size = 0; bool is64 = false;
    if (!pci_bar_size64(p, 2, &size, &is64)) {
        gtt_set_status("GTT: GMADR BAR2 size could not be determined safely");
        return false;
    }
    if (size > (uint64_t)GTT_MAX_CHUNKS * GTT_BAR2_WINDOW)
        size = (uint64_t)GTT_MAX_CHUNKS * GTT_BAR2_WINDOW;
    gtt_bar2_phys = bar2;
    gtt_bar2_size = size;
    /* Validate the first window now; later windows map on first use. */
    uintptr_t m = paging_map_mmio(bar2, GTT_BAR2_WINDOW);
    if (!m) {
        gtt_set_status("GTT: cannot map GMADR BAR2 at %llx", (unsigned long long)bar2);
        return false;
    }
    gtt_chunks[0].base = 0; gtt_chunks[0].bytes = GTT_BAR2_WINDOW; gtt_chunks[0].map = m;
    gtt_bar2_ok = true;
    gtt_set_status("GTT: BAR2 %llx mapped, %llu MiB aperture (%s BAR)",
                   (unsigned long long)bar2, (unsigned long long)(size >> 20), is64 ? "64-bit" : "32-bit");
    return true;
}

bool intelgpu_gtt_probe(const pci_dev_t *p) {
    (void)p;
    gtt_ready = false; gtt_selftest_done = gtt_selftest_ok = false;
    gtt_reserved_count = 0; gtt_owned_objects = gtt_owned_pages = 0;
    gtt_status[0] = 0; gtt_reason[0] = 0;
    if (!p) { gtt_set_status("GTT unavailable: no PCI device"); return false; }
    uint32_t gmch = pci_cfg_read(p->bus, p->dev, p->fn, 0x50);
    uint32_t ggms = (gmch >> GTT_GGMS_SHIFT) & GTT_GGMS_MASK;
    gtt_pte_bytes = ggms ? ((uint64_t)1u << ggms) << 20 : 0;  /* 1<<ggms MiB */
    if (!gtt_pte_bytes || gtt_pte_bytes > INTEL_GTT_BYTES) {
        gtt_set_status("GTT unavailable: PCI GGC/GMCH word %08x reports GGMS=%u (unsupported)", gmch, ggms);
        return false;
    }
    gtt_size = gtt_pte_bytes * 512ull;       /* 8 bytes/PTE, 4 KiB/page */
    if (gtt_size > 0x100000000ull) gtt_size = 0x100000000ull;
    gtt_pte_count = (uint32_t)(gtt_pte_bytes / 8u);

    /* Reserve page 0/WOPCM, the top GuC area and the last page. */
    if (!reserve_range(0, GTT_LOW_RESERVE)) { gtt_set_status("GTT unavailable: %s", gtt_reason); return false; }
    uint64_t guc_top = gtt_size > GTT_GUC_RESERVE_SIZE ? gtt_size - GTT_GUC_RESERVE_SIZE : 0;
    if (!reserve_range(guc_top, gtt_size)) { gtt_set_status("GTT unavailable: %s", gtt_reason); return false; }

    if (!reserve_display_surfaces()) {
        gtt_set_status("GTT unavailable: %s", gtt_reason[0] ? gtt_reason : "too many reserved display ranges");
        return false;
    }
    if (!intelgpu_gtt_map_bar2()) return false;

    gtt_mappable_end = gtt_bar2_size < gtt_size ? gtt_bar2_size : gtt_size;
    if (gtt_mappable_end > (uint64_t)GTT_MAX_CHUNKS * GTT_BAR2_WINDOW)
        gtt_mappable_end = (uint64_t)GTT_MAX_CHUNKS * GTT_BAR2_WINDOW;
    gtt_alloc_cursor = (uint32_t)(gtt_mappable_end >> 12);
    gtt_ready = true;
    gtt_set_status("GTT: %u PTEs / %llu MiB GGTT, %u display ranges reserved, BAR2 %llu MiB",
                   gtt_pte_count, (unsigned long long)(gtt_size >> 20), gtt_reserved_count,
                   (unsigned long long)(gtt_bar2_size >> 20));
    return true;
}

/* Find a zero-PTE run [pages] aligned to align_bytes below hi_va and above
 * lo_va, never overlapping reserved or already-owned ranges. */
static bool gtt_find_run(uint64_t lo_va, uint64_t hi_va, uint32_t pages, uint32_t align_bytes, uint32_t *out_va) {
    if (!pages || align_bytes < 0x1000u || (align_bytes & (align_bytes - 1u))) return false;
    uint64_t bytes = (uint64_t)pages * 0x1000ull;
    if (hi_va > gtt_size) hi_va = gtt_size;
    if (hi_va < lo_va + bytes) return false;
    uint64_t cand = (hi_va - bytes) & ~((uint64_t)align_bytes - 1ull);
    for (;;) {
        if (cand < lo_va) return false;
        if (!range_overlaps(cand, cand + bytes)) {
            bool zero = true;
            uint32_t first = (uint32_t)(cand >> 12);
            for (uint32_t i = 0; i < pages; i++) {
                if (intelgpu_gtt_read_pte(first + i) != 0) { zero = false; break; }
            }
            if (zero) { *out_va = (uint32_t)cand; return true; }
        }
        if (cand < lo_va + align_bytes) return false;
        cand -= align_bytes;
    }
}

static bool gtt_map_object(intelgpu_gtt_obj_t *obj) {
    uint32_t first = obj->ggtt_va >> 12;
    for (uint32_t i = 0; i < obj->pages; i++) {
        if (intelgpu_gtt_read_pte(first + i) != 0) return false;
    }
    uint32_t done = 0;
    for (; done < obj->pages; done++) {
        uint64_t phys = (obj->phys + (uint64_t)done * 0x1000ull) & GTT_PTE_ADDR_MASK;
        uint64_t pte = phys | GTT_PTE_PRESENT;
        gtt_write_pte_raw(first + done, pte);
        if (intelgpu_gtt_read_pte(first + done) != pte) break;
    }
    if (done != obj->pages) {
        for (uint32_t i = 0; i <= done && i < obj->pages; i++) gtt_clear_pte_raw(first + i);
        intelgpu_gtt_flush();
        return false;
    }
    intelgpu_gtt_flush();
    obj->mapped = true;
    gtt_owned_objects++;
    gtt_owned_pages += obj->pages;
    return true;
}

bool intelgpu_gtt_alloc(intelgpu_gtt_obj_t *obj, uint32_t bytes, uint32_t align_bytes) {
    if (!obj) return false;
    memset(obj, 0, sizeof *obj);
    if (!gtt_ready || !bytes) return false;
    uint32_t pages = (uint32_t)(((uint64_t)bytes + 0xFFFull) >> 12);
    uint64_t rounded = (uint64_t)pages << 12;
    if (!pages || rounded > 0x7FFF0000ull) return false;
    uint64_t lo = GTT_LOW_RESERVE;
    uint64_t hi = gtt_mappable_end;
    uint64_t guc_top = gtt_size > GTT_GUC_RESERVE_SIZE ? gtt_size - GTT_GUC_RESERVE_SIZE : 0;
    if (hi > guc_top) hi = guc_top;
    if (align_bytes < 0x1000u) align_bytes = 0x1000u;
    if (!gtt_find_run(lo, hi, pages, align_bytes, &obj->ggtt_va)) return false;
    void *back = kmalloc_aligned_low((size_t)rounded, 0x1000);
    if (!back) return false;
    uint64_t phys = dma_addr(back);
    if (!phys || phys + rounded < phys || phys + rounded > 0x100000000ull ||
        (phys & 0xFFFull)) {
        kfree_aligned(back);
        return false;
    }
    obj->pages = pages; obj->bytes = (uint32_t)rounded; obj->phys = phys; obj->backing = back;
    if (!gtt_map_object(obj)) { kfree_aligned(back); memset(obj, 0, sizeof *obj); return false; }
    return true;
}

void intelgpu_gtt_free(intelgpu_gtt_obj_t *obj) {
    if (!obj) return;
    if (obj->mapped && gtt_ready) {
        uint32_t first = obj->ggtt_va >> 12;
        for (uint32_t i = 0; i < obj->pages; i++) gtt_clear_pte_raw(first + i);
        intelgpu_gtt_flush();
        if (gtt_owned_objects) gtt_owned_objects--;
        if (gtt_owned_pages >= obj->pages) gtt_owned_pages -= obj->pages;
    }
    if (obj->backing) kfree_aligned(obj->backing);
    memset(obj, 0, sizeof *obj);
}

bool intelgpu_gtt_bar2_window(uint32_t ggtt_va, uint32_t bytes, volatile uint8_t **out) {
    if (!gtt_bar2_ok || !out || !bytes) return false;
    if ((ggtt_va & 0xFFFu) || bytes > GTT_BAR2_WINDOW ||
        (uint64_t)ggtt_va + bytes > gtt_mappable_end) return false;
    uint32_t idx = ggtt_va / GTT_BAR2_WINDOW;
    if (idx >= GTT_MAX_CHUNKS) return false;
    if (ggtt_va % GTT_BAR2_WINDOW + bytes > GTT_BAR2_WINDOW) return false;  /* no cross-chunk window */
#ifndef INTELGPU_HOST_TEST
    if (!gtt_chunks[idx].map) {
        uint32_t base = idx * GTT_BAR2_WINDOW;
        uint32_t chunk = GTT_BAR2_WINDOW;
        if ((uint64_t)base + chunk > gtt_bar2_size) chunk = (uint32_t)(gtt_bar2_size - base);
        uintptr_t m = paging_map_mmio(gtt_bar2_phys + base, chunk);
        if (!m) return false;
        gtt_chunks[idx].base = base; gtt_chunks[idx].bytes = chunk; gtt_chunks[idx].map = m;
    }
    *out = (volatile uint8_t *)(gtt_chunks[idx].map + (ggtt_va - gtt_chunks[idx].base));
#else
    (void)idx;
    *out = (volatile uint8_t *)(uintptr_t)ggtt_va;   /* host mock uses GMADR hooks for actual data */
#endif
    return true;
}

bool intelgpu_gtt_bar2_mapped(void) { return gtt_bar2_ok; }
bool intelgpu_gtt_selftest_passed(void) { return gtt_selftest_ok; }
const char *intelgpu_gtt_status(void) { return gtt_status; }

/* Round-trip one scratch page through a fresh low GGTT PTE and GMADR.
 * Always restores the PTE to zero and frees the scratch page. */
bool intelgpu_gtt_selftest(void) {
    gtt_selftest_done = true; gtt_selftest_ok = false; gtt_reason[0] = 0;
    if (!gtt_ready) { gtt_set_status("GTT self-test SKIPPED: %s", gtt_status); return false; }
    if (!gtt_bar2_ok) { gtt_set_status("GTT self-test SKIPPED: GMADR unavailable"); return false; }
    void *scratch = kmalloc_aligned_low(0x1000, 0x1000);
    if (!scratch) { gtt_set_status("GTT self-test FAILED: no scratch page"); return false; }
    uint32_t *w = (uint32_t *)scratch;
    for (uint32_t i = 0; i < 1024; i++) w[i] = 0xA5C30000u ^ (i * 0x9E3779B1u);
    uint64_t phys = dma_addr(scratch);
    if (!phys || (phys & 0xFFFull) || phys + 0x1000ull > 0x100000000ull) {
        kfree_aligned(scratch);
        gtt_set_status("GTT self-test FAILED: scratch page not low/aligned");
        return false;
    }
    uint32_t va = 0;
    uint32_t hi = (uint32_t)(gtt_mappable_end < GTT_BAR2_WINDOW ? gtt_mappable_end : GTT_BAR2_WINDOW);
    bool found = gtt_find_run(GTT_LOW_RESERVE, hi, 1, 0x1000u, &va);
    if (!found) {
        kfree_aligned(scratch);
        gtt_set_status("GTT self-test FAILED: no free low GGTT page (mappable window full)");
        return false;
    }
    uint32_t index = va >> 12;
    bool ok = false;
    uint64_t pte = (phys & GTT_PTE_ADDR_MASK) | GTT_PTE_PRESENT;
    /* Re-check zero immediately before writing (no stale/display PTE). */
    if (intelgpu_gtt_read_pte(index) == 0) {
        gtt_write_pte_raw(index, pte);
        intelgpu_gtt_flush();
        uint64_t readback = intelgpu_gtt_read_pte(index);
        gtt_cpu_flush();
        if (readback != pte) {
            gtt_set_reason("PTE readback %llx != %llx", (unsigned long long)readback, (unsigned long long)pte);
        } else if (gmadr_read(va, 0) != w[0] || gmadr_read(va, 0x0FFCu) != w[1023]) {
            gtt_set_reason("GMADR read mismatch at GGTT %08x", va);
        } else {
            gmadr_write(va, 4, 0x5A5A1234u);
            gmadr_write(va, 0x0FF8u, 0xC3C3ABCDu);
            gtt_cpu_flush();
            if (w[1] != 0x5A5A1234u || w[1022] != 0xC3C3ABCDu) {
                gtt_set_reason("GMADR write not visible in system RAM");
            } else {
                ok = true;
            }
        }
        gtt_clear_pte_raw(index);
        intelgpu_gtt_flush();
        if (intelgpu_gtt_read_pte(index) != 0) {
            ok = false;
            gtt_set_reason("PTE cleanup readback not zero at GGTT %08x", va);
        }
    } else {
        gtt_set_reason("candidate PTE became non-zero before map");
    }
    kfree_aligned(scratch);
    gtt_selftest_ok = ok;
    if (ok) gtt_set_status("GTT self-test PASSED: PTE+GMADR round-trip at GGTT %08x (restored to zero)", va);
    else gtt_set_status("GTT self-test FAILED: %s", gtt_reason[0] ? gtt_reason : "unknown");
    return ok;
}

void intelgpu_gtt_diagnostics(char *out, size_t cap) {
    if (!out || !cap) return;
    snprintf(out, cap, "Intel GTT: %s (selftest=%s, owned objects=%u pages=%u, low reserve=%u MiB)\n",
             gtt_status, gtt_selftest_done ? (gtt_selftest_ok ? "passed" : "failed") : "not run",
             gtt_owned_objects, gtt_owned_pages, (unsigned)(GTT_LOW_RESERVE >> 20));
}
