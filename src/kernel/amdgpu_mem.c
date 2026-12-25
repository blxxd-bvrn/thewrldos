/* AMD GCN1..GCN4 VRAM and GART/GPUVM memory manager.
 *
 * GCN1-4 share the GMC register layout used here (CONFIG_MEMSIZE 0x150A,
 * MC_VM_FB_LOCATION 0x0809, VM_L2_CNTL*, VM_CONTEXT0_*).  The stage is opt-in
 * and fail-closed:
 *   - VRAM size/placement comes from CONFIG_MEMSIZE and MC_VM_FB_LOCATION;
 *     the active scanout range from DCE is reserved and never allocated.
 *   - The VRAM aperture is mapped in 16 MiB chunks through paging_map_mmio();
 *     a CPU write/read self-test saves and restores the scratch page.
 *   - GART (context 0) allocates its 8-byte-PTE table in reserved VRAM,
 *     programs the GMC TLB/L2/context registers with snapshot/rollback on
 *     failure, maps low system pages with valid|system|readable|writable
 *     PTEs and invalidates context 0 after every change.
 * Host-mock tests prove encoding/order/bounds only; physical GPU TLB and
 * coherency behaviour remains unvalidated. */
#include "kernel.h"
#include "amdgpu_internal.h"

#define MM_CONFIG_MEMSIZE                         0x150A
#define MM_MC_VM_FB_LOCATION                      0x0809
#define MM_MC_VM_FB_OFFSET                        0x081A
#define MM_MC_VM_MX_L1_TLB_CNTL                   0x0819
#define MM_VM_L2_CNTL                             0x0500
#define MM_VM_L2_CNTL2                            0x0501
#define MM_VM_L2_CNTL3                            0x0502
#define MM_VM_CONTEXT0_CNTL                       0x0504
#define MM_VM_CONTEXT0_CNTL2                      0x050C
#define MM_VM_CONTEXT0_PAGE_TABLE_BASE_ADDR       0x054F
#define MM_VM_CONTEXT0_PAGE_TABLE_START_ADDR      0x0557
#define MM_VM_CONTEXT0_PAGE_TABLE_END_ADDR        0x055F
#define MM_VM_CONTEXT0_PROTECTION_FAULT_DEFAULT_ADDR 0x0546
#define MM_VM_INVALIDATE_REQUEST                  0x051E
#define MM_HDP_MEM_COHERENCY_FLUSH_CNTL           0x1520

#define VRAM_CHUNK_BYTES       (16u * 1024u * 1024u)
#define VRAM_MAX_CHUNKS        64u
#define VRAM_MAX_BYTES         ((uint64_t)VRAM_MAX_CHUNKS * VRAM_CHUNK_BYTES)
#define VRAM_LOW_RESERVE       (1u * 1024u * 1024u)
#define VRAM_TOP_RESERVE       (16u * 1024u * 1024u)
#define VRAM_SCANOUT_GUARD     (1u * 1024u * 1024u)
#define VRAM_MAX_RANGES        64u
#define VRAM_MAX_OBJS          64u
#define VRAM_MIN_USABLE         (4u * 1024u * 1024u)

#define GART_SIZE_BYTES        (256ull * 1024u * 1024u)
#define GART_PAGE_BYTES        4096ull
#define GART_PAGES             ((uint32_t)(GART_SIZE_BYTES / GART_PAGE_BYTES))
#define GART_PTE_BYTES         ((uint32_t)GART_PAGES * 8u)
#define GART_PTE_VALID         (1ull << 0)
#define GART_PTE_SYSTEM        (1ull << 1)
#define GART_PTE_READABLE      (1ull << 5)
#define GART_PTE_WRITEABLE     (1ull << 6)
#define GART_PTE_FLAGS         (GART_PTE_VALID | GART_PTE_SYSTEM | GART_PTE_READABLE | GART_PTE_WRITEABLE)
#define GART_PTE_ADDR_MASK     0x0000FFFFFFFFF000ull

typedef struct { uint32_t start, end; } vram_range_t;

static bool mem_ready, mem_selftest_ok;
static uint64_t vram_total_bytes, vram_mc_base_addr;
static uint64_t vram_cpu_phys_base, vram_cpu_map_size, vram_usable_bytes;
static uintptr_t vram_chunks[VRAM_MAX_CHUNKS];
static vram_range_t vram_reserved[VRAM_MAX_RANGES];
static uint32_t vram_reserved_count;
static vram_range_t vram_alloc_ranges[VRAM_MAX_RANGES];
static uint32_t vram_alloc_range_count;
static uint32_t vram_live_objects;
static uint64_t vram_scanout_addr, vram_scanout_bytes;
static char mem_status[256] = "VRAM: not probed";

static bool gart_ready, gart_selftest;
static uint64_t gart_start_addr, gart_end_addr;
static amdgpu_vram_obj_t gart_table;
static uint8_t gart_used[GART_PAGES / 8u];
static char gart_status[256] = "GART: not probed";

static void mem_set_status(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(mem_status, sizeof mem_status, fmt, ap);
    va_end(ap);
}
static void gart_set_status(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(gart_status, sizeof gart_status, fmt, ap);
    va_end(ap);
}
static uint32_t mm_rd(uint32_t reg) { return amdgpu_mmio_read(AMDGPU_MM_REG(reg)); }
static void mm_wr(uint32_t reg, uint32_t val) { amdgpu_mmio_write(AMDGPU_MM_REG(reg), val); }

static bool amd_pci_bar_size(const pci_dev_t *p, int bar, uint64_t *out, bool *is64_out) {
    uint8_t off = (uint8_t)(0x10 + bar * 4);
    uint32_t orig_lo = pci_cfg_read(p->bus, p->dev, p->fn, off);
    if ((orig_lo & 1u) || orig_lo == 0xFFFFFFFFu) return false;
    bool is64 = (orig_lo & 6u) == 4u;
    uint32_t orig_hi = is64 ? pci_cfg_read(p->bus, p->dev, p->fn, (uint8_t)(off + 4)) : 0;
    if (is64 && orig_hi == 0xFFFFFFFFu) return false;
    uint32_t cmd = pci_cfg_read(p->bus, p->dev, p->fn, 0x04) & 0xFFFFu;
    pci_cfg_write(p->bus, p->dev, p->fn, 0x04, cmd & ~2u);
    pci_cfg_write(p->bus, p->dev, p->fn, off, 0xFFFFFFFFu);
    if (is64) pci_cfg_write(p->bus, p->dev, p->fn, (uint8_t)(off + 4), 0xFFFFFFFFu);
    uint32_t lo = pci_cfg_read(p->bus, p->dev, p->fn, off) & ~0xFu;
    uint32_t hi = is64 ? pci_cfg_read(p->bus, p->dev, p->fn, (uint8_t)(off + 4)) : 0;
    pci_cfg_write(p->bus, p->dev, p->fn, off, orig_lo);
    if (is64) pci_cfg_write(p->bus, p->dev, p->fn, (uint8_t)(off + 4), orig_hi);
    pci_cfg_write(p->bus, p->dev, p->fn, 0x04, cmd);
    uint64_t mask = is64 ? (((uint64_t)hi << 32) | lo) : (uint64_t)lo;
    if (!mask) return false;
    uint64_t size = is64 ? (~mask + 1ull) : ((uint64_t)(uint32_t)(~lo) + 1ull);
    if (!size || (size & (size - 1u))) return false;
    *out = size;
    if (is64_out) *is64_out = is64;
    return true;
}

static bool vram_overlaps(const vram_range_t *ranges, uint32_t count,
                          uint32_t start, uint32_t end) {
    for (uint32_t i = 0; i < count; i++)
        if (start < ranges[i].end && end > ranges[i].start) return true;
    return false;
}

static bool vram_add_reserved(uint32_t start, uint32_t end) {
    if (end <= start) return true;
    if (end > vram_usable_bytes) end = (uint32_t)vram_usable_bytes;
    start &= ~(AMDGPU_VRAM_PAGE - 1u);
    end = (end + AMDGPU_VRAM_PAGE - 1u) & ~(AMDGPU_VRAM_PAGE - 1u);
    if (end <= start) return true;
    for (uint32_t i = 0; i < vram_reserved_count; i++) {
        if (start <= vram_reserved[i].end && end >= vram_reserved[i].start) {
            if (start < vram_reserved[i].start) vram_reserved[i].start = start;
            if (end > vram_reserved[i].end) vram_reserved[i].end = end;
            return true;
        }
    }
    if (vram_reserved_count >= VRAM_MAX_RANGES) return false;
    vram_reserved[vram_reserved_count].start = start;
    vram_reserved[vram_reserved_count].end = end;
    vram_reserved_count++;
    return true;
}

static bool vram_map_chunk(uint32_t idx) {
    if (idx >= VRAM_MAX_CHUNKS) return false;
    if (vram_chunks[idx]) return true;
    uint64_t base = vram_cpu_phys_base + (uint64_t)idx * VRAM_CHUNK_BYTES;
    uint64_t chunk_limit = vram_cpu_phys_base + vram_cpu_map_size;
    if (base >= chunk_limit) return false;
    uint64_t bytes = VRAM_CHUNK_BYTES;
    if (base + bytes > chunk_limit) bytes = chunk_limit - base;
    if (bytes < AMDGPU_VRAM_PAGE) return false;
    uintptr_t m = paging_map_mmio(base, (uint32_t)bytes);
    if (!m) return false;
    vram_chunks[idx] = m;
    return true;
}

static void *vram_ptr(uint32_t off, uint32_t len) {
    if (!mem_ready || !len || off + len < off || (uint64_t)off + len > vram_usable_bytes)
        return NULL;
    uint32_t idx = off / VRAM_CHUNK_BYTES;
    if (!vram_map_chunk(idx)) return NULL;
    uint32_t chunk_off = off - idx * VRAM_CHUNK_BYTES;
    if ((uint64_t)chunk_off + len > VRAM_CHUNK_BYTES) return NULL;
    return (void *)(vram_chunks[idx] + chunk_off);
}

void amdgpu_vram_flush(void) {
    /* VRAM writes go through an uncached aperture; flush the HDP path and
     * post the write so command processors see ring/IB/PTE updates. */
    __sync_synchronize();
    amdgpu_mmio_write(AMDGPU_MM_REG(MM_HDP_MEM_COHERENCY_FLUSH_CNTL), 1);
    (void)amdgpu_mmio_read(AMDGPU_MM_REG(MM_HDP_MEM_COHERENCY_FLUSH_CNTL));
    __sync_synchronize();
}

bool amdgpu_mem_ready(void) { return mem_ready; }
bool amdgpu_vram_selftest_ok(void) { return mem_selftest_ok; }
uint32_t amdgpu_vram_total_mb(void) { return (uint32_t)(vram_total_bytes >> 20); }
uint32_t amdgpu_vram_usable_mb(void) { return (uint32_t)(vram_usable_bytes >> 20); }
uint64_t amdgpu_vram_mc_base(void) { return vram_mc_base_addr; }
const char *amdgpu_mem_status(void) { return mem_status; }

static bool vram_find_run(uint32_t bytes, uint32_t align, uint32_t *out_off) {
    if (align < AMDGPU_VRAM_PAGE) align = AMDGPU_VRAM_PAGE;
    if (align & (align - 1u)) return false;
    if (!bytes || (uint64_t)bytes > VRAM_CHUNK_BYTES) return false;
    uint32_t chunks = (uint32_t)((vram_usable_bytes + VRAM_CHUNK_BYTES - 1u) / VRAM_CHUNK_BYTES);
    for (uint32_t c = 0; c < chunks; c++) {
        uint64_t cstart = (uint64_t)c * VRAM_CHUNK_BYTES;
        uint64_t cend = cstart + VRAM_CHUNK_BYTES;
        if (cend > vram_usable_bytes) cend = vram_usable_bytes;
        uint64_t cand = (cstart + align - 1u) & ~((uint64_t)align - 1u);
        while (cand + bytes <= cend) {
            bool hit = false;
            for (uint32_t i = 0; i < vram_reserved_count; i++)
                if (cand < vram_reserved[i].end && cand + bytes > vram_reserved[i].start) hit = true;
            for (uint32_t i = 0; i < vram_alloc_range_count; i++)
                if (cand < vram_alloc_ranges[i].end && cand + bytes > vram_alloc_ranges[i].start) hit = true;
            if (!hit) {
                *out_off = (uint32_t)cand;
                return true;
            }
            /* Jump past the overlapping range that extends furthest. */
            uint64_t next = cand + align;
            for (uint32_t i = 0; i < vram_reserved_count; i++)
                if (cand < vram_reserved[i].end && cand + bytes > vram_reserved[i].start &&
                    vram_reserved[i].end > next) next = vram_reserved[i].end;
            for (uint32_t i = 0; i < vram_alloc_range_count; i++)
                if (cand < vram_alloc_ranges[i].end && cand + bytes > vram_alloc_ranges[i].start &&
                    vram_alloc_ranges[i].end > next) next = vram_alloc_ranges[i].end;
            cand = (next + align - 1u) & ~((uint64_t)align - 1u);
        }
    }
    return false;
}

bool amdgpu_vram_alloc(amdgpu_vram_obj_t *obj, uint32_t bytes, uint32_t align) {
    if (!obj) return false;
    memset(obj, 0, sizeof *obj);
    if (!mem_ready || !bytes) return false;
    if (align && (align & (align - 1u))) return false;
    uint64_t rounded64 = ((uint64_t)bytes + AMDGPU_VRAM_PAGE - 1u) & ~(uint64_t)(AMDGPU_VRAM_PAGE - 1u);
    if (!rounded64 || rounded64 > VRAM_CHUNK_BYTES) return false;
    uint32_t rounded = (uint32_t)rounded64;
    uint32_t off = 0;
    if (!vram_find_run(rounded, align, &off)) return false;
    if (vram_alloc_range_count >= VRAM_MAX_RANGES) return false;
    void *backing = vram_ptr(off, rounded);
    if (!backing) return false;
    vram_alloc_ranges[vram_alloc_range_count].start = off;
    vram_alloc_ranges[vram_alloc_range_count].end = off + rounded;
    vram_alloc_range_count++;
    obj->offset = off;
    obj->bytes = rounded;
    obj->mc_addr = vram_mc_base_addr + off;
    obj->backing = backing;
    obj->live = true;
    vram_live_objects++;
    return true;
}

void amdgpu_vram_free(amdgpu_vram_obj_t *obj) {
    if (!obj) return;
    if (obj->live) {
        for (uint32_t i = 0; i < vram_alloc_range_count; i++) {
            if (vram_alloc_ranges[i].start == obj->offset &&
                vram_alloc_ranges[i].end == obj->offset + obj->bytes) {
                for (uint32_t j = i + 1; j < vram_alloc_range_count; j++)
                    vram_alloc_ranges[j - 1] = vram_alloc_ranges[j];
                vram_alloc_range_count--;
                break;
            }
        }
        if (vram_live_objects) vram_live_objects--;
    }
    memset(obj, 0, sizeof *obj);
}

bool amdgpu_vram_write(const amdgpu_vram_obj_t *obj, uint32_t off,
                       const void *src, uint32_t bytes) {
    if (!obj || !obj->live || !src) return false;
    if (!bytes) return true;
    if (off + bytes < off || (uint64_t)off + bytes > obj->bytes) return false;
    if (!obj->backing) return false;
    memcpy((uint8_t *)obj->backing + off, src, bytes);
    return true;
}

bool amdgpu_vram_read(const amdgpu_vram_obj_t *obj, uint32_t off,
                      void *dst, uint32_t bytes) {
    if (!obj || !obj->live || !dst) return false;
    if (!bytes) return true;
    if (off + bytes < off || (uint64_t)off + bytes > obj->bytes) return false;
    if (!obj->backing) return false;
    memcpy(dst, (const uint8_t *)obj->backing + off, bytes);
    return true;
}

bool amdgpu_mem_probe(void) {
    mem_ready = false;
    mem_selftest_ok = false;
    vram_total_bytes = 0; vram_mc_base_addr = 0;
    vram_cpu_phys_base = vram_cpu_map_size = vram_usable_bytes = 0;
    memset(vram_chunks, 0, sizeof vram_chunks);
    vram_reserved_count = vram_alloc_range_count = 0;
    vram_live_objects = 0;
    vram_scanout_addr = vram_scanout_bytes = 0;

    if (!amdgpu_available()) { mem_set_status("VRAM unavailable: GPU not probed"); return false; }
    const pci_dev_t *pci = amdgpu_pci();
    if (!pci) { mem_set_status("VRAM unavailable: no PCI device"); return false; }
    int gen = amdgpu_generation();
    if (gen < 1 || gen > 4) { mem_set_status("VRAM unavailable: unsupported GCN generation %d", gen); return false; }

    uint32_t memsize = mm_rd(MM_CONFIG_MEMSIZE);
    if (memsize == 0xFFFFFFFFu || memsize == 0) {
        mem_set_status("VRAM unavailable: CONFIG_MEMSIZE unreadable/zero (%08x)", memsize);
        return false;
    }
    if (memsize & 0xFFFF0000u) {
        if (!(memsize & 0xFFFFu)) {
            mem_set_status("VRAM unavailable: implausible CONFIG_MEMSIZE %08x", memsize);
            return false;
        }
        memsize &= 0xFFFFu;
    }
    if (memsize > 65536u) {
        mem_set_status("VRAM unavailable: CONFIG_MEMSIZE %u MiB out of range", memsize);
        return false;
    }
    vram_total_bytes = (uint64_t)memsize * 1024ull * 1024ull;

    uint32_t fbloc = mm_rd(MM_MC_VM_FB_LOCATION);
    if (fbloc == 0xFFFFFFFFu) {
        mem_set_status("VRAM unavailable: MC_VM_FB_LOCATION unreadable");
        return false;
    }
    vram_mc_base_addr = (uint64_t)(fbloc & 0xFFFFu) << 24;

    bool is_io = true;
    uint64_t bar0 = pci_bar64(pci, 0, &is_io);
    if (is_io || !bar0) {
        mem_set_status("VRAM unavailable: BAR0 is missing or not a memory BAR");
        return false;
    }
    uint64_t bar_size = 0; bool bar_is64 = false;
    if (!amd_pci_bar_size(pci, 0, &bar_size, &bar_is64) || bar_size < AMDGPU_VRAM_PAGE) {
        mem_set_status("VRAM unavailable: BAR0 aperture size could not be determined");
        return false;
    }
    vram_cpu_phys_base = bar0;
    vram_cpu_map_size = bar_size;
    if (vram_total_bytes > bar_size) {
        uint32_t fb_off_reg = mm_rd(MM_MC_VM_FB_OFFSET);
        uint64_t fb_off = fb_off_reg == 0xFFFFFFFFu ? 0 :
                          ((uint64_t)(fb_off_reg & 0xFFFFu) << 22);
        if (fb_off) {
            vram_cpu_phys_base = fb_off;
            vram_cpu_map_size = vram_total_bytes;
        }
    }
    uint64_t usable = vram_total_bytes;
    if (usable > vram_cpu_map_size) usable = vram_cpu_map_size;
    if (usable > VRAM_MAX_BYTES) usable = VRAM_MAX_BYTES;
    vram_usable_bytes = usable & ~(uint64_t)(AMDGPU_VRAM_PAGE - 1u);
    if (vram_usable_bytes < VRAM_MIN_USABLE) {
        mem_set_status("VRAM unavailable: only %u MiB usable/mapped (need %u)",
                       (unsigned)(vram_usable_bytes >> 20), VRAM_MIN_USABLE >> 20);
        return false;
    }
    if (!vram_add_reserved(0, VRAM_LOW_RESERVE)) {
        mem_set_status("VRAM unavailable: low reservation overlap table full");
        return false;
    }
    if (vram_usable_bytes > VRAM_TOP_RESERVE + VRAM_LOW_RESERVE) {
        uint32_t top = (uint32_t)(vram_usable_bytes - VRAM_TOP_RESERVE);
        if (!vram_add_reserved(top, (uint32_t)vram_usable_bytes)) {
            mem_set_status("VRAM unavailable: top reservation failed");
            return false;
        }
    }

    /* Reserve the active firmware scanout range; fail closed if it cannot be
     * determined because allocating over it could corrupt the display. */
    uint64_t surf = 0; uint32_t pitch = 0, width = 0, height = 0;
    if (!amdgpu_dce_scanout_info(&surf, &pitch, &width, &height) || !pitch || !width || !height) {
        mem_set_status("VRAM unavailable: active scanout geometry unreadable; refusing to allocate");
        return false;
    }
    if (surf < vram_mc_base_addr || surf >= vram_mc_base_addr + vram_total_bytes) {
        mem_set_status("VRAM unavailable: scanout address %llx outside VRAM range %llx+%lluM",
                       (unsigned long long)surf, (unsigned long long)vram_mc_base_addr,
                       (unsigned long long)(vram_total_bytes >> 20));
        return false;
    }
    uint64_t scan_off = surf - vram_mc_base_addr;
    uint64_t scan_bytes = (uint64_t)pitch * 4ull * height;
    uint64_t min_bytes = (uint64_t)width * 4ull * height;
    if (scan_bytes < min_bytes) scan_bytes = min_bytes;
    scan_bytes += VRAM_SCANOUT_GUARD;
    if (scan_off >= vram_usable_bytes) {
        mem_set_status("VRAM unavailable: scanout offset %llx outside usable window %lluM",
                       (unsigned long long)scan_off, (unsigned long long)(vram_usable_bytes >> 20));
        return false;
    }
    uint32_t scan_end = (uint32_t)((scan_off + scan_bytes > vram_usable_bytes)
                                   ? vram_usable_bytes : scan_off + scan_bytes);
    if (!vram_add_reserved((uint32_t)scan_off, scan_end)) {
        mem_set_status("VRAM unavailable: scanout reservation failed");
        return false;
    }
    vram_scanout_addr = surf;
    vram_scanout_bytes = scan_bytes;
    mem_ready = true;

    /* CPU aperture round-trip self-test, restoring the original page. */
    amdgpu_vram_obj_t scratch;
    if (!amdgpu_vram_alloc(&scratch, AMDGPU_VRAM_PAGE, AMDGPU_VRAM_PAGE)) {
        mem_ready = false;
        mem_set_status("VRAM unavailable: no free scratch page for self-test");
        return false;
    }
    uint8_t *saved = (uint8_t *)kmalloc(AMDGPU_VRAM_PAGE);
    if (!saved) {
        amdgpu_vram_free(&scratch);
        mem_ready = false;
        mem_set_status("VRAM unavailable: no host memory for self-test backup");
        return false;
    }
    memcpy(saved, scratch.backing, AMDGPU_VRAM_PAGE);
    uint8_t *page = (uint8_t *)scratch.backing;
    for (uint32_t i = 0; i < AMDGPU_VRAM_PAGE; i++) page[i] = (uint8_t)(i * 37u + 0x5Au);
    bool ok = true;
    for (uint32_t i = 0; i < AMDGPU_VRAM_PAGE; i++)
        if (page[i] != (uint8_t)(i * 37u + 0x5Au)) { ok = false; break; }
    memcpy(page, saved, AMDGPU_VRAM_PAGE);
    for (uint32_t i = 0; i < AMDGPU_VRAM_PAGE && ok; i += 64u)
        if (page[i] != saved[i]) ok = false;
    kfree(saved);
    amdgpu_vram_free(&scratch);
    if (!ok) {
        mem_ready = false;
        mem_set_status("VRAM unavailable: CPU aperture write/read self-test failed");
        return false;
    }
    mem_selftest_ok = true;
    mem_set_status("VRAM: %u MiB total, %u MiB usable, MC base %llx, %u reserved ranges, scanout %llx+%lluK; CPU aperture self-test passed",
                   (unsigned)(vram_total_bytes >> 20), (unsigned)(vram_usable_bytes >> 20),
                   (unsigned long long)vram_mc_base_addr, vram_reserved_count,
                   (unsigned long long)vram_scanout_addr,
                   (unsigned long long)(vram_scanout_bytes >> 10));
    return true;
}

void amdgpu_mem_diagnostics(char *out, size_t cap) {
    if (!out || !cap) return;
    snprintf(out, cap,
             "AMD VRAM: %s\n"
             "AMD VRAM state: total=%uM usable=%uM mc=%llx scanout=%llx+%lluK live_objs=%u reserved=%u allocs=%u selftest=%d\n",
             mem_status, amdgpu_vram_total_mb(), amdgpu_vram_usable_mb(),
             (unsigned long long)vram_mc_base_addr,
             (unsigned long long)vram_scanout_addr,
             (unsigned long long)(vram_scanout_bytes >> 10),
             vram_live_objects, vram_reserved_count, vram_alloc_range_count,
             mem_selftest_ok ? 1 : 0);
}

/* ---------------- GART / GPUVM context 0 ---------------- */

static bool gart_bit(const uint32_t page) {
    return (gart_used[page >> 3] & (1u << (page & 7u))) != 0;
}
static void gart_set_bit(uint32_t page, bool used) {
    if (used) gart_used[page >> 3] |= (uint8_t)(1u << (page & 7u));
    else gart_used[page >> 3] &= (uint8_t)~(1u << (page & 7u));
}
static bool gart_range_free(uint32_t first, uint32_t pages) {
    if (first >= GART_PAGES || pages > GART_PAGES - first) return false;
    for (uint32_t i = 0; i < pages; i++) if (gart_bit(first + i)) return false;
    return true;
}
static uint64_t *gart_pte_ptr(uint32_t index) {
    if (!gart_table.live || !gart_table.backing || index >= GART_PAGES) return NULL;
    return &((uint64_t *)gart_table.backing)[index];
}

bool amdgpu_gart_ready(void) { return gart_ready; }
bool amdgpu_gart_selftest_ok(void) { return gart_selftest; }
uint64_t amdgpu_gart_start(void) { return gart_start_addr; }
uint64_t amdgpu_gart_end(void) { return gart_end_addr; }
uint64_t amdgpu_gart_table_mc(void) { return gart_table.mc_addr; }
const char *amdgpu_gart_status(void) { return gart_status; }

static void gart_snapshot_regs(uint32_t regs[][2], uint32_t *count) {
    static const uint32_t touched[] = {
        MM_MC_VM_MX_L1_TLB_CNTL, MM_VM_L2_CNTL, MM_VM_L2_CNTL2,
        MM_VM_L2_CNTL3, MM_VM_CONTEXT0_CNTL, MM_VM_CONTEXT0_CNTL2,
        MM_VM_CONTEXT0_PAGE_TABLE_START_ADDR, MM_VM_CONTEXT0_PAGE_TABLE_END_ADDR,
        MM_VM_CONTEXT0_PAGE_TABLE_BASE_ADDR,
        MM_VM_CONTEXT0_PROTECTION_FAULT_DEFAULT_ADDR
    };
    *count = 0;
    for (size_t i = 0; i < ARRAY_LEN(touched); i++) {
        regs[*count][0] = touched[i];
        regs[*count][1] = mm_rd(touched[i]);
        (*count)++;
    }
}
static void gart_restore_regs(uint32_t regs[][2], uint32_t count) {
    for (uint32_t i = count; i > 0; i--) mm_wr(regs[i - 1][0], regs[i - 1][1]);
}

static void gart_flush_tlb(void) {
    amdgpu_vram_flush();
    mm_wr(MM_VM_INVALIDATE_REQUEST, 1u);
    (void)mm_rd(MM_VM_INVALIDATE_REQUEST);
    __sync_synchronize();
}

bool amdgpu_gart_probe(void) {
    gart_ready = false;
    gart_selftest = false;
    memset(gart_used, 0, sizeof gart_used);
    memset(&gart_table, 0, sizeof gart_table);
    if (!mem_ready) { gart_set_status("GART unavailable: VRAM stage not ready"); return false; }
    if (!vram_total_bytes || vram_total_bytes > (1ull << 44)) {
        gart_set_status("GART unavailable: VRAM geometry out of range");
        return false;
    }
    uint64_t start = 0x80000000ull;
    uint64_t vend = vram_mc_base_addr + vram_total_bytes;
    if (start < vend && start + GART_SIZE_BYTES > vram_mc_base_addr) start = 0x100000000ull;
    if (start < vend && start + GART_SIZE_BYTES > vram_mc_base_addr) {
        gart_set_status("GART unavailable: no 256 MiB MC window outside VRAM (%llx..%llx)",
                        (unsigned long long)vram_mc_base_addr, (unsigned long long)vend);
        return false;
    }
    gart_start_addr = start;
    gart_end_addr = start + GART_SIZE_BYTES - 1u;

    if (!amdgpu_vram_alloc(&gart_table, GART_PTE_BYTES, AMDGPU_VRAM_PAGE)) {
        gart_set_status("GART unavailable: cannot allocate %u KiB page-table VRAM", GART_PTE_BYTES >> 10);
        return false;
    }
    memset(gart_table.backing, 0, gart_table.bytes);

    uint32_t saved[16][2], saved_count = 0;
    gart_snapshot_regs(saved, &saved_count);
    bool readable = true;
    for (uint32_t i = 0; i < saved_count; i++)
        if (saved[i][1] == 0xFFFFFFFFu) readable = false;
    if (!readable) {
        /* Nothing has been written yet; never write an all-ones readback back. */
        amdgpu_vram_free(&gart_table);
        gart_set_status("GART unavailable: GMC registers unreadable (all ones)");
        return false;
    }

    uint32_t tlb = 0x55Bu; /* L1 TLB + fragment + SYSTEM_ACCESS_MODE=3 + advanced */
    mm_wr(MM_MC_VM_MX_L1_TLB_CNTL, tlb);
    uint32_t l2 = saved[1][1];
    l2 &= ~(0x38000u | 0x180000u);
    l2 |= 0x1u | 0x2u | 0x200u | 0x400u | (7u << 15) | (1u << 19);
    if (amdgpu_generation() >= 2) l2 |= 0x800u; /* default page to system */
    mm_wr(MM_VM_L2_CNTL, l2);
    mm_wr(MM_VM_L2_CNTL2, 3u); /* invalidate all L1 + L2 */
    uint32_t l3 = saved[3][1] | (1u << 20); /* bigK associativity */
    mm_wr(MM_VM_L2_CNTL3, l3);
    mm_wr(MM_VM_CONTEXT0_PAGE_TABLE_START_ADDR, (uint32_t)(gart_start_addr >> 12));
    mm_wr(MM_VM_CONTEXT0_PAGE_TABLE_END_ADDR, (uint32_t)(gart_end_addr >> 12));
    mm_wr(MM_VM_CONTEXT0_PAGE_TABLE_BASE_ADDR, (uint32_t)(gart_table.mc_addr >> 12));
    mm_wr(MM_VM_CONTEXT0_PROTECTION_FAULT_DEFAULT_ADDR, 0);
    mm_wr(MM_VM_CONTEXT0_CNTL2, 0);
    mm_wr(MM_VM_CONTEXT0_CNTL, 1u | (1u << 4)); /* enable + range fault default */
    gart_flush_tlb();

    gart_ready = true;
    amdgpu_gart_obj_t test;
    if (!amdgpu_gart_alloc(&test, AMDGPU_VRAM_PAGE, AMDGPU_VRAM_PAGE)) {
        gart_ready = false;
        gart_restore_regs(saved, saved_count);
        amdgpu_vram_free(&gart_table);
        gart_set_status("GART unavailable: PTE self-test allocation failed");
        return false;
    }
    uint64_t expect = (test.phys & GART_PTE_ADDR_MASK) | GART_PTE_FLAGS;
    uint32_t pte_index = (uint32_t)((test.va - gart_start_addr) >> 12);
    uint64_t *pte = gart_pte_ptr(pte_index);
    bool ok = pte && *pte == expect;
    uint64_t va = test.va;
    amdgpu_gart_free(&test);
    if (!ok || *gart_pte_ptr(pte_index) != 0) {
        gart_ready = false;
        gart_restore_regs(saved, saved_count);
        amdgpu_vram_free(&gart_table);
        gart_set_status("GART unavailable: PTE self-test readback mismatch");
        return false;
    }
    gart_selftest = true;
    gart_set_status("GART: 256 MiB context0 VA %llx..%llx, PTE table at %llx (%u KiB), self-test VA %llx; programmed, physical TLB validation pending",
                    (unsigned long long)gart_start_addr, (unsigned long long)gart_end_addr,
                    (unsigned long long)gart_table.mc_addr, GART_PTE_BYTES >> 10,
                    (unsigned long long)va);
    return true;
}

bool amdgpu_gart_alloc(amdgpu_gart_obj_t *obj, uint32_t bytes, uint32_t align) {
    if (!obj) return false;
    memset(obj, 0, sizeof *obj);
    if (!gart_ready || !bytes) return false;
    uint32_t pages = (uint32_t)(((uint64_t)bytes + GART_PAGE_BYTES - 1u) / GART_PAGE_BYTES);
    if (!pages || pages > GART_PAGES) return false;
    if (align && (align & (align - 1u))) return false;
    if (align < GART_PAGE_BYTES) align = (uint32_t)GART_PAGE_BYTES;
    uint32_t align_pages = align / (uint32_t)GART_PAGE_BYTES;
    if (!align_pages) align_pages = 1u;
    uint32_t first = 0;
    bool found = false;
    for (uint32_t p = 0; p + pages <= GART_PAGES; p += align_pages) {
        if (gart_range_free(p, pages)) { first = p; found = true; break; }
    }
    if (!found) return false;
    uint64_t rounded64 = (uint64_t)pages * GART_PAGE_BYTES;
    if (rounded64 > 0x7FFF0000ull) return false;
    uint32_t rounded = (uint32_t)rounded64;
    void *back = kmalloc_aligned_low(rounded, align);
    if (!back) return false;
    uint64_t phys = dma_addr(back);
    if (!phys || (phys & (GART_PAGE_BYTES - 1u)) || phys + rounded < phys ||
        phys + rounded > (1ull << 40)) {
        kfree_aligned(back);
        return false;
    }
    for (uint32_t i = 0; i < pages; i++) {
        uint64_t *pte = gart_pte_ptr(first + i);
        if (!pte) { kfree_aligned(back); return false; }
        *pte = ((phys + (uint64_t)i * GART_PAGE_BYTES) & GART_PTE_ADDR_MASK) | GART_PTE_FLAGS;
    }
    gart_flush_tlb();
    for (uint32_t i = 0; i < pages; i++) {
        uint64_t expect = ((phys + (uint64_t)i * GART_PAGE_BYTES) & GART_PTE_ADDR_MASK) | GART_PTE_FLAGS;
        if (*gart_pte_ptr(first + i) != expect) {
            for (uint32_t k = 0; k < pages; k++) *gart_pte_ptr(first + k) = 0;
            gart_flush_tlb();
            kfree_aligned(back);
            return false;
        }
    }
    for (uint32_t i = 0; i < pages; i++) gart_set_bit(first + i, true);
    obj->va = gart_start_addr + (uint64_t)first * GART_PAGE_BYTES;
    obj->phys = phys;
    obj->pages = pages;
    obj->bytes = rounded;
    obj->backing = back;
    obj->live = true;
    return true;
}

void amdgpu_gart_free(amdgpu_gart_obj_t *obj) {
    if (!obj) return;
    if (obj->live && gart_ready && obj->va >= gart_start_addr && obj->va <= gart_end_addr) {
        uint32_t first = (uint32_t)((obj->va - gart_start_addr) >> 12);
        for (uint32_t i = 0; i < obj->pages && first + i < GART_PAGES; i++) {
            uint64_t *pte = gart_pte_ptr(first + i);
            if (pte) *pte = 0;
            gart_set_bit(first + i, false);
        }
        gart_flush_tlb();
    }
    if (obj->backing) kfree_aligned(obj->backing);
    memset(obj, 0, sizeof *obj);
}

void amdgpu_gart_diagnostics(char *out, size_t cap) {
    if (!out || !cap) return;
    snprintf(out, cap,
             "AMD GART: %s\n"
             "AMD GART state: ready=%d selftest=%d va_start=%llx va_end=%llx table_mc=%llx pages=%u\n",
             gart_status, gart_ready ? 1 : 0, gart_selftest ? 1 : 0,
             (unsigned long long)gart_start_addr, (unsigned long long)gart_end_addr,
             (unsigned long long)gart_table.mc_addr, GART_PAGES);
}
