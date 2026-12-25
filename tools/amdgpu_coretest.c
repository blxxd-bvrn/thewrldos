/* Host tests for AMD GCN1..GCN4 memory manager (VRAM/GART) and PM4/GFX ring
 * command processor.  PCI config, MMIO, VRAM aperture, low allocations and
 * timers are mocked; a tiny PM4 interpreter simulates the CP reading ring/IB
 * packets and writing the EOP fence into mocked VRAM. */
#include "kernel.h"
#include "amdgpu_internal.h"

int printf(const char *, ...);
void *malloc(size_t);
void free(void *);

static int checks, failures;
static void check(const char *name, bool good) {
    checks++;
    if (!good) { printf("FAIL %s\n", name); failures++; }
}

/* AMD GCN register indices used by amdgpu_mem.c / amdgpu_cmd.c. */
#define MM_CONFIG_MEMSIZE                          0x150A
#define MM_MC_VM_FB_LOCATION                       0x0809
#define MM_MC_VM_FB_OFFSET                         0x081A
#define MM_MC_VM_MX_L1_TLB_CNTL                    0x0819
#define MM_VM_L2_CNTL                              0x0500
#define MM_VM_L2_CNTL2                             0x0501
#define MM_VM_L2_CNTL3                             0x0502
#define MM_VM_CONTEXT0_CNTL                        0x0504
#define MM_VM_CONTEXT0_CNTL2                       0x050C
#define MM_VM_CONTEXT0_PAGE_TABLE_BASE_ADDR        0x054F
#define MM_VM_CONTEXT0_PAGE_TABLE_START_ADDR       0x0557
#define MM_VM_CONTEXT0_PAGE_TABLE_END_ADDR         0x055F
#define MM_VM_CONTEXT0_PROTECTION_FAULT_DEFAULT_ADDR 0x0546
#define MM_VM_INVALIDATE_REQUEST                   0x051E
#define MM_HDP_MEM_COHERENCY_FLUSH_CNTL            0x1520
#define MM_CP_RB0_BASE                             0x3040
#define MM_CP_RB0_CNTL                             0x3041
#define MM_CP_RB0_RPTR_ADDR                        0x3043
#define MM_CP_RB0_RPTR_ADDR_HI                     0x3044
#define MM_CP_RB0_WPTR                             0x3045
#define MM_CP_RB0_BASE_HI                          0x30B1
#define MM_CP_RB0_RPTR                             0x21C0
#define MM_CP_RB_WPTR_DELAY                        0x21C1
#define MM_CP_RB_VMID                              0x3051
#define MM_CP_DEVICE_ID                            0x304B
#define MM_CP_ENDIAN_SWAP                          0x3050
#define MM_CP_ME_CNTL                              0x21B6
#define MM_GRBM_SOFT_RESET                         0x2008

#define VRAM_TOTAL_MB    64u
#define VRAM_BYTES       (VRAM_TOTAL_MB * 1024u * 1024u)
#define BAR0_BASE        0xC0000000ull
#define CMD_RING_WORDS   4096u

static uint32_t regs[AMDGPU_MMIO_BYTES / 4u];
static uint32_t cfg[64];
static uint64_t bar0_base = BAR0_BASE;
static uint32_t bar0_size = VRAM_BYTES;
static uint8_t *vram_mem;
static bool available = true, scanout_ok = true, dead_mmio = false, reset_fail = false;
static uint64_t scanout_gpu = 0x00800000ull;
static uint32_t scanout_pitch = 1920, scanout_w = 1920, scanout_h = 1080;
static uint32_t generation = 4;
static uint32_t mmio_dead_reg = 0;
static uint32_t sim_rptr, cp_fail_submits_remaining;
static bool sim_enabled = true, sim_in_cp;
static uint32_t timenow;
static pci_dev_t probed_pci;
static char last_klog[256];

/* Low static arena for GART backing; address is <1 TiB on both host targets. */
static uint8_t low_arena[4u * 1024u * 1024u] __attribute__((aligned(4096)));
static uint32_t low_arena_used;

bool amdgpu_available(void) { return available; }
const pci_dev_t *amdgpu_pci(void) { return available ? &probed_pci : NULL; }
int amdgpu_generation(void) { return (int)generation; }
bool amdgpu_dce_scanout_info(uint64_t *addr, uint32_t *pitch, uint32_t *w, uint32_t *h) {
    if (!scanout_ok) return false;
    if (addr) *addr = scanout_gpu;
    if (pitch) *pitch = scanout_pitch;
    if (w) *w = scanout_w;
    if (h) *h = scanout_h;
    return true;
}
uint32_t timer_ticks(void) { return timenow++; }
void klog(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(last_klog, sizeof last_klog, fmt, ap);
    va_end(ap);
}
void *kmalloc(size_t n) { return malloc(n); }
void kfree(void *p) { free(p); }
void *kmalloc_aligned_low(size_t n, size_t align) {
    if (align < 4096u) align = 4096u;
    if (align & (align - 1u)) return NULL;
    low_arena_used = (low_arena_used + (uint32_t)align - 1u) & ~((uint32_t)align - 1u);
    if (low_arena_used + n > sizeof low_arena) return NULL;
    void *p = low_arena + low_arena_used;
    low_arena_used += (uint32_t)((n + 0xFFFu) & ~0xFFFu);
    return p;
}
void kfree_aligned(void *p) { (void)p; }

uint32_t pci_cfg_read(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    (void)bus; (void)dev; (void)fn;
    if ((off & 3u) || off > 0xFCu) return 0;
    return cfg[off / 4u];
}
void pci_cfg_write(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t v) {
    (void)bus; (void)dev; (void)fn;
    if ((off & 3u) || off > 0xFCu) return;
    if (off == 0x10 && v == 0xFFFFFFFFu) {
        uint64_t mask = ~((uint64_t)bar0_size - 1ull);
        cfg[4] = (uint32_t)mask & ~0xFu;
        return;
    }
    if (off == 0x14 && v == 0xFFFFFFFFu) {
        uint64_t mask = ~((uint64_t)bar0_size - 1ull);
        cfg[5] = (uint32_t)(mask >> 32);
        return;
    }
    cfg[off / 4u] = v;
}
void pci_enable(const pci_dev_t *p, bool io, bool mem) { (void)p; (void)io; (void)mem; }
uint64_t pci_bar64(const pci_dev_t *p, int i, bool *is_io) {
    (void)p;
    if (is_io) *is_io = false;
    return i == 0 ? bar0_base : 0;
}
uintptr_t paging_map_mmio(uint64_t physical, uint32_t size) {
    if (!vram_mem || physical < bar0_base) return 0;
    uint64_t off = physical - bar0_base;
    if (off + size > bar0_size) return 0;
    return (uintptr_t)(vram_mem + off);
}

static void *vram_at(uint64_t addr, uint32_t len) {
    if (addr + len < addr || addr + len > VRAM_BYTES) return NULL;
    return vram_mem + addr;
}

static void sim_cp_wptr(uint32_t new_wptr) {
    if (!sim_enabled || sim_in_cp) return;
    if (new_wptr == 0 || new_wptr < sim_rptr) { sim_rptr = new_wptr; return; }
    if (cp_fail_submits_remaining) { cp_fail_submits_remaining--; return; }
    sim_in_cp = true;
    uint64_t ring_mc = ((uint64_t)regs[MM_CP_RB0_BASE_HI] << 40) |
                       ((uint64_t)regs[MM_CP_RB0_BASE] << 8);
    uint64_t rptr_addr = ((uint64_t)regs[MM_CP_RB0_RPTR_ADDR_HI] << 32) |
                         regs[MM_CP_RB0_RPTR_ADDR];
    uint32_t *ring = (uint32_t *)vram_at(ring_mc, CMD_RING_WORDS * 4u);
    if (!ring) { sim_in_cp = false; return; }
    uint32_t p = sim_rptr;
    while (p < new_wptr) {
        uint32_t hdr = ring[p & (CMD_RING_WORDS - 1u)];
        if ((hdr >> 30) != 3u) { p++; continue; }
        uint32_t op = (hdr >> 8) & 0xFFu;
        uint32_t plen = ((hdr >> 16) & 0x3FFFu) + 1u;
        if (op == 0x10u) { p++; continue; }
        if (p + 1u + plen > new_wptr) break;
        if (op == 0x32u || op == 0x3Fu) {
            uint32_t lo = ring[(p + 1u) & (CMD_RING_WORDS - 1u)];
            uint32_t hi = ring[(p + 2u) & (CMD_RING_WORDS - 1u)];
            uint32_t ctl = ring[(p + 3u) & (CMD_RING_WORDS - 1u)];
            uint64_t ib_addr = ((uint64_t)(hi & 0xFFFFu) << 32) | (lo & ~3u);
            uint32_t ib_len = ctl & 0xFFFFFu;
            uint32_t *ib = (uint32_t *)vram_at(ib_addr, ib_len * 4u);
            if (!ib) break;
            uint32_t q = 0;
            while (q < ib_len) {
                uint32_t ih = ib[q];
                if ((ih >> 30) != 3u) { q++; continue; }
                uint32_t iop = (ih >> 8) & 0xFFu;
                uint32_t iplen = ((ih >> 16) & 0x3FFFu) + 1u;
                if (iop == 0x10u) { q++; continue; }
                if (q + 1u + iplen > ib_len) break;
                if (iop == 0x47u && iplen >= 5u) {
                    uint64_t addr = ((uint64_t)(ib[q + 3u] & 0xFFFFu) << 32) | ib[q + 2u];
                    uint32_t *tp = (uint32_t *)vram_at(addr, 4u);
                    if (tp) *tp = ib[q + 4u];
                }
                q += 1u + iplen;
            }
        }
        p += 1u + plen;
    }
    sim_rptr = new_wptr;
    uint32_t *rp = (uint32_t *)vram_at(rptr_addr, 4u);
    if (rp) *rp = sim_rptr;
    sim_in_cp = false;
}

uint32_t amdgpu_mmio_read(uint32_t off) {
    if (dead_mmio || (off & 3u) || off >= AMDGPU_MMIO_BYTES) return 0xFFFFFFFFu;
    uint32_t reg = off / 4u;
    if (reset_fail && reg == MM_GRBM_SOFT_RESET) return 0xFFFFFFFFu;
    if (mmio_dead_reg && reg == mmio_dead_reg) return 0xFFFFFFFFu;
    return regs[reg];
}
void amdgpu_mmio_write(uint32_t off, uint32_t value) {
    if (dead_mmio || (off & 3u) || off >= AMDGPU_MMIO_BYTES) return;
    uint32_t reg = off / 4u;
    regs[reg] = value;
    if (reg == MM_CP_RB0_WPTR) sim_cp_wptr(value);
}

static void hardware_reset(void) {
    memset(regs, 0, sizeof regs);
    memset(cfg, 0, sizeof cfg);
    memset(vram_mem, 0, VRAM_BYTES);
    memset(&probed_pci, 0, sizeof probed_pci);
    probed_pci.vendor = 0x1002; probed_pci.device = 0x67DF; probed_pci.cls = 0x03;
    probed_pci.bus = 0; probed_pci.dev = 1; probed_pci.fn = 0;
    cfg[1] = 0x6;
    cfg[4] = (uint32_t)(bar0_base | 4u);
    cfg[5] = (uint32_t)(bar0_base >> 32);
    regs[MM_CONFIG_MEMSIZE] = VRAM_TOTAL_MB;
    regs[MM_MC_VM_FB_LOCATION] = (4u << 16); /* FB_BASE=0, FB_TOP=4 */
    regs[MM_MC_VM_FB_OFFSET] = 0;
    available = true; scanout_ok = true; dead_mmio = false; reset_fail = false;
    scanout_gpu = 0x00800000ull;
    scanout_pitch = 1920; scanout_w = 1920; scanout_h = 1080;
    generation = 4; mmio_dead_reg = 0;
    sim_rptr = 0; cp_fail_submits_remaining = 0;
    sim_enabled = true; sim_in_cp = false;
    timenow = 0; low_arena_used = 0;
    last_klog[0] = 0;
}

static void test_pm4(void) {
    check("PM4 type3 header payload count",
          amdgpu_pm4_pkt3(0x10, 1) == 0xC0001000u &&
          amdgpu_pm4_pkt3(0x47, 5) == 0xC0044700u &&
          amdgpu_pm4_pkt3(0x3F, 3) == 0xC0023F00u);
    check("PM4 header rejects zero/oversized payload",
          amdgpu_pm4_pkt3(0x10, 0) == 0 && amdgpu_pm4_pkt3(0x10, 0x4001u) == 0);
    check("PM4 NOP pad encoding", amdgpu_pm4_nop() == 0xFFFF1000u);
    check("PM4 IB opcode SI vs CIK+",
          amdgpu_pm4_ib_opcode(1) == 0x32u && amdgpu_pm4_ib_opcode(2) == 0x3Fu &&
          amdgpu_pm4_ib_opcode(3) == 0x3Fu && amdgpu_pm4_ib_opcode(4) == 0x3Fu);

    uint32_t out[16], n = 0;
    check("PM4 indirect SI encoding",
          amdgpu_pm4_emit_indirect(out, 16, 1, 0x12345678ull, 0x12345u, 0x2u, &n) &&
          n == 4 && out[0] == 0xC0023200u && out[1] == 0x12345678u &&
          out[2] == 0 && out[3] == (0x12345u | (2u << 24)));
    check("PM4 indirect CIK+ encoding + hi address",
          amdgpu_pm4_emit_indirect(out, 16, 2, 0xAB12345678ull, 0x40u, 0, &n) &&
          n == 4 && out[0] == 0xC0023F00u && out[1] == 0x12345678u &&
          out[2] == 0xABu && out[3] == 0x40u);
    check("PM4 indirect rejects bad args", !amdgpu_pm4_emit_indirect(out, 3, 1, 0x1000, 4, 0, &n) &&
          !amdgpu_pm4_emit_indirect(out, 16, 1, 0x1002, 4, 0, &n) &&
          !amdgpu_pm4_emit_indirect(out, 16, 1, 0x1000, 0, 0, &n) &&
          !amdgpu_pm4_emit_indirect(out, 16, 5, 0x1000, 4, 0, &n) && n == 0);

    check("PM4 SI EOP fence single packet",
          amdgpu_pm4_emit_eop_fence(out, 16, 1, 0x2000u, 7u, &n) &&
          n == 6 && out[0] == 0xC0044700u && out[1] == 0x30514u &&
          out[2] == 0x2000u && out[3] == 0x20000000u && out[4] == 7u && out[5] == 0u);
    check("PM4 CIK+ EOP fence dummy+real packets",
          amdgpu_pm4_emit_eop_fence(out, 16, 2, 0x2000u, 7u, &n) &&
          n == 12 && out[0] == 0xC0044700u && out[4] == 6u &&
          out[6] == 0xC0044700u && out[10] == 7u &&
          out[1] == 0x30514u && out[7] == 0x30514u);
    check("PM4 GCN3/4 EOP includes TC_WB action",
          amdgpu_pm4_emit_eop_fence(out, 16, 3, 0x2000u, 7u, &n) &&
          n == 12 && out[1] == 0x38514u);
    check("PM4 EOP rejects cap/misalignment",
          !amdgpu_pm4_emit_eop_fence(out, 5, 1, 0x2000u, 1u, &n) &&
          !amdgpu_pm4_emit_eop_fence(out, 16, 1, 0x2002u, 1u, &n));
}

static void test_mem(void) {
    hardware_reset();
    available = false;
    check("VRAM probe fails when GPU unavailable", !amdgpu_mem_probe() && !amdgpu_mem_ready() &&
          strstr(amdgpu_mem_status(), "unavailable"));

    hardware_reset(); regs[MM_CONFIG_MEMSIZE] = 0;
    available = true;
    check("VRAM probe rejects zero CONFIG_MEMSIZE", !amdgpu_mem_probe() &&
          strstr(amdgpu_mem_status(), "CONFIG_MEMSIZE"));
    hardware_reset(); regs[MM_CONFIG_MEMSIZE] = 0xFFFFFFFFu;
    check("VRAM probe rejects unreadable CONFIG_MEMSIZE", !amdgpu_mem_probe());

    hardware_reset(); scanout_ok = false;
    check("VRAM probe fails closed without scanout geometry", !amdgpu_mem_probe() &&
          strstr(amdgpu_mem_status(), "scanout geometry"));

    hardware_reset();
    bool ok = amdgpu_mem_probe();
    check("VRAM probe succeeds with mocked BAR0/GMC", ok && amdgpu_mem_ready() &&
          amdgpu_vram_selftest_ok() && amdgpu_vram_total_mb() == VRAM_TOTAL_MB &&
          amdgpu_vram_usable_mb() == VRAM_TOTAL_MB && amdgpu_vram_mc_base() == 0);
    check("VRAM status reports totals and CPU self-test",
          strstr(amdgpu_mem_status(), "64 MiB total") &&
          strstr(amdgpu_mem_status(), "CPU aperture self-test passed"));

    amdgpu_vram_obj_t obj, obj2;
    check("VRAM alloc maps page-aligned object", amdgpu_vram_alloc(&obj, 8192, 4096) &&
          obj.live && obj.bytes == 8192 && obj.offset >= 0x100000u &&
          obj.offset < 0x800000u && obj.mc_addr == obj.offset && obj.backing);
    if (obj.live) {
        uint32_t first_off = obj.offset;
        uint8_t wbuf[8192], rbuf[8192];
        for (uint32_t i = 0; i < sizeof wbuf; i++) wbuf[i] = (uint8_t)(i * 13u + 7u);
        bool wr = amdgpu_vram_write(&obj, 0, wbuf, sizeof wbuf);
        bool rd = amdgpu_vram_read(&obj, 0, rbuf, sizeof rbuf);
        check("VRAM write/read roundtrip", wr && rd && memcmp(wbuf, rbuf, sizeof wbuf) == 0 &&
              memcmp(vram_mem + obj.offset, wbuf, sizeof wbuf) == 0);
        check("VRAM write/read bounds reject",
              !amdgpu_vram_write(&obj, 8192, wbuf, 1) &&
              !amdgpu_vram_read(&obj, 0xFFFFFFFFu, rbuf, 4));
        check("VRAM alloc rejects crossing 16 MiB chunk",
              !amdgpu_vram_alloc(&obj2, 17u * 1024u * 1024u, 4096));
        check("VRAM alloc rejects bad alignment",
              !amdgpu_vram_alloc(&obj2, 4096, 1234));
        check("VRAM second alloc is disjoint",
              amdgpu_vram_alloc(&obj2, 4096, 4096) &&
              (obj2.offset + obj2.bytes <= obj.offset ||
               obj.offset + obj.bytes <= obj2.offset));
        if (obj2.live) amdgpu_vram_free(&obj2);
        amdgpu_vram_free(&obj);
        check("VRAM free releases object", !obj.live);
        check("VRAM alloc after free reuses range",
              amdgpu_vram_alloc(&obj2, 8192, 4096) && obj2.offset == first_off);
        if (obj2.live) amdgpu_vram_free(&obj2);
    }

    /* Scanout reservation: place firmware framebuffer at 1 MiB and require the
     * first allocation to skip the whole framebuffer+guard range. */
    hardware_reset(); scanout_gpu = 0x00100000ull;
    check("VRAM probe with low scanout succeeds", amdgpu_mem_probe());
    check("VRAM alloc skips reserved scanout range",
          amdgpu_vram_alloc(&obj, 4096, 4096) &&
          obj.offset >= 0x009E9000u && obj.offset < 0x03000000u);
    if (obj.live) amdgpu_vram_free(&obj);

    hardware_reset(); dead_mmio = true;
    check("VRAM probe rejects dead MMIO", !amdgpu_mem_probe() && !amdgpu_mem_ready());
    char diag[512];
    amdgpu_mem_diagnostics(diag, sizeof diag);
    check("VRAM diagnostics include state and selftest",
          strstr(diag, "AMD VRAM:") && strstr(diag, "selftest="));
}

static void test_gart(void) {
    hardware_reset();
    check("GART probe requires VRAM stage", !amdgpu_gart_probe() && !amdgpu_gart_ready());

    hardware_reset();
    check("GART setup VRAM probe", amdgpu_mem_probe());
    bool ok = amdgpu_gart_probe();
    check("GART probe succeeds with self-test", ok && amdgpu_gart_ready() &&
          amdgpu_gart_selftest_ok());
    if (ok) {
        uint64_t start = amdgpu_gart_start();
        uint64_t end = amdgpu_gart_end();
        uint64_t table = amdgpu_gart_table_mc();
        check("GART aperture is 256 MiB distinct from VRAM",
              start == 0x80000000ull && end == start + 256ull * 1024u * 1024u - 1u);
        check("GART table lives in reserved VRAM", table >= 0x00100000ull &&
              (table & 4095u) == 0 && table + 512u * 1024u <= VRAM_BYTES);
        check("GART programs TLB/L2/context0 registers",
              regs[MM_MC_VM_MX_L1_TLB_CNTL] == 0x55Bu &&
              (regs[MM_VM_L2_CNTL] & 0x3u) == 3u &&
              (regs[MM_VM_L2_CNTL] & 0x200u) && (regs[MM_VM_L2_CNTL] & 0x400u) &&
              ((regs[MM_VM_L2_CNTL] >> 15) & 7u) == 7u &&
              (regs[MM_VM_L2_CNTL] & (1u << 19)) &&
              regs[MM_VM_L2_CNTL2] == 3u &&
              (regs[MM_VM_L2_CNTL3] & (1u << 20)) &&
              regs[MM_VM_CONTEXT0_CNTL] == 0x11u &&
              regs[MM_VM_CONTEXT0_CNTL2] == 0u &&
              regs[MM_VM_CONTEXT0_PAGE_TABLE_START_ADDR] == (uint32_t)(start >> 12) &&
              regs[MM_VM_CONTEXT0_PAGE_TABLE_END_ADDR] == (uint32_t)(end >> 12) &&
              regs[MM_VM_CONTEXT0_PAGE_TABLE_BASE_ADDR] == (uint32_t)(table >> 12) &&
              regs[MM_VM_INVALIDATE_REQUEST] == 1u);
        uint64_t *pt = (uint64_t *)(void *)(vram_mem + table);
        bool zero = true;
        for (uint32_t i = 0; i < 64u; i++) if (pt[i] != 0) zero = false;
        check("GART table zeroed after probe self-test", zero);

        amdgpu_gart_obj_t a, b, c;
        check("GART alloc maps 2 pages at aperture start",
              amdgpu_gart_alloc(&a, 8192, 4096) && a.live && a.pages == 2 &&
              a.va == start && a.phys && (a.phys & 4095u) == 0 && a.backing);
        if (a.live) {
            uint64_t expect0 = (a.phys & 0x0000FFFFFFFFF000ull) | 0x63ull;
            uint64_t expect1 = ((a.phys + 4096u) & 0x0000FFFFFFFFF000ull) | 0x63ull;
            check("GART PTEs encode valid|system|read|write",
                  pt[0] == expect0 && pt[1] == expect1 && pt[2] == 0);
            check("GART second alloc follows first",
                  amdgpu_gart_alloc(&b, 4096, 4096) && b.va == start + 8192u &&
                  b.pages == 1);
            if (b.live) amdgpu_gart_free(&b);
            check("GART free clears PTEs and bitmap",
                  pt[2] == 0 && amdgpu_gart_alloc(&c, 8192, 4096) &&
                  c.va == start + 8192u);
            if (c.live) amdgpu_gart_free(&c);
            amdgpu_gart_free(&a);
            check("GART free clears mapped PTEs", pt[0] == 0 && pt[1] == 0);
            check("GART realloc reuses freed VA",
                  amdgpu_gart_alloc(&c, 4096, 4096) && c.va == start);
            if (c.live) amdgpu_gart_free(&c);
        }
        check("GART alloc rejects bad size/alignment",
              !amdgpu_gart_alloc(&c, 0, 4096) &&
              !amdgpu_gart_alloc(&c, 4096, 1234));
        char gd[512];
        amdgpu_gart_diagnostics(gd, sizeof gd);
        check("GART diagnostics report ready/table/self-test",
              strstr(gd, "ready=1") && strstr(gd, "selftest=1") &&
              strstr(gd, "pages=65536"));
    }

    /* Unreadable GMC register must fail closed without writing all-ones back. */
    hardware_reset();
    check("GART unreadable setup VRAM", amdgpu_mem_probe());
    mmio_dead_reg = MM_VM_CONTEXT0_CNTL;
    check("GART rejects unreadable GMC registers", !amdgpu_gart_probe() &&
          !amdgpu_gart_ready() &&
          strstr(amdgpu_gart_status(), "unreadable"));
    check("GART unreadable case performs no GMC writes",
          regs[MM_MC_VM_MX_L1_TLB_CNTL] == 0 &&
          regs[MM_VM_L2_CNTL] == 0 && regs[MM_VM_CONTEXT0_CNTL] == 0);
}

static void test_cmd_one_gen(uint32_t gen) {
    hardware_reset();
    generation = gen;
    check("CMD setup VRAM probe", amdgpu_mem_probe());
    bool ok = amdgpu_cmd_probe();
    check("CMD ring probe + self-test succeeds", ok && amdgpu_cmd_ready() &&
          !amdgpu_cmd_wedged() && amdgpu_cmd_last_fence() != 0);
    if (!ok) return;
    uint32_t expect_cntl = (gen <= 2) ? 0x90Bu : 0x41890Bu;
    uint64_t ring_mc = ((uint64_t)regs[MM_CP_RB0_BASE_HI] << 40) |
                       ((uint64_t)regs[MM_CP_RB0_BASE] << 8);
    check("CMD ring programming/register readback",
          regs[MM_CP_RB0_CNTL] == expect_cntl && ring_mc != 0 &&
          (regs[MM_CP_RB0_RPTR_ADDR] & 0xFFFu) == 0 &&
          regs[MM_CP_RB0_RPTR_ADDR_HI] == 0 &&
          regs[MM_CP_ME_CNTL] == 0);
    check("CMD ring status names generation/ready",
          strstr(amdgpu_cmd_status(), "GFX ring ready") &&
          strstr(amdgpu_cmd_status(), "PM4+EOP"));

    uint32_t nop = amdgpu_pm4_nop();
    uint32_t batch[4] = { nop, nop, nop, nop };
    uint32_t fence_before = amdgpu_cmd_last_fence();
    bool sub = amdgpu_cmd_submit_batch(batch, 4, 200);
    check("CMD user batch submits and completes", sub &&
          amdgpu_cmd_last_fence() == fence_before + 1u &&
          regs[MM_CP_RB0_WPTR] == 8u);
    if (sub) {
        uint32_t *ring = (uint32_t *)(void *)(vram_mem + ring_mc);
        uint32_t ib_lo = ring[5], ib_hi = ring[6], ctl = ring[7];
        uint64_t ib_mc = ((uint64_t)(ib_hi & 0xFFFFu) << 32) | (ib_lo & ~3u);
        uint32_t fence_words = (gen == 1) ? 6u : 12u;
        check("CMD ring emits indirect-buffer packet to IB",
              (ring[4] >> 30) == 3u &&
              ((ring[4] >> 8) & 0xFFu) == amdgpu_pm4_ib_opcode((int)gen) &&
              ((ring[4] >> 16) & 0x3FFFu) == 2u &&
              ctl == (4u + fence_words) &&
              ib_mc >= 0x00100000ull && ib_mc < VRAM_BYTES);
        uint32_t *ib = (uint32_t *)(void *)(vram_mem + ib_mc);
        check("CMD IB begins with caller PM4 words",
              ib[0] == nop && ib[1] == nop && ib[2] == nop && ib[3] == nop &&
              ib[4] == 0xC0044700u);
        uint32_t ctl_mc = regs[MM_CP_RB0_RPTR_ADDR];
        uint32_t *fence = (uint32_t *)(void *)(vram_mem + ctl_mc + 0x100u);
        uint32_t *rptr = (uint32_t *)(void *)(vram_mem + ctl_mc);
        check("CMD fence and rptr writeback memory updated",
              *fence == fence_before + 1u && *rptr == 8u);
    }

    /* Timeout -> CP reset -> one retry succeeds. */
    cp_fail_submits_remaining = 1;
    fence_before = amdgpu_cmd_last_fence();
    bool retry = amdgpu_cmd_submit_batch(&nop, 1, 100);
    char cd[768];
    amdgpu_cmd_diagnostics(cd, sizeof cd);
    check("CMD timeout resets CP and retries once",
          retry && amdgpu_cmd_ready() && !amdgpu_cmd_wedged() &&
          amdgpu_cmd_last_fence() == fence_before + 1u &&
          regs[MM_CP_RB0_WPTR] == 4u &&
          strstr(cd, "resets=1/1") && strstr(cd, "retries=1") &&
          strstr(cd, "retry OK"));

    /* Timeout with reset failure must wedge and pin resident VRAM objects. */
    cp_fail_submits_remaining = 1;
    reset_fail = true;
    bool failed = amdgpu_cmd_submit_batch(&nop, 1, 100);
    amdgpu_cmd_diagnostics(cd, sizeof cd);
    char md[512];
    amdgpu_mem_diagnostics(md, sizeof md);
    check("CMD reset failure wedges engine and pins VRAM",
          !failed && amdgpu_cmd_wedged() && !amdgpu_cmd_ready() &&
          !amdgpu_cmd_submit_batch(&nop, 1, 100) &&
          strstr(amdgpu_cmd_status(), "wedged") &&
          strstr(amdgpu_cmd_status(), "pinned") &&
          strstr(cd, "wedged=1") && strstr(cd, "pinned=1") &&
          strstr(md, "live_objs=3"));
}

static void test_cmd(void) {
    /* Clear the memory manager's static readiness from earlier subtests. */
    hardware_reset(); available = false;
    (void)amdgpu_mem_probe();
    hardware_reset();
    check("CMD probe requires VRAM stage", !amdgpu_cmd_probe() && !amdgpu_cmd_ready());
    check("CMD missing VRAM status", strstr(amdgpu_cmd_status(), "VRAM") ||
          strstr(amdgpu_cmd_status(), "not probed"));

    for (uint32_t gen = 1; gen <= 4; gen++) test_cmd_one_gen(gen);
}

int main(void) {
    vram_mem = (uint8_t *)malloc(VRAM_BYTES);
    if (!vram_mem) { printf("amdgpu core tests: out of memory\n"); return 1; }
    test_pm4();
    test_mem();
    test_gart();
    test_cmd();
    printf("amdgpu core tests: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
