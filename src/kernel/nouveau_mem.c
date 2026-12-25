/* NVIDIA Pascal (GP10x) VRAM manager and minimal GP100 VMM page-table builder.
 *
 * This is the opt-in memory/MMU foundation for the pre-GSP NVIDIA path.  It
 * deliberately targets Pascal GP10x only and fails closed on other generations
 * or on mixed-memory/harvested configurations whose physical VRAM layout is
 * not linear.
 *
 * CPU access to VRAM uses the BAR0 instance-memory window (register 0x1700 and
 * aperture 0x700000..0x7fffff), matching Nouveau's nv50_instobj fallback.  No
 * assumption is made that BAR1 is already identity-mapped by firmware.
 *
 * The VMM builder writes a 49-bit GP100 2 MiB-page page tree (the same PDE/PTE
 * layouts used by Nouveau's gp100_vmm code) into VRAM and programs BAR1's
 * context object.  Host tests verify entry contents, bounds and rollback;
 * physical hardware validation remains outstanding. */
#include "kernel.h"
#include "nouveau_internal.h"

#define NV_PFB_FBP_COUNT          0x0022438u
#define NV_PFB_FBP_DISABLED       0x0021d38u
#define NV_PFB_LTC_COUNT          0x0022450u
#define NV_PFB_FBPA_COUNT         0x0022458u
#define NV_PFB_FBPA_DISABLED      0x0021c14u
#define NV_PFB_LTC_OFFSET_MASK    0x0021d70u
#define NV_PFB_FBPA_SIZE_BASE     0x090020cu
#define NV_PFB_FBPA_STRIDE        0x0004000u

#define VRAM_HEAD_RESERVE         (64ull * 1024u * 1024u)
#define VRAM_TAIL_RESERVE         (16ull * 1024u * 1024u)
#define VRAM_MIN_BYTES            (128ull * 1024u * 1024u)
#define VRAM_MAX_BYTES            (16ull * 1024u * 1024u * 1024u)
#define VRAM_MAX_RANGES           128u

#define NV_VM_LIMIT_BITS          49u
#define NV_VM_LIMIT_49            (1ull << NV_VM_LIMIT_BITS)
#define NV_VM_LEAF_BYTES          0x20000000ull   /* one 2 MiB leaf table: 512 MiB */
#define NV_VM_PAGE_SHIFT          21u
#define NV_VM_MAX_LEAF_TABLES     32u

typedef struct { uint64_t start, end; } nv_vram_range_t;

static bool mem_ready, mem_selftest_ok;
static uint64_t vram_total_bytes, vram_usable_bytes, vram_alloc_start, vram_alloc_end;
static nv_vram_range_t vram_ranges[VRAM_MAX_RANGES];
static uint32_t vram_range_count;
static uint32_t vram_live_objects;
static uint64_t window_cached_base;
static bool window_valid;
static char mem_status[256] = "NVIDIA VRAM: not probed";

static bool vm_ready;
static nouveau_vram_obj_t vm_tables_obj, bar1_inst_obj;
static uint64_t vm_root_addr;
static uint32_t vm_leaf_tables;
static char vm_status[256] = "NVIDIA VMM: not probed";

static void set_mem_status(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(mem_status, sizeof mem_status, fmt, ap);
    va_end(ap);
}
static void set_vm_status(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(vm_status, sizeof vm_status, fmt, ap);
    va_end(ap);
}
static bool mem_fail(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(mem_status, sizeof mem_status, fmt, ap);
    va_end(ap);
    return false;
}
static bool vm_fail(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(vm_status, sizeof vm_status, fmt, ap);
    va_end(ap);
    return false;
}

static uint32_t nv_rd(uint32_t off) { return nouveau_mmio_read(off); }
static void nv_wr(uint32_t off, uint32_t v) { nouveau_mmio_write(off, v); }

static bool wait_clear(uint32_t reg, uint32_t mask, uint32_t timeout_ms) {
    uint32_t start = timer_ticks();
    for (uint32_t i = 0; i < 200000u; i++) {
        if ((nv_rd(reg) & mask) == 0) return true;
        if ((uint32_t)(timer_ticks() - start) >= timeout_ms) break;
    }
    return false;
}

static uint32_t popcount32(uint32_t v) {
    uint32_t n = 0;
    while (v) { n += v & 1u; v >>= 1; }
    return n;
}

/* ---------------- BAR0 instance-memory (VRAM) window ---------------- */
static void window_select(uint64_t addr) {
    uint64_t base = addr & 0xFFFFFF00000ull;
    if (window_valid && window_cached_base == base) return;
    nv_wr(NOUVEAU_VRAM_WINDOW_REG, (uint32_t)(base >> 16));
    window_cached_base = base;
    window_valid = true;
}
static bool window_read32(uint64_t addr, uint32_t *out) {
    if (!out || addr >= vram_total_bytes || (addr & 3u)) return false;
    window_select(addr);
    *out = nv_rd(NOUVEAU_VRAM_WINDOW_BASE + (uint32_t)(addr & (NOUVEAU_VRAM_WINDOW_SIZE - 1u)));
    return true;
}
static bool window_write32(uint64_t addr, uint32_t val) {
    if (addr >= vram_total_bytes || (addr & 3u)) return false;
    window_select(addr);
    nv_wr(NOUVEAU_VRAM_WINDOW_BASE + (uint32_t)(addr & (NOUVEAU_VRAM_WINDOW_SIZE - 1u)), val);
    return true;
}

void nouveau_vram_flush(void) {
    __sync_synchronize();
    if (!nouveau_bar0_mapped()) return;
    /* g84_bar_flush: post write and wait for the flush busy bit to clear. */
    nv_wr(NOUVEAU_PBAR_FLUSH_REG, 1u);
    (void)wait_clear(NOUVEAU_PBAR_FLUSH_REG, 2u, 2000u);
    __sync_synchronize();
}

static bool vram_range_remove(uint64_t start, uint64_t end) {
    for (uint32_t i = 0; i < vram_range_count; i++) {
        if (vram_ranges[i].start == start && vram_ranges[i].end == end) {
            vram_ranges[i] = vram_ranges[vram_range_count - 1u];
            vram_range_count--;
            return true;
        }
    }
    return false;
}
static bool vram_range_overlaps(uint64_t start, uint64_t end) {
    for (uint32_t i = 0; i < vram_range_count; i++)
        if (start < vram_ranges[i].end && end > vram_ranges[i].start) return true;
    return false;
}

bool nouveau_mem_ready(void) { return mem_ready; }
uint32_t nouveau_vram_total_mb(void) { return (uint32_t)(vram_total_bytes >> 20); }
uint32_t nouveau_vram_usable_mb(void) { return (uint32_t)(vram_usable_bytes >> 20); }
const char *nouveau_mem_status(void) { return mem_status; }

void nouveau_mem_reset(void) {
    mem_ready = false; mem_selftest_ok = false;
    vram_total_bytes = vram_usable_bytes = 0;
    vram_alloc_start = vram_alloc_end = 0;
    vram_range_count = 0; vram_live_objects = 0;
    window_cached_base = 0; window_valid = false;
    snprintf(mem_status, sizeof mem_status, "NVIDIA VRAM: not probed");
}

bool nouveau_vram_alloc(nouveau_vram_obj_t *obj, uint32_t bytes, uint32_t align) {
    if (!obj) return false;
    memset(obj, 0, sizeof *obj);
    if (!mem_ready || !bytes) return false;
    if (align < NOUVEAU_VRAM_PAGE) align = NOUVEAU_VRAM_PAGE;
    if (align & (align - 1u)) return false;
    if (vram_range_count >= VRAM_MAX_RANGES) return false;
    uint64_t padded = ((uint64_t)bytes + NOUVEAU_VRAM_PAGE - 1u) & ~(uint64_t)(NOUVEAU_VRAM_PAGE - 1u);
    if (padded == 0 || padded > vram_alloc_end - vram_alloc_start) return false;
    uint32_t need = (uint32_t)padded;
    uint64_t cand = ((uint64_t)vram_alloc_start + align - 1u) & ~((uint64_t)align - 1u);
    while (cand + need <= vram_alloc_end) {
        uint64_t end = cand + need;
        if (!vram_range_overlaps(cand, end)) {
            obj->offset = cand;
            obj->bytes = need;
            obj->vram_addr = cand;
            obj->live = true;
            vram_ranges[vram_range_count].start = cand;
            vram_ranges[vram_range_count].end = end;
            vram_range_count++;
            vram_live_objects++;
            return true;
        }
        /* Jump past the furthest overlapping range. */
        uint64_t next = cand + align;
        for (uint32_t i = 0; i < vram_range_count; i++) {
            if (cand < vram_ranges[i].end && end > vram_ranges[i].start &&
                vram_ranges[i].end > next) next = vram_ranges[i].end;
        }
        cand = (next + align - 1u) & ~((uint64_t)align - 1u);
    }
    return false;
}

void nouveau_vram_free(nouveau_vram_obj_t *obj) {
    if (!obj || !obj->live) return;
    if (vram_range_remove(obj->offset, obj->offset + obj->bytes) && vram_live_objects)
        vram_live_objects--;
    obj->live = false;
}

bool nouveau_vram_write(const nouveau_vram_obj_t *obj, uint32_t off,
                        const void *src, uint32_t bytes) {
    if (!mem_ready || !obj || !obj->live || !src || !bytes) return false;
    if ((off & 3u) || (bytes & 3u) || off > obj->bytes || bytes > obj->bytes - off) return false;
    const uint8_t *s = (const uint8_t *)src;
    uint64_t addr = obj->offset + off;
    uint32_t left = bytes;
    while (left) {
        uint32_t word = (uint32_t)s[0] | ((uint32_t)s[1] << 8) |
                        ((uint32_t)s[2] << 16) | ((uint32_t)s[3] << 24);
        if (!window_write32(addr, word)) return false;
        s += 4; addr += 4; left -= 4;
    }
    return true;
}

bool nouveau_vram_read(const nouveau_vram_obj_t *obj, uint32_t off,
                       void *dst, uint32_t bytes) {
    if (!mem_ready || !obj || !obj->live || !dst || !bytes) return false;
    if ((off & 3u) || (bytes & 3u) || off > obj->bytes || bytes > obj->bytes - off) return false;
    uint8_t *d = (uint8_t *)dst;
    uint64_t addr = obj->offset + off;
    uint32_t left = bytes;
    while (left) {
        uint32_t word = 0;
        if (!window_read32(addr, &word)) return false;
        d[0] = (uint8_t)word; d[1] = (uint8_t)(word >> 8);
        d[2] = (uint8_t)(word >> 16); d[3] = (uint8_t)(word >> 24);
        d += 4; addr += 4; left -= 4;
    }
    return true;
}

static bool vram_write_u32(const nouveau_vram_obj_t *obj, uint32_t off, uint32_t v) {
    return nouveau_vram_write(obj, off, &v, 4u);
}
static bool vram_write_u64(const nouveau_vram_obj_t *obj, uint32_t off, uint64_t v) {
    uint32_t w[2] = { (uint32_t)v, (uint32_t)(v >> 32) };
    return nouveau_vram_write(obj, off, w, 8u);
}
static bool vram_zero(const nouveau_vram_obj_t *obj, uint32_t off, uint32_t bytes) {
    static const uint8_t zeros[256] = { 0 };
    if (!obj || !obj->live || (off & 3u) || (bytes & 3u) || off > obj->bytes ||
        bytes > obj->bytes - off) return false;
    while (bytes) {
        uint32_t n = bytes < sizeof zeros ? bytes : (uint32_t)sizeof zeros;
        if (!nouveau_vram_write(obj, off, zeros, n)) return false;
        off += n; bytes -= n;
    }
    return true;
}

/* ---------------- Pascal GP100 VRAM size discovery ---------------- */
static bool probe_vram_size(uint64_t *total_out) {
    uint32_t fbps = nv_rd(NV_PFB_FBP_COUNT);
    uint32_t fbpas = nv_rd(NV_PFB_FBPA_COUNT);
    uint32_t ltcs = nv_rd(NV_PFB_LTC_COUNT);
    uint32_t fbpao = nv_rd(NV_PFB_FBPA_DISABLED);
    uint32_t disabled = nv_rd(NV_PFB_FBP_DISABLED);
    if (fbps == 0xFFFFFFFFu || fbpas == 0xFFFFFFFFu || ltcs == 0xFFFFFFFFu ||
        fbpao == 0xFFFFFFFFu || disabled == 0xFFFFFFFFu)
        return mem_fail("NVIDIA VRAM: PFB registers did not respond");
    if (!fbps || fbps > 16u || !fbpas || fbpas > 16u || !ltcs || ltcs > 32u)
        return mem_fail("NVIDIA VRAM: invalid PFB topology (fbp=%u fbpa=%u ltc=%u)",
                        fbps, fbpas, ltcs);
    if (fbps * fbpas > 64u) return mem_fail("NVIDIA VRAM: too many FBPA partitions");
    uint64_t total = 0, lcomm = ~0ull;
    uint32_t ltcn = 0;
    for (uint32_t fbp = 0; fbp < fbps; fbp++) {
        if (disabled & (1u << fbp)) continue;
        uint32_t ltco = nv_rd(NV_PFB_LTC_OFFSET_MASK + fbp * 4u);
        if (ltco == 0xFFFFFFFFu) return mem_fail("NVIDIA VRAM: LTC map unreadable");
        uint32_t ltcm = ~ltco & ((1u << ltcs) - 1u);
        uint32_t pltcs = popcount32(ltcm);
        if (!pltcs) continue;
        uint32_t fbpa = fbp * fbpas;
        uint32_t size_mb = 0;
        for (uint32_t j = 0; j < fbpas; j++, fbpa++) {
            if (fbpao & (1u << fbpa)) continue;
            uint32_t s = nv_rd(NV_PFB_FBPA_SIZE_BASE + fbpa * NV_PFB_FBPA_STRIDE);
            if (s == 0xFFFFFFFFu) return mem_fail("NVIDIA VRAM: FBPA size unreadable");
            if (s == 0 || s > 65536u) return mem_fail("NVIDIA VRAM: invalid FBPA size %u MiB", s);
            if (size_mb > 65536u - s) return mem_fail("NVIDIA VRAM: FBPA size overflow");
            size_mb += s;
        }
        if (!size_mb) continue;
        uint64_t per_ltc = ((uint64_t)size_mb / pltcs) << 20;
        if (per_ltc < lcomm) lcomm = per_ltc;
        total += (uint64_t)size_mb << 20;
        ltcn += pltcs;
    }
    if (!ltcn || lcomm == ~0ull) return mem_fail("NVIDIA VRAM: no active FBPA/LTC partitions");
    if (lcomm * ltcn != total)
        return mem_fail("NVIDIA VRAM: mixed/harvested memory layout unsupported");
    if (total < VRAM_MIN_BYTES) return mem_fail("NVIDIA VRAM: %llu MiB below minimum 128 MiB",
                                                (unsigned long long)(total >> 20));
    if (total > VRAM_MAX_BYTES) return mem_fail("NVIDIA VRAM: %llu MiB exceeds 16 GiB foundation cap",
                                                (unsigned long long)(total >> 20));
    if ((total & (NOUVEAU_VRAM_PAGE - 1u)) != 0) return mem_fail("NVIDIA VRAM: non-page-aligned size");
    *total_out = total;
    return true;
}

static bool mem_aperture_selftest(void) {
    nouveau_vram_obj_t scratch;
    if (!nouveau_vram_alloc(&scratch, 2u * 1024u * 1024u, 4096u))
        return mem_fail("NVIDIA VRAM: cannot allocate 2 MiB window self-test buffer");
    uint32_t offs[4] = { 0u, 0x100000u - 4u, 0x100000u, 0x1ff000u };
    uint32_t saved[4] = { 0 }, pat[4] = { 0x13579BDFu, 0x2468ACE0u, 0xA5A55A5Au, 0xDEADBEEFu };
    bool ok = true;
    for (uint32_t i = 0; i < 4u; i++)
        if (!nouveau_vram_read(&scratch, offs[i], &saved[i], 4u)) ok = false;
    for (uint32_t i = 0; ok && i < 4u; i++)
        if (!nouveau_vram_write(&scratch, offs[i], &pat[i], 4u)) ok = false;
    nouveau_vram_flush();
    for (uint32_t i = 0; ok && i < 4u; i++) {
        uint32_t got = 0;
        if (!nouveau_vram_read(&scratch, offs[i], &got, 4u) || got != pat[i]) ok = false;
    }
    for (uint32_t i = 0; ok && i < 4u; i++)
        if (!nouveau_vram_write(&scratch, offs[i], &saved[i], 4u)) ok = false;
    nouveau_vram_flush();
    nouveau_vram_free(&scratch);
    if (!ok) return mem_fail("NVIDIA VRAM: BAR0 window read/write self-test failed");
    return true;
}

bool nouveau_mem_probe(void) {
    if (mem_ready) return true;
    nouveau_mem_reset();
    if (!nouveau_available() || !nouveau_bar0_mapped())
        return mem_fail("NVIDIA VRAM unavailable: BAR0 probe is not active");
    if (strcmp(nouveau_generation(), "Pascal") != 0)
        return mem_fail("NVIDIA VRAM unavailable: generation %s unsupported (Pascal GP10x foundation only)",
                        nouveau_generation());
    uint64_t total = 0;
    if (!probe_vram_size(&total)) return false;
    uint64_t usable_end = total - VRAM_TAIL_RESERVE;
    if (usable_end <= VRAM_HEAD_RESERVE + VRAM_MIN_BYTES / 4u)
        return mem_fail("NVIDIA VRAM: reserved ranges leave no usable memory");
    vram_total_bytes = total;
    vram_alloc_start = VRAM_HEAD_RESERVE;
    vram_alloc_end = usable_end;
    vram_usable_bytes = usable_end - VRAM_HEAD_RESERVE;
    mem_ready = true;                 /* enables window access for the self-test */
    if (!mem_aperture_selftest()) {
        mem_ready = false;
        vram_total_bytes = vram_usable_bytes = 0;
        vram_alloc_start = vram_alloc_end = 0;
        vram_range_count = 0;
        return false;
    }
    mem_selftest_ok = true;
    set_mem_status("NVIDIA VRAM ready: %u MiB total, %u MiB usable; reserved low 64 MiB/high 16 MiB; "
                   "BAR0 window self-test passed; physical validation pending",
                   nouveau_vram_total_mb(), nouveau_vram_usable_mb());
    return true;
}

void nouveau_mem_diagnostics(char *out, size_t cap) {
    if (!out || !cap) return;
    snprintf(out, cap,
             "NVIDIA VRAM: total=%uM usable=%uM live_objects=%u ranges=%u selftest=%s; %s",
             nouveau_vram_total_mb(), nouveau_vram_usable_mb(), vram_live_objects,
             vram_range_count, mem_selftest_ok ? "passed" : "not-passed", mem_status);
}

/* ---------------- GP100 VMM page tables and BAR1 setup ---------------- */
bool nouveau_vm_ready(void) { return vm_ready; }
uint64_t nouveau_vm_root_addr(void) { return vm_root_addr; }
const char *nouveau_vm_status(void) { return vm_status; }

void nouveau_vm_reset(void) {
    vm_ready = false;
    if (bar1_inst_obj.live) nouveau_vram_free(&bar1_inst_obj);
    if (vm_tables_obj.live) nouveau_vram_free(&vm_tables_obj);
    memset(&bar1_inst_obj, 0, sizeof bar1_inst_obj);
    memset(&vm_tables_obj, 0, sizeof vm_tables_obj);
    vm_root_addr = 0; vm_leaf_tables = 0;
    snprintf(vm_status, sizeof vm_status, "NVIDIA VMM: not probed");
}

static uint64_t pde_vram(uint64_t child_addr) {
    /* gp100_vmm_pde: child PT address >>4, target VRAM = 1 << 1. */
    return (child_addr >> 4) | (1ull << 1);
}
static uint64_t pte_vram_2m(uint64_t phys_addr) {
    /* gp100_vmm_pd0_pte: address >>4 | VALID (VRAM aperture 0, no kind). */
    return (phys_addr >> 4) | 1ull;
}

bool nouveau_vm_probe(void) {
    if (vm_ready) return true;
    nouveau_vm_reset();
    if (!nouveau_mem_ready())
        return vm_fail("NVIDIA VMM unavailable: VRAM stage not ready");
    uint64_t total = vram_total_bytes;
    uint32_t nleaf = (uint32_t)((total + NV_VM_LEAF_BYTES - 1u) / NV_VM_LEAF_BYTES);
    if (!nleaf || nleaf > NV_VM_MAX_LEAF_TABLES)
        return vm_fail("NVIDIA VMM unavailable: %u leaf tables exceeds cap", nleaf);
    uint32_t pages = 3u + nleaf;
    if (!nouveau_vram_alloc(&vm_tables_obj, pages * NOUVEAU_VRAM_PAGE, NOUVEAU_VRAM_PAGE))
        return vm_fail("NVIDIA VMM: cannot allocate page tables in VRAM");
    if (!vram_zero(&vm_tables_obj, 0, vm_tables_obj.bytes)) {
        nouveau_vram_free(&vm_tables_obj);
        return vm_fail("NVIDIA VMM: cannot clear page tables");
    }
    uint64_t base = vm_tables_obj.offset;
    uint64_t root = base;
    uint64_t l2 = base + 0x1000u;
    uint64_t l1 = base + 0x2000u;
    bool ok = vram_write_u64(&vm_tables_obj, 0, pde_vram(l2)) &&
              vram_write_u64(&vm_tables_obj, 0x1000u, pde_vram(l1));
    for (uint32_t i = 0; ok && i < nleaf; i++) {
        uint64_t leaf = base + 0x3000u + (uint64_t)i * 0x1000u;
        if (!vram_write_u64(&vm_tables_obj, 0x2000u + i * 8u, pde_vram(leaf))) ok = false;
        for (uint32_t j = 0; ok && j < 256u; j++) {
            uint64_t va = (uint64_t)i * NV_VM_LEAF_BYTES + (uint64_t)j * (1ull << NV_VM_PAGE_SHIFT);
            if (va >= total) break;
            if (!vram_write_u64(&vm_tables_obj, 0x3000u + i * 0x1000u + j * 16u,
                                pte_vram_2m(va)))
                ok = false;
        }
    }
    if (!ok) {
        nouveau_vram_free(&vm_tables_obj);
        return vm_fail("NVIDIA VMM: page-table write failed");
    }
    nouveau_vram_flush();
    vm_root_addr = root;
    vm_leaf_tables = nleaf;

    if (!nouveau_vram_alloc(&bar1_inst_obj, NOUVEAU_VRAM_PAGE, NOUVEAU_VRAM_PAGE)) {
        vm_root_addr = 0; vm_leaf_tables = 0;
        nouveau_vram_free(&vm_tables_obj);
        return vm_fail("NVIDIA VMM: cannot allocate BAR1 context object");
    }
    if (!vram_zero(&bar1_inst_obj, 0, bar1_inst_obj.bytes)) {
        nouveau_vram_free(&bar1_inst_obj); vm_root_addr = 0; vm_leaf_tables = 0;
        nouveau_vram_free(&vm_tables_obj);
        return vm_fail("NVIDIA VMM: cannot clear BAR1 context object");
    }
    /* gp100_vmm_join: VER2 | 64KiB page mode | page-directory base; limit-1. */
    uint64_t join_base = (1ull << 10) | (1ull << 11) | root;
    uint64_t join_limit = total - 1u;
    if (!vram_write_u64(&bar1_inst_obj, 0x200u, join_base) ||
        !vram_write_u64(&bar1_inst_obj, 0x208u, join_limit)) {
        nouveau_vram_free(&bar1_inst_obj); vm_root_addr = 0; vm_leaf_tables = 0;
        nouveau_vram_free(&vm_tables_obj);
        return vm_fail("NVIDIA VMM: BAR1 context write failed");
    }
    nouveau_vram_flush();
    uint32_t old_inst = nv_rd(NOUVEAU_PBAR1_INST_REG);
    if (old_inst == 0xFFFFFFFFu) {
        nouveau_vram_free(&bar1_inst_obj); vm_root_addr = 0; vm_leaf_tables = 0;
        nouveau_vram_free(&vm_tables_obj);
        return vm_fail("NVIDIA VMM: BAR1 instance register unreadable");
    }
    nv_wr(NOUVEAU_PBAR1_INST_REG, 0x80000000u | (uint32_t)(bar1_inst_obj.offset >> 12));
    if (!wait_clear(NOUVEAU_PBAR1_BUSY_REG, 3u, 2000u)) {
        nv_wr(NOUVEAU_PBAR1_INST_REG, old_inst);
        nouveau_vram_flush();
        nouveau_vram_free(&bar1_inst_obj); vm_root_addr = 0; vm_leaf_tables = 0;
        nouveau_vram_free(&vm_tables_obj);
        return vm_fail("NVIDIA VMM: BAR1 context commit timed out; previous register restored");
    }
    nouveau_vram_flush();
    vm_ready = true;
    snprintf(vm_status, sizeof vm_status,
             "NVIDIA VMM ready: GP100 49-bit 2 MiB-page tree, root=%llx, leaf_tables=%u, "
             "BAR1 context=%llx; physical validation pending",
             (unsigned long long)root, nleaf, (unsigned long long)bar1_inst_obj.offset);
    return true;
}

void nouveau_vm_diagnostics(char *out, size_t cap) {
    if (!out || !cap) return;
    snprintf(out, cap,
             "NVIDIA VMM: ready=%u root=%llx leaf_tables=%u; %s",
             vm_ready ? 1u : 0u, (unsigned long long)vm_root_addr, vm_leaf_tables, vm_status);
}
