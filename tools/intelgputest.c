/* Host checks for the Intel Gen9 driver stages. PCI config space, MMIO,
 * GGTT/GMADR memory, kernel allocators and the timer are mocked; no GPU, VM
 * or privileged instruction is needed. */
#include "kernel.h"
#include "devmgr.h"
#include "bootinfo.h"
#include "intelgpu.h"
#include "intelgpu_internal.h"

int printf(const char *, ...);
int vsnprintf(char *, size_t, const char *, va_list);
void *malloc(size_t);
void free(void *);
void *mmap(void *, size_t, int, int, int, long);
int memcmp(const void *, const void *, size_t);

#define TEST_FW_RENDER   0x0A278u
#define TEST_FW_ACK      0x00D84u
#define TEST_GTT_OFF     0x00800000u
#define TEST_MMIO_WORDS  (8u * 1024u * 1024u / 4u)
#define TEST_GTT_PTES    (1u << 20)
#define TEST_LOW_ARENA   (32u * 1024u * 1024u)

static uint32_t regs[TEST_MMIO_WORDS];
static uint32_t gtt_words[TEST_GTT_PTES * 2];
static uint32_t cfg[64];
static uint8_t *low_arena;
static size_t low_used;

static bool auto_ack, leave_ack, sticky_ack, dead_mmio, dead_display, gmadr_corrupt;
static uint32_t now;
static int map_calls, enable_calls, bar0_map_calls, bar2_map_calls;
static bool map_result, bar_io, bar2_io, bar2_map_ok;
static uint64_t bar_base, bar2_base, bar2_size;
static uint64_t mapped_phys;
static uint32_t mapped_phys_size;
static int reads_ack, writes_fw, reads_total, writes_total, bad_access, other_writes;
static int gtt_pte_writes, gtt_flush_writes, display_writes;
static int display_surf_writes, display_other_writes;
static int gfx_refresh_calls, cmd_flush_calls, cmd_invalidate_calls;
static bool display_auto_flip;
static bool modeset_auto;
static int gmadr_read_calls, gmadr_write_calls, gmadr_bad;
static bool cmd_sim_auto, cmd_sim_fail_once, cmd_reset_fail, cmd_gdrst_fail;
static bool cmd_sim_ctx_ok, cmd_sim_wabb_ok, cmd_sim_csb_ok, cmd_sim_exec_ok, cmd_sim_mocs_ok;
static uint32_t cmd_sim_exec_marker, cmd_sim_exec_first;
static int sim_elsp_writes, sim_elsp_count, sim_submissions;
static uint32_t sim_elsp[4];
static uint32_t max_read_off, max_write_off;
static char logs[8][512];
static int log_calls;
static uint32_t *display_fb;
static int checks, failures;

bootinfo_t bootinfo;
fb_info_t fb_info;
bool boot_safe_mode;

static void check(const char *name, bool good) {
    checks++;
    if (!good) { printf("FAIL %s\n", name); failures++; }
}

static void reset(void) {
    memset(regs, 0, sizeof regs);
    memset(gtt_words, 0, sizeof gtt_words);
    memset(cfg, 0, sizeof cfg);
    memset(&bootinfo, 0, sizeof bootinfo);
    auto_ack = true; leave_ack = false; sticky_ack = false;
    dead_mmio = false; dead_display = false; gmadr_corrupt = false; now = 0;
    map_calls = enable_calls = bar0_map_calls = bar2_map_calls = 0;
    map_result = true; bar_io = bar2_io = false; bar2_map_ok = true;
    bar_base = 0xE0000000ull;
    bar2_base = 0x2F0000000ull; bar2_size = 256ull * 1024 * 1024;
    mapped_phys = 0; mapped_phys_size = 0;
    reads_ack = writes_fw = reads_total = writes_total = bad_access = other_writes = 0;
    gtt_pte_writes = gtt_flush_writes = display_writes = 0;
    display_surf_writes = display_other_writes = 0; gfx_refresh_calls = 0;
    display_auto_flip = false;
    modeset_auto = false;
    gmadr_read_calls = gmadr_write_calls = gmadr_bad = 0;
    cmd_flush_calls = cmd_invalidate_calls = 0;
    cmd_sim_auto = true; cmd_sim_fail_once = false; cmd_reset_fail = false; cmd_gdrst_fail = false;
    cmd_sim_ctx_ok = cmd_sim_wabb_ok = cmd_sim_csb_ok = cmd_sim_exec_ok = false;
    cmd_sim_mocs_ok = false;
    cmd_sim_exec_marker = cmd_sim_exec_first = 0;
    sim_elsp_writes = sim_elsp_count = sim_submissions = 0;
    memset(sim_elsp, 0, sizeof sim_elsp);
    regs[0x9120 / 4] = 0x02800000u;   /* typical SKL GT2: 1 slice, 3 subslices, 8 EU/ss */
    regs[0x9134 / 4] = 0; regs[0x9138 / 4] = 0; regs[0x913C / 4] = 0;
    max_read_off = max_write_off = 0; log_calls = 0;
    memset(logs, 0, sizeof logs);
    low_used = 0;
    cfg[1] = 0x00000006u;                        /* memory + bus master */
    cfg[4] = (uint32_t)(bar_base | 4u);          /* BAR0 64-bit memory */
    cfg[5] = (uint32_t)(bar_base >> 32);
    cfg[6] = (uint32_t)(bar2_base | 0xCu);       /* BAR2 64-bit prefetchable */
    cfg[7] = (uint32_t)(bar2_base >> 32);
    cfg[20] = 0xC0u;                             /* 0x50: GGMS=3 -> 8 MiB PTEs / 4 GiB */
    regs[0x2030 / 4] = 0x00000140;   /* RCS ring tail */
    regs[0x2034 / 4] = 0x00000120;   /* head */
    regs[0x2038 / 4] = 0x10000000;   /* start */
    regs[0x203C / 4] = 0x00003001;   /* ctl: 4 pages, valid */
    regs[0x209C / 4] = 0x01000000;
    regs[0x229C / 4] = 0x00008000;
}

static void set_active_plane(void) {
    /* Firmware-style linear 1920x1080 XRGB8888 primary plane on pipe A at
     * GGTT 0x00400000, with the decrypt bit set; other planes/cursors off. */
    const uint32_t base = 0x00400000u, pitch = 1920u * 4u, w = 1920, h = 1080;
    regs[0x70180 / 4] = 0x84000000u;             /* enable, format 4 (XRGB8888), linear */
    regs[0x70188 / 4] = (pitch / 64u) & 0xFFFu;
    regs[0x70190 / 4] = ((h - 1u) << 16) | (w - 1u);
    regs[0x7019C / 4] = base | 4u;
    regs[0x701AC / 4] = base;
}
static void prepare_display(void) {
    const uint32_t w = 1920, h = 1080, pitch = w * 4u;
    set_active_plane();
    regs[0x70008 / 4] = 0xC0000000u;             /* TRANSCONF: enabled + state enabled */
    regs[0x6001C / 4] = ((h - 1u) << 16) | (w - 1u); /* PIPESRC */
    regs[0x45400 / 4] = 0x30000000u;             /* PW1 state + request */
    regs[0x45008 / 4] = 0x40000000u;             /* DBUF power state */
    if (!display_fb) display_fb = (uint32_t *)malloc((size_t)pitch * h);
    if (display_fb) for (uint32_t i = 0; i < w * h; i++) display_fb[i] = 0xFF336699u ^ (i * 0x10203u);
    memset(&fb_info, 0, sizeof fb_info);
    fb_info.width = w; fb_info.height = h; fb_info.pitch = pitch; fb_info.bpp = 32;
    fb_info.red_pos = 16; fb_info.red_bits = 8; fb_info.green_pos = 8; fb_info.green_bits = 8;
    fb_info.blue_pos = 0; fb_info.blue_bits = 8;
    fb_info.physical = 0xF0000000ull;
    fb_info.addr = (uintptr_t)display_fb;
    gtt_words[(0x00400000u >> 12) * 2] = 0x12345001u; /* firmware framebuffer PTE */
}

uint32_t timer_ticks(void) { return now++; }
void klog(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    if (log_calls < (int)ARRAY_LEN(logs)) vsnprintf(logs[log_calls], sizeof logs[log_calls], fmt, ap);
    va_end(ap);
    log_calls++;
}
void gfx_refresh_framebuffer(void) { gfx_refresh_calls++; }
void intelgpu_test_cmd_flush(void) { cmd_flush_calls++; }
void intelgpu_test_cmd_invalidate(void) { cmd_invalidate_calls++; }
void pci_enable(const pci_dev_t *p, bool io, bool mem) {
    (void)p; (void)io; (void)mem;
    enable_calls++;
}
uint32_t pci_cfg_read(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    (void)bus; (void)dev; (void)fn;
    if ((off & 3u) || off > 0xFCu) return 0;
    return cfg[off / 4];
}
void pci_cfg_write(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t v) {
    (void)bus; (void)dev; (void)fn;
    if ((off & 3u) || off > 0xFCu) return;
    /* Simulate BAR2 sizing while memory decode is disabled. */
    if (off == 0x18 && v == 0xFFFFFFFFu) {
        uint64_t mask = ~(bar2_size - 1ull);
        cfg[6] = (uint32_t)mask & ~0xFu;
        return;
    }
    if (off == 0x1C && v == 0xFFFFFFFFu) {
        uint64_t mask = ~(bar2_size - 1ull);
        cfg[7] = (uint32_t)(mask >> 32);
        return;
    }
    cfg[off / 4] = v;
}
uint64_t pci_bar64(const pci_dev_t *p, int i, bool *is_io) {
    (void)p;
    if (is_io) *is_io = (i == 2) ? bar2_io : bar_io;
    if (i == 0) return bar_base;
    if (i == 2) return bar2_base;
    return 0;
}
uintptr_t paging_map_mmio(uint64_t physical, uint32_t size) {
    map_calls++;
    mapped_phys = physical; mapped_phys_size = size;
    if (physical == bar2_base) {
        bar2_map_calls++;
        return (bar2_map_ok && map_result) ? (uintptr_t)0x100000 : 0;
    }
    if (physical == bar_base) {
        bar0_map_calls++;
        return map_result ? (uintptr_t)0x2000 : 0;
    }
    return map_result ? (uintptr_t)0x1000 : 0;
}

/* 32-bit host allocations mapped below 4 GiB so they are valid Gen9 GGTT
 * physical pages, exactly like kmalloc_aligned_low() in the kernel. */
void *kmalloc_aligned_low(size_t n, size_t align) {
    if (align < 0x1000) align = 0x1000;
    if (!low_arena) {
        void *p = mmap(NULL, TEST_LOW_ARENA, 3, 0x02 | 0x20 | 0x40, -1, 0);
        if (p == (void *)-1) return NULL;
        low_arena = (uint8_t *)p;
    }
    low_used = (low_used + align - 1) & ~(align - 1);
    if (low_used + n > TEST_LOW_ARENA) return NULL;
    void *p = low_arena + low_used;
    low_used += (n + 0xFFF) & ~0xFFFu;
    return p;
}
void kfree_aligned(void *p) { (void)p; }
void *kmalloc(size_t n) { return malloc(n); }
void kfree(void *p) { free(p); }

uint32_t intelgpu_test_mmio_read(uint32_t off) {
    reads_total++;
    if (off > max_read_off) max_read_off = off;
    if (off & 3u) { bad_access++; return 0xFFFFFFFFu; }
    if (off < TEST_GTT_OFF) {
        if (dead_mmio) return 0xFFFFFFFFu;
        if (dead_display && off >= 0x60000u && off < 0x80000u) return 0xFFFFFFFFu;
        if (off == TEST_FW_ACK) reads_ack++;
        return regs[off / 4];
    }
    if (off < 0x01000000u) {
        if (dead_mmio) return 0xFFFFFFFFu;
        return gtt_words[(off - TEST_GTT_OFF) / 4];
    }
    bad_access++;
    return 0xFFFFFFFFu;
}
static uint64_t fake_pte(uint32_t va);

static void sim_elsp_submit(uint32_t ccid) {
    uint32_t ctx_ggtt = sim_elsp[3] & 0xFFFFF000u;
    uint64_t cpte = fake_pte(ctx_ggtt);
    if (!(cpte & 1u)) { cmd_sim_ctx_ok = false; sim_submissions++; return; }
    uint8_t *cp = (uint8_t *)(uintptr_t)(cpte & ~0xFFFull);
    uint8_t *p = cp + 0x1000;
    bool ok = (sim_elsp[2] == ccid) && ((sim_elsp[3] & 0xFFFu) == 0x10Du);
    if (*(uint32_t *)(p + 0x004) != 0x1100101Bu) ok = false;
    if (*(uint32_t *)(p + 0x008) != 0x2244u || *(uint32_t *)(p + 0x00C) != 0x000F0009u) ok = false;
    if (*(uint32_t *)(p + 0x018) != 0x2030u || *(uint32_t *)(p + 0x01C) != 0x18u) ok = false;
    if (*(uint32_t *)(p + 0x020) != 0x2038u || *(uint32_t *)(p + 0x028) != 0x203Cu || *(uint32_t *)(p + 0x02C) != 0x3001u) ok = false;
    uint32_t ring_ggtt = *(uint32_t *)(p + 0x024);
    if (*(uint32_t *)(p + 0x068) != 0x21C4u || *(uint32_t *)(p + 0x070) != 0x21C8u || *(uint32_t *)(p + 0x074) != 0x980u) ok = false;
    uint32_t wabb = *(uint32_t *)(p + 0x06C);
    if ((wabb & 0xFFFu) != 3u) ok = false;
    if (*(uint32_t *)(p + 0x10C) != 0x80000088u) ok = false;
    /* Canonical Gen9 page-1 MOCS/L3CC context block. */
    bool mocs_ok = true;
    if (*(uint32_t *)(p + 0x600) != 0u || *(uint32_t *)(p + 0x604) != 0x1100108Bu) mocs_ok = false;
    if (*(uint32_t *)(p + 0x608) != 0xC800u || *(uint32_t *)(p + 0x60C) != 0x00000009u) mocs_ok = false;
    if (*(uint32_t *)(p + 0x610) != 0xC804u || *(uint32_t *)(p + 0x614) != 0x00000030u) mocs_ok = false;
    if (*(uint32_t *)(p + 0x618) != 0xC808u || *(uint32_t *)(p + 0x61C) != 0x0000003Bu) mocs_ok = false;
    if (*(uint32_t *)(p + 0x620) != 0xC80Cu || *(uint32_t *)(p + 0x624) != 0x00000030u) mocs_ok = false;
    if (*(uint32_t *)(p + 0x608 + 63u * 8u) != 0xC8FCu ||
        *(uint32_t *)(p + 0x60C + 63u * 8u) != 0x00000037u) mocs_ok = false;
    if (*(uint32_t *)(p + 0x808) != 0x4DE0u || *(uint32_t *)(p + 0x80C) != 0u ||
        *(uint32_t *)(p + 0x830) != 0x4DF4u || *(uint32_t *)(p + 0x834) != 0u) mocs_ok = false;
    if (*(uint32_t *)(p + 0x850) != 0u || *(uint32_t *)(p + 0x854) != 0x1100103Fu) mocs_ok = false;
    if (*(uint32_t *)(p + 0x858) != 0xB020u || *(uint32_t *)(p + 0x85C) != 0x00300010u) mocs_ok = false;
    if (*(uint32_t *)(p + 0x860) != 0xB024u || *(uint32_t *)(p + 0x864) != 0x00300030u) mocs_ok = false;
    if (*(uint32_t *)(p + 0x858 + 31u * 8u) != 0xB09Cu ||
        *(uint32_t *)(p + 0x85C + 31u * 8u) != 0x00100030u) mocs_ok = false;
    if (*(uint32_t *)(p + 0x980) != 0x05000000u) mocs_ok = false;
    cmd_sim_mocs_ok = mocs_ok;
    if (!mocs_ok) ok = false;
    uint32_t pdlo = *(uint32_t *)(p + 0x09C);
    if (!pdlo) ok = false;
    for (int i = 0; i < 4; i++)
        if (*(uint32_t *)(p + 0x09C + i * 0x10) != pdlo || *(uint32_t *)(p + 0x094 + i * 0x10) != 0) ok = false;
    uint64_t wpte = fake_pte(wabb & 0xFFFFF000u);
    bool wok = (wpte & 1u) && ((wabb & 0xFFFFF000u) != 0);
    if (wok) {
        uint32_t *wb = (uint32_t *)(uintptr_t)(wpte & ~0xFFFull);
        if (wb[0] != 0x04000000u || wb[32] != 0x04000001u || wb[47] != 0) wok = false;
        if (wb[3] != ((wabb & 0xFFFFF000u) | 0x800u) || wb[16] != wb[3]) wok = false;
    }
    cmd_sim_wabb_ok = wok;
    uint64_t rpte = fake_pte(ring_ggtt & 0xFFFFF000u);
    bool rok = (rpte & 1u) && (ring_ggtt != 0) && ((ring_ggtt & 0xFFFu) == 0);
    uint32_t batch_ggtt = 0;
    if (rok) {
        uint32_t *rp = (uint32_t *)(uintptr_t)(rpte & ~0xFFFull);
        if (rp[0] != 0x04000001u || rp[1] != 0x18800001u || rp[4] != 0x04000000u || rp[5] != 0) rok = false;
        batch_ggtt = rp[2];
    }
    uint64_t bpte = fake_pte(batch_ggtt & 0xFFFFF000u);
    bool bok = (bpte & 1u) && batch_ggtt && ((batch_ggtt & 0xFFFu) == 0);
    if (bok) {
        uint8_t *bp = (uint8_t *)(uintptr_t)(bpte & ~0xFFFull);
        uint32_t *bw = (uint32_t *)bp;
        bool is_probe = bw[0] == 0x10400002u && bw[1] == batch_ggtt + 0x100u;
        if (is_probe) {
            if (bw[3] != 0x1234ABCDu) bok = false;
            if (bw[4] != 0x7A000004u || bw[5] != 0x00141021u) bok = false;
            if (bw[10] != 0x7A000004u || bw[11] != 0x01104080u || bw[12] != batch_ggtt + 0x108u || bw[14] != 0xC0FFEE01u) bok = false;
            if (bw[16] != 0x05000000u) bok = false;
            if (cmd_sim_auto && bok && !(cmd_sim_fail_once && sim_submissions == 0)) {
                *(uint32_t *)(bp + 0x100) = 0x1234ABCDu;
                *(uint32_t *)(bp + 0x108) = 0xC0FFEE01u;
                regs[0x2370 / 4] = (1u << 4) | (1u << 3);
                regs[0x2374 / 4] = ccid;
                regs[0x23A0 / 4] = (0xFFFFu << 16) | (5u << 8);
                cmd_sim_csb_ok = true;
            }
        } else {
            /* Persistent executor batch: caller words + PIPE_CONTROL fence + END. */
            bool eok = false; uint32_t marker = 0;
            uint32_t fence_va = batch_ggtt + 0x1F000u;
            uint32_t limit = 0x1F000u / 4u;
            for (uint32_t i = 0; i + 7u < limit; i++) {
                if (bw[i] == 0x7A000004u && bw[i + 1] == 0x01104080u &&
                    bw[i + 2] == fence_va && bw[i + 3] == 0 && bw[i + 6] == 0x05000000u) {
                    eok = true; marker = bw[i + 4]; break;
                }
            }
            bok = eok;
            if (eok) {
                cmd_sim_exec_ok = true; cmd_sim_exec_marker = marker; cmd_sim_exec_first = bw[0];
                if (cmd_sim_auto && !(cmd_sim_fail_once && sim_submissions == 0)) {
                    *(uint32_t *)(bp + 0x1F000) = marker;
                    regs[0x2370 / 4] = (1u << 4) | (1u << 3);
                    regs[0x2374 / 4] = ccid;
                    regs[0x23A0 / 4] = (0xFFFFu << 16) | (5u << 8);
                    cmd_sim_csb_ok = true;
                }
            } else {
                cmd_sim_exec_ok = false;
            }
        }
    }
    cmd_sim_ctx_ok = ok && wok && rok && bok;
    sim_submissions++;
}

void intelgpu_test_mmio_write(uint32_t off, uint32_t value) {
    writes_total++;
    if (off > max_write_off) max_write_off = off;
    if (off & 3u) { bad_access++; return; }
    if (off < TEST_GTT_OFF) {
        if (dead_mmio) return;
        if (off >= 0x60000u && off < 0x80000u) {
            display_writes++;
            if (off == 0x7019Cu) { display_surf_writes++; if (display_auto_flip) regs[0x701AC / 4] = value & 0xFFFFF000u; }
            else display_other_writes++;
        }
        if (off == 0x101008u) { gtt_flush_writes++; regs[off / 4] = value; return; }
        if (off != TEST_FW_RENDER) other_writes++;
        regs[off / 4] = value;
        if (modeset_auto) {
            if (off >= 0x60408u && off <= 0x62408u && (off & 0xFFFu) == 0x408u)
                regs[off / 4] = (value & 0x80000000u) ? (value | 0x40000000u) : (value & ~0x40000000u);
            if (off == 0x70180u && (value & 0x80000000u)) {
                uint32_t surf = regs[0x7019C / 4] & 0xFFFFF000u;
                if (surf) regs[0x701AC / 4] = surf;
            }
        }
        if (off == TEST_FW_RENDER) {
            writes_fw++;
            if (value & 1) { if (auto_ack) regs[TEST_FW_ACK / 4] = 1; }
            else if (!leave_ack && !sticky_ack) regs[TEST_FW_ACK / 4] = 0;
        } else if (off == 0x2230u) {
            sim_elsp[sim_elsp_count & 3] = value; sim_elsp_count++; sim_elsp_writes++;
            if ((sim_elsp_count & 3) == 0 && (sim_elsp[3] & 1u)) sim_elsp_submit(sim_elsp[2]);
        } else if (off == 0x209Cu) {
            if (value == 0x01000100u) regs[off / 4] = value | (1u << 9);
            else if (value == 0x01000000u) regs[off / 4] = value & ~(1u << 8);
        } else if (off == 0x20D0u) {
            if (value == 0x00010001u) regs[off / 4] = cmd_reset_fail ? 0x00010001u : 2u;
            else if (value == 0x00040004u) regs[off / 4] = cmd_reset_fail ? 0u : 4u;
            else if (value == 0x00010000u) regs[off / 4] = 0;
        } else if (off == 0x941Cu) {
            if (value & 2u) { if (!cmd_gdrst_fail) regs[off / 4] = 0; }
        }
        return;
    }
    if (off < 0x01000000u) {
        gtt_words[(off - TEST_GTT_OFF) / 4] = value;
        if ((off & 4u) == 0) gtt_pte_writes++;
        return;
    }
    bad_access++;
}

static uint64_t fake_pte(uint32_t va) {
    uint32_t idx = va >> 12;
    if (idx >= TEST_GTT_PTES) return 0;
    return ((uint64_t)gtt_words[idx * 2 + 1] << 32) | gtt_words[idx * 2];
}
uint32_t intelgpu_test_gmadr_read(uint32_t va, uint32_t off) {
    gmadr_read_calls++;
    if (va >= 16u * 1024u * 1024u) { gmadr_bad++; return 0xFFFFFFFFu; }
    uint64_t pte = fake_pte(va);
    if (!(pte & 1)) { gmadr_bad++; return 0xDEADBEEFu; }
    if (gmadr_corrupt) return 0xBAD0BAD0u;
    uint64_t pa = (pte & ~0xFFFull) + (va & 0xFFFu) + off;
    return *(volatile uint32_t *)(uintptr_t)pa;
}
void intelgpu_test_gmadr_write(uint32_t va, uint32_t off, uint32_t value) {
    gmadr_write_calls++;
    if (va >= 16u * 1024u * 1024u) { gmadr_bad++; return; }
    uint64_t pte = fake_pte(va);
    if (!(pte & 1)) { gmadr_bad++; return; }
    uint64_t pa = (pte & ~0xFFFull) + (va & 0xFFFu) + off;
    *(volatile uint32_t *)(uintptr_t)pa = value;
}

static pci_dev_t dev(uint16_t vendor, uint16_t device, uint8_t cls) {
    pci_dev_t p = { 0 };
    p.bus = 0; p.dev = 2; p.fn = 0; p.vendor = vendor; p.device = device; p.cls = cls;
    return p;
}

static void match_tests(void) {
    static const uint16_t supported[] = {
        0x1916, 0x1902, 0x193B, 0x5902, 0x5916, 0x593B, 0x3E92, 0x3E9B, 0x3EA5, 0x87CA,
        0x9BC8, 0x9B41, 0x0A84, 0x5A85, 0x3184, 0x3185
    };
    bool all = true;
    for (size_t i = 0; i < ARRAY_LEN(supported); i++) {
        pci_dev_t p = dev(0x8086, supported[i], 0x03);
        if (!intelgpu_match(&p)) all = false;
    }
    check("known Gen9 integrated GPU IDs match", all);
    pci_dev_t p = dev(0x8086, 0x8A5A, 0x03);
    check("Ice Lake (Gen11) is not claimed as Gen9", !intelgpu_match(&p));
    p = dev(0x8086, 0x5A40, 0x03);
    check("Cannon Lake (Gen10) is not claimed as Gen9", !intelgpu_match(&p));
    p = dev(0x8086, 0x1234, 0x03);
    check("unknown Intel display ID is rejected", !intelgpu_match(&p));
    p = dev(0x10DE, 0x1916, 0x03);
    check("same device ID from another vendor is rejected", !intelgpu_match(&p));
    p = dev(0x8086, 0x1916, 0x02);
    check("non-display Intel function is rejected", !intelgpu_match(&p));
    check("null PCI device is rejected", !intelgpu_match(NULL));
}

static void probe_tests(void) {
    pci_dev_t p = dev(0x8086, 0x1916, 0x03);

    reset();
    bar_base = 0x2E0000000ull;   /* 64-bit BAR above 4 GiB */
    cfg[4] = (uint32_t)(bar_base | 4u); cfg[5] = (uint32_t)(bar_base >> 32);
    check("Gen9 Skylake probe succeeds", intelgpu_probe(&p));
    check("probe enables memory decode and maps the full 16 MiB BAR0",
          enable_calls == 1 && bar0_map_calls == 1 && mapped_phys == bar_base && mapped_phys_size == 16u * 1024u * 1024u);
    check("probe requests and releases render forcewake",
          writes_fw == 2 && regs[TEST_FW_RENDER / 4] == 0 && reads_ack > 0);
    check("probe reports the detected model", !strcmp(intelgpu_name(), "Intel Skylake GT2") &&
          intelgpu_available() && strstr(intelgpu_status(), "render forcewake OK"));
    check("probe keeps firmware scanout and CPU rendering", strstr(intelgpu_status(), "firmware scanout and CPU rendering remain active") != NULL);
    check("probe logs the register readback", log_calls == 2 && strstr(logs[0], "8086:1916") &&
          strstr(logs[0], "render forcewake ack=00000001") && strstr(logs[1], "CPU 3D fallback active"));
    check("probe only touches MMIO below the GTT half",
          bad_access == 0 && other_writes == 0 && display_writes == 0 && gtt_pte_writes == 0 &&
          gtt_flush_writes == 0 && max_write_off == TEST_FW_RENDER && max_read_off < TEST_GTT_OFF);
    {
        char diag[640];
        intelgpu_diagnostics(diag, sizeof diag);
        check("diagnostics include adapter, BAR and ring readback",
              strstr(diag, "8086:1916") && strstr(diag, "GTTMMADR mapped") &&
              strstr(diag, "ctl=00003001") && strstr(diag, "start=10000000") &&
              strstr(diag, "head=00000120") && strstr(diag, "tail=00000140") &&
              strstr(diag, "render forcewake OK") && strstr(diag, "Intel GTT:"));
    }

    reset();
    auto_ack = false;
    check("missing forcewake ack fails with a bounded timeout", !intelgpu_probe(&p) && !intelgpu_available());
    check("forcewake timeout clears its own request", writes_fw == 2 && regs[TEST_FW_RENDER / 4] == 0 &&
          bad_access == 0 && other_writes == 0 && now > 0 && now < 500);
    check("timeout status names the forcewake failure", strstr(intelgpu_status(), "render forcewake timed out") != NULL);

    reset();
    regs[TEST_FW_ACK / 4] = 1;
    sticky_ack = true;
    check("stale forcewake ack is not trusted", !intelgpu_probe(&p) && writes_fw == 0 && now > 0 && now < 500);
    check("stale ack status is explicit", strstr(intelgpu_status(), "ack did not clear") != NULL);

    reset();
    leave_ack = true;
    check("unreleased forcewake fails the health check", !intelgpu_probe(&p) && !intelgpu_available());
    check("release timeout is reported after reading diagnostics", writes_fw == 2 &&
          strstr(intelgpu_status(), "after release") != NULL && now > 0 && now < 800);

    reset();
    dead_mmio = true;
    uint32_t before = now;
    check("dead MMIO (all ones) fails immediately", !intelgpu_probe(&p) && writes_fw == 0 && now - before < 10);
    check("dead MMIO status is explicit", strstr(intelgpu_status(), "MMIO did not respond") != NULL);

    reset();
    bar_io = true;
    check("I/O BAR0 is rejected before mapping", !intelgpu_probe(&p) && enable_calls == 0 && map_calls == 0 && writes_fw == 0);
    reset();
    bar_base = 0;
    check("missing BAR0 is rejected", !intelgpu_probe(&p) && enable_calls == 0 && map_calls == 0);
    reset();
    map_result = false;
    check("unmappable BAR0 fails without touching forcewake", !intelgpu_probe(&p) && enable_calls == 1 &&
          bar0_map_calls == 1 && writes_fw == 0 && strstr(intelgpu_status(), "cannot map") != NULL);

    reset();
    bootinfo.cmdline = "intelgpu=off";
    check("intelgpu=off declines the device", !intelgpu_probe(&p) && map_calls == 0 && enable_calls == 0 &&
          strstr(intelgpu_status(), "intelgpu=off") != NULL);

    reset();
    pci_dev_t unknown = dev(0x8086, 0x8A5A, 0x03);
    check("unsupported Intel GPU is not probed", !intelgpu_probe(&unknown) && enable_calls == 0 &&
          map_calls == 0 && writes_fw == 0 && strstr(intelgpu_status(), "not a supported Gen9") != NULL);
    reset();
    pci_dev_t nv = dev(0x10DE, 0x1916, 0x03);
    check("non-Intel vendor probe is rejected", !intelgpu_probe(&nv) && map_calls == 0 &&
          strstr(intelgpu_status(), "not an Intel") != NULL);
    reset();
    check("null probe is rejected", !intelgpu_probe(NULL) && map_calls == 0 &&
          strstr(intelgpu_status(), "no PCI device") != NULL);

    static const struct { uint16_t id; const char *name; } names[] = {
        { 0x1902, "Intel Skylake GT1" }, { 0x5916, "Intel Kaby Lake GT2" },
        { 0x3E9B, "Intel Coffee Lake GT2" }, { 0x3EA5, "Intel Coffee Lake GT3" },
        { 0x3EA0, "Intel Whiskey Lake GT2" }, { 0x9BCC, "Intel Comet Lake GT2" },
        { 0x3185, "Intel Gemini Lake GT1" }, { 0x5A84, "Intel Apollo Lake GT1.5" }
    };
    for (size_t i = 0; i < ARRAY_LEN(names); i++) {
        reset();
        pci_dev_t q = dev(0x8086, names[i].id, 0x03);
        check("family lookup names the model", intelgpu_probe(&q) && !strcmp(intelgpu_name(), names[i].name));
    }
}

/* Stage-1 base probe (no GGTT stage) establishes detected PCI/mmio state. */
static void prime(const pci_dev_t *p) {
    reset();
    bootinfo.cmdline = NULL;
    (void)intelgpu_probe(p);
}
static bool any_gtt_pte_present(void) {
    for (uint32_t i = 0; i < TEST_GTT_PTES; i++) if (gtt_words[i * 2] & 1u) return true;
    return false;
}

static void gtt_tests(void) {
    pci_dev_t p = dev(0x8086, 0x1916, 0x03);
    char diag[1024];

    /* Geometry + BAR2 sizing + display reservations, no PTE writes. */
    prime(&p);
    set_active_plane();
    gtt_words[(0x00400000u >> 12) * 2] = 0x12345001u;
    check("GTT probe accepts 4 GiB GGTT, sizes 64-bit BAR2 and reserves display",
          intelgpu_gtt_probe(&p) && strstr(intelgpu_gtt_status(), "4096 MiB GGTT") &&
          strstr(intelgpu_gtt_status(), "display ranges reserved") && bar2_map_calls == 1 &&
          display_writes == 0 && gtt_pte_writes == 0);
    check("GTT probe did not alter the firmware PTE", gtt_words[(0x00400000u >> 12) * 2] == 0x12345001u);

    /* PTE + GMADR self-test on a fresh zero low page; cleanup restores zero. */
    check("GTT self-test passes and restores its PTE", intelgpu_gtt_selftest() &&
          strstr(intelgpu_gtt_status(), "PASSED") && gmadr_read_calls >= 2 && gmadr_write_calls >= 2 &&
          gmadr_bad == 0 && gtt_words[(0x00400000u >> 12) * 2] == 0x12345001u);
    uint32_t present_after = 0;
    for (uint32_t i = 0; i < TEST_GTT_PTES; i++) if (gtt_words[i * 2] & 1u) present_after++;
    check("GTT self-test leaves exactly the firmware PTE present", present_after == 1 &&
          gtt_flush_writes >= 2 && display_writes == 0);

    /* Allocator: contiguous zero run, PTE format/readback, no firmware touch. */
    intelgpu_gtt_obj_t obj;
    check("GTT alloc maps low aligned RAM with present PTEs",
          intelgpu_gtt_alloc(&obj, 8192, 256u * 1024u) && obj.mapped && obj.pages == 2 &&
          (obj.ggtt_va % (256u * 1024u)) == 0 && obj.ggtt_va >= 0x00100000u &&
          !(obj.ggtt_va < 0x00400000u + 8u * 1024u * 1024u && obj.ggtt_va + 8192u > 0x00400000u) &&
          intelgpu_gtt_read_pte(obj.ggtt_va >> 12) == ((obj.phys & ~0xFFFull) | 1ull) &&
          intelgpu_gtt_read_pte((obj.ggtt_va >> 12) + 1u) == (((obj.phys + 4096u) & ~0xFFFull) | 1ull) &&
          gtt_words[(0x00400000u >> 12) * 2] == 0x12345001u);
    uint32_t released_va = obj.ggtt_va, released_pages = obj.pages;
    intelgpu_gtt_free(&obj);
    check("GTT free clears only its PTEs and preserves firmware",
          intelgpu_gtt_read_pte(released_va >> 12) == 0 &&
          intelgpu_gtt_read_pte((released_va + 4096u) >> 12) == 0 &&
          gtt_words[(0x00400000u >> 12) * 2] == 0x12345001u && released_pages == 2);

    /* Nonzero PTEs near the allocator's top are skipped atomically. */
    prime(&p);
    set_active_plane();
    uint32_t top_index = (uint32_t)((256u * 1024u * 1024u) >> 12);
    for (uint32_t i = top_index - 8; i < top_index; i++) gtt_words[i * 2] = 0x20000001u + i * 0x1000u;
    check("GTT probe with occupied top still works", intelgpu_gtt_probe(&p));
    {
        intelgpu_gtt_obj_t o2;
        bool ok = intelgpu_gtt_alloc(&o2, 4096, 4096);
        check("GTT allocator skips nonzero PTEs", ok && (o2.ggtt_va >> 12) < top_index - 8);
        if (ok) intelgpu_gtt_free(&o2);
    }

    /* Geometry variants. */
    prime(&p);
    cfg[20] = 0x80u;   /* GGMS=2 -> 4 MiB PTEs / 2 GiB */
    check("GTT geometry follows PCI GGC GGMS=2", intelgpu_gtt_probe(&p) &&
          strstr(intelgpu_gtt_status(), "2048 MiB GGTT"));
    prime(&p);
    cfg[20] = 0x00u;
    check("GTT geometry rejects GGMS=0", !intelgpu_gtt_probe(&p) &&
          strstr(intelgpu_gtt_status(), "GGMS=0"));

    /* Fail-closed paths. */
    prime(&p);
    bar2_io = true;
    check("GTT probe rejects I/O or missing GMADR", !intelgpu_gtt_probe(&p) &&
          strstr(intelgpu_gtt_status(), "GMADR") && gtt_pte_writes == 0);
    prime(&p);
    bar2_base = 0;
    check("GTT probe rejects zero BAR2", !intelgpu_gtt_probe(&p));
    prime(&p);
    dead_display = true;
    check("GTT probe fails closed on unreadable display registers", !intelgpu_gtt_probe(&p) &&
          strstr(intelgpu_gtt_status(), "unreadable") && gtt_pte_writes == 0);

    /* Self-test failure paths still restore/never leak a PTE. */
    prime(&p);
    check("GTT probe for failure test", intelgpu_gtt_probe(&p));
    gmadr_corrupt = true;
    uint32_t pte_before = gtt_pte_writes;
    check("GTT self-test reports GMADR mismatch", !intelgpu_gtt_selftest() &&
          strstr(intelgpu_gtt_status(), "FAILED") && !any_gtt_pte_present());
    check("GTT self-test failure still writes flush cleanup", gtt_pte_writes > pte_before && gtt_flush_writes > 0);

    prime(&p);
    check("GTT probe for full-window test", intelgpu_gtt_probe(&p));
    for (uint32_t i = 0x100u; i < 0x1000u; i++) gtt_words[i * 2] = 0x20000001u;  /* fill 1..16 MiB */
    uint32_t writes_pri = gtt_pte_writes;
    check("GTT self-test fails cleanly when the low window is full", !intelgpu_gtt_selftest() &&
          strstr(intelgpu_gtt_status(), "no free low GGTT page") && gtt_pte_writes == writes_pri);

    /* Boot option integration: intelgpu=gtt runs stage 2 after stage 1. */
    reset();
    bootinfo.cmdline = "intelgpu=gtt";
    bootinfo.is_efi = true;
    fb_info.width = 1024; fb_info.height = 768; fb_info.pitch = 4096; fb_info.bpp = 32;
    set_active_plane();
    check("intelgpu=gtt option runs GTT probe and self-test", intelgpu_probe(&p) &&
          log_calls == 2 && strstr(logs[1], "GTT") && strstr(logs[1], "selftest passed") &&
          gmadr_read_calls > 0 && !any_gtt_pte_present());
    intelgpu_diagnostics(diag, sizeof diag);
    check("diagnostics append GTT stage status", strstr(diag, "Intel GTT:") &&
          strstr(diag, "selftest=passed") && strstr(diag, "owned objects=0"));
}

static void display_tests(void) {
    pci_dev_t p = dev(0x8086, 0x1916, 0x03);
    char diag[1536];

    prime(&p); prepare_display();
    check("display probe accepts linear 1080p XRGB primary plane",
          intelgpu_display_probe() && strstr(intelgpu_display_status(), "flip-capable") &&
          display_writes == 0 && display_surf_writes == 0);
    intelgpu_display_diagnostics(diag, sizeof diag);
    check("display diagnostics report pipe/plane and guards",
          strstr(diag, "pipe 0 plane 0") && strstr(diag, "ctl=84000000") &&
          strstr(diag, "flip-capable"));

    prime(&p); prepare_display(); regs[0x43208 / 4] = 0x80000000u;
    check("display rejects active FBC", !intelgpu_display_probe() && strstr(intelgpu_display_status(), "FBC"));
    prime(&p); prepare_display(); regs[0x60800 / 4] = 0x80000000u;
    check("display rejects active PSR", !intelgpu_display_probe() && strstr(intelgpu_display_status(), "PSR"));
    prime(&p); prepare_display(); regs[0x45400 / 4] = 0;
    check("display rejects PW1 off", !intelgpu_display_probe() && strstr(intelgpu_display_status(), "PW1"));
    prime(&p); prepare_display(); regs[0x45008 / 4] = 0;
    check("display rejects DBUF off", !intelgpu_display_probe() && strstr(intelgpu_display_status(), "DBUF"));
    prime(&p); prepare_display(); regs[0x70180 / 4] |= (1u << 10);
    check("display rejects tiled plane", !intelgpu_display_probe() && strstr(intelgpu_display_status(), "tiled"));
    prime(&p); prepare_display(); regs[0x701AC / 4] = 0x00500000u;
    check("display rejects a pending flip (SURF != SURFLIVE)",
          !intelgpu_display_probe() && strstr(intelgpu_display_status(), "differs from live"));
    prime(&p); prepare_display(); regs[0x701A4 / 4] = 1;
    check("display rejects non-zero plane offset", !intelgpu_display_probe() &&
          strstr(intelgpu_display_status(), "offset/position"));
    prime(&p); prepare_display(); regs[0x6001C / 4] = ((720u - 1u) << 16) | (1280u - 1u);
    check("display rejects plane/pipe scaling mismatch", !intelgpu_display_probe() &&
          strstr(intelgpu_display_status(), "pipe source"));
    prime(&p); prepare_display(); fb_info.red_pos = 0; fb_info.blue_pos = 16;
    check("display rejects channel-order/mask mismatch", !intelgpu_display_probe() &&
          strstr(intelgpu_display_status(), "channel order"));
    pci_dev_t lp = dev(0x8086, 0x3185, 0x03);
    prime(&lp); prepare_display();
    check("display flip path declines Gen9 LP", !intelgpu_display_probe() &&
          strstr(intelgpu_display_status(), "Gen9 LP"));

    /* End-to-end option path: stage 1 -> GTT self-test -> display probe/flip. */
    p = dev(0x8086, 0x1916, 0x03);
    reset(); bootinfo.cmdline = "intelgpu=display"; prepare_display(); display_auto_flip = true;
    check("intelgpu=display flips to a WRLD-owned GGTT framebuffer",
          intelgpu_probe(&p) && intelgpu_display_flip_active() && gfx_refresh_calls == 1);
    uint32_t new_surf = regs[0x7019C / 4], new_live = regs[0x701AC / 4];
    check("flip writes only PLANE_SURF and preserves the decrypt bit",
          display_writes == 1 && display_surf_writes == 1 && display_other_writes == 0 &&
          (new_surf & 4u) != 0 && (new_surf & 0xFFFFF000u) != 0x00400000u);
    check("flip latches SURFLIVE and hands the framebuffer to WRLD",
          (new_live & 0xFFFFF000u) == (new_surf & 0xFFFFF000u) &&
          fb_info.addr != (uintptr_t)display_fb && fb_info.physical != 0xF0000000ull &&
          !fb_info.write_combining && gfx_refresh_calls == 1);
    uint32_t new_base = new_surf & 0xFFFFF000u;
    check("new framebuffer is mapped in GGTT and firmware PTE is untouched",
          (fake_pte(new_base) & 1u) != 0 && (fake_pte(new_base) & ~0xFFFull) == (fb_info.physical & ~0xFFFull) &&
          gtt_words[(0x00400000u >> 12) * 2] == 0x12345001u);
    check("flip prefilled the new framebuffer with the current image",
          display_fb && memcmp((const void *)(uintptr_t)fb_info.addr, display_fb, 7680u * 1080u) == 0);
    intelgpu_diagnostics(diag, sizeof diag);
    check("diagnostics show flipped display and GTT ownership",
          strstr(diag, "flipped pipe A") && strstr(diag, "Intel GTT:") && strstr(diag, "Intel display:"));

    /* Flip timeout rollback, without a latched SURFLIVE. */
    reset(); prime(&p); prepare_display();
    check("display timeout setup gtt probe", intelgpu_gtt_probe(&p));
    check("display timeout setup gtt selftest", intelgpu_gtt_selftest());
    check("display timeout setup probe", intelgpu_display_probe());
    display_auto_flip = false; gfx_refresh_calls = 0;
    check("flip timeout rolls back to firmware scanout",
          !intelgpu_display_flip() && strstr(intelgpu_display_status(), "rolled back") &&
          (regs[0x7019C / 4] & 0xFFFFF000u) == 0x00400000u &&
          fb_info.addr == (uintptr_t)display_fb && gfx_refresh_calls == 0 &&
          display_surf_writes == 2 && display_other_writes == 0 &&
          gtt_words[(0x00400000u >> 12) * 2] == 0x12345001u && now > 0 && now < 1000);
    bool extra_present = false;
    for (uint32_t i = 0; i < TEST_GTT_PTES; i++)
        if (i != (0x00400000u >> 12) && (gtt_words[i * 2] & 1u)) extra_present = true;
    check("rollback frees the failed WRLD framebuffer mapping", !extra_present);

    /* Without a self-test flip is refused before any display write. */
    reset(); prime(&p); prepare_display();
    check("display no-selftest gtt probe", intelgpu_gtt_probe(&p));
    check("display no-selftest probe", intelgpu_display_probe());
    display_surf_writes = display_other_writes = 0;
    check("flip requires GTT self-test", !intelgpu_display_flip() &&
          strstr(intelgpu_display_status(), "GTT self-test") &&
          display_surf_writes == 0 && display_other_writes == 0);
}

static void cmd_tests(void) {
    pci_dev_t p = dev(0x8086, 0x1916, 0x03);
    char diag[2048];

    reset(); prime(&p); set_active_plane();
    check("cmd setup gtt probe", intelgpu_gtt_probe(&p));
    check("cmd setup gtt selftest", intelgpu_gtt_selftest());
    cmd_flush_calls = cmd_invalidate_calls = 0;
    check("RCS execlist probe passes", intelgpu_cmd_probe() && intelgpu_cmd_ready() && !intelgpu_cmd_wedged());
    check("RCS probe validated context/ring/WABB/batch and CSB",
          cmd_sim_ctx_ok && cmd_sim_wabb_ok && cmd_sim_csb_ok && cmd_sim_mocs_ok &&
          strstr(intelgpu_cmd_status(), "PASSED") && strstr(intelgpu_cmd_status(), "CSB done") &&
          intelgpu_cmd_rpcs() == 0x80000088u && sim_submissions == 1 && sim_elsp_writes == 4);
    check("RCS context programs canonical Gen9 MOCS/L3CC tables", cmd_sim_mocs_ok);
    check("RCS probe flushed pages, released forcewake and cleaned GTT",
          cmd_flush_calls > 0 && cmd_invalidate_calls > 0 && regs[TEST_FW_RENDER / 4] == 0 &&
          !any_gtt_pte_present());
    intelgpu_diagnostics(diag, sizeof diag);
    check("diagnostics append RCS and 3D status",
          strstr(diag, "Intel RCS:") && strstr(diag, "PASSED") &&
          strstr(diag, "Intel 3D:") && strstr(diag, "ccid="));

    reset(); prime(&p); set_active_plane();
    check("cmd retry setup", intelgpu_gtt_probe(&p) && intelgpu_gtt_selftest());
    cmd_sim_fail_once = true;
    check("RCS timeout resets and succeeds on retry",
          intelgpu_cmd_probe() && intelgpu_cmd_ready() && sim_submissions == 2 &&
          strstr(intelgpu_cmd_status(), "attempt 2") && regs[TEST_FW_RENDER / 4] == 0);
    check("retry cleanup leaves no PTEs", !any_gtt_pte_present());
    intelgpu_diagnostics(diag, sizeof diag);
    check("reset attempt reported in diagnostics", strstr(diag, "resets=1 ok=1") != NULL);

    reset(); prime(&p); set_active_plane();
    check("cmd wedge setup", intelgpu_gtt_probe(&p) && intelgpu_gtt_selftest());
    cmd_sim_auto = false; cmd_reset_fail = true;
    check("RCS reset failure wedges the engine",
          !intelgpu_cmd_probe() && intelgpu_cmd_wedged() && !intelgpu_cmd_ready() &&
          strstr(intelgpu_cmd_status(), "reset handshake failed") &&
          sim_submissions == 1 && sim_elsp_writes == 4 && any_gtt_pte_present() &&
          regs[TEST_FW_RENDER / 4] == 0 && now > 0 && now < 2000);

    reset(); prime(&p); set_active_plane();
    check("cmd gdrst setup", intelgpu_gtt_probe(&p) && intelgpu_gtt_selftest());
    cmd_sim_auto = false; cmd_gdrst_fail = true;
    check("RCS GDRST ack timeout wedges the engine",
          !intelgpu_cmd_probe() && intelgpu_cmd_wedged() &&
          strstr(intelgpu_cmd_status(), "reset handshake failed") && now < 2500);

    reset(); prime(&p); set_active_plane();
    check("cmd fuse setup", intelgpu_gtt_probe(&p) && intelgpu_gtt_selftest());
    regs[0x9120 / 4] = 0;
    check("RCS probe rejects invalid fuses before allocation",
          !intelgpu_cmd_probe() && !intelgpu_cmd_ready() &&
          strstr(intelgpu_cmd_status(), "fuses") && sim_elsp_writes == 0 &&
          !any_gtt_pte_present() && regs[TEST_FW_RENDER / 4] == 0);

    reset(); prime(&p); set_active_plane();
    check("cmd busy setup", intelgpu_gtt_probe(&p) && intelgpu_gtt_selftest());
    regs[0x2234 / 4] = (1u << 3);
    check("RCS probe refuses to queue behind an active execlist",
          !intelgpu_cmd_probe() && strstr(intelgpu_cmd_status(), "active execlist") &&
          sim_elsp_writes == 0 && regs[TEST_FW_RENDER / 4] == 0);

    reset(); prime(&p); set_active_plane();
    check("cmd selftest prerequisite gtt probe", intelgpu_gtt_probe(&p));
    check("RCS probe requires GTT self-test",
          !intelgpu_cmd_probe() && strstr(intelgpu_cmd_status(), "self-test") && sim_elsp_writes == 0);

    reset(); bootinfo.cmdline = "intelgpu=submit"; bootinfo.is_efi = true;
    check("intelgpu=submit option runs probe and RCS test",
          intelgpu_probe(&p) && intelgpu_cmd_ready() && sim_elsp_writes == 4 && cmd_sim_ctx_ok &&
          log_calls >= 3 && strstr(logs[2], "RCS execlist probe PASSED"));
    intelgpu_diagnostics(diag, sizeof diag);
    check("option diagnostics include GTT and RCS",
          strstr(diag, "selftest=passed") && strstr(diag, "Intel RCS:") && strstr(diag, "PASSED"));

    reset(); bootinfo.cmdline = "intelgpu=all"; prepare_display(); display_auto_flip = true;
    check("intelgpu=all runs GTT, RCS, display and reports 3D fallback",
          intelgpu_probe(&p) && intelgpu_cmd_ready() && intelgpu_display_flip_active() &&
          cmd_sim_ctx_ok && gfx_refresh_calls == 1 && display_surf_writes == 1 &&
          display_other_writes == 0 && regs[TEST_FW_RENDER / 4] == 0 &&
          log_calls >= 6 && strstr(logs[5], "Gen9 3D backend requested"));
    check("stage summary and device detail reflect combined stages",
          strstr(intelgpu_stage_summary(), "GTT self-test") &&
          strstr(intelgpu_stage_summary(), "RCS execlist probe") &&
          strstr(intelgpu_stage_summary(), "WRLD GGTT scanout") &&
          strstr(intelgpu_device_detail(), "RCS execlist probe passed") &&
          strstr(intelgpu_device_detail(), "CPU fallback"));

    /* Persistent executor: caller batch + appended fence, fences increment. */
    reset(); prime(&p); set_active_plane();
    check("exec setup gtt", intelgpu_gtt_probe(&p) && intelgpu_gtt_selftest());
    check("exec setup probe", intelgpu_cmd_probe() && intelgpu_cmd_ready());
    sim_submissions = 0; sim_elsp_writes = 0; sim_elsp_count = 0;
    cmd_sim_exec_ok = false; cmd_sim_csb_ok = false; cmd_sim_fail_once = false;
    uint32_t ebatch[4] = { 0x04000001u, 0x00000000u, 0x04000000u, 0x00000000u };
    check("persistent executor submits caller batch and observes fence",
          intelgpu_cmd_submit_batch(ebatch, 4, 100) && intelgpu_cmd_last_fence() != 0 &&
          sim_submissions == 1 && sim_elsp_writes == 4 && cmd_sim_exec_ok && cmd_sim_csb_ok &&
          cmd_sim_exec_marker == intelgpu_cmd_last_fence() && cmd_sim_exec_first == ebatch[0]);
    uint32_t ef1 = intelgpu_cmd_last_fence();
    check("persistent executor increments fence per batch",
          intelgpu_cmd_submit_batch(ebatch, 4, 100) && intelgpu_cmd_last_fence() > ef1);
    check("executor rejects null/empty/oversized batches",
          !intelgpu_cmd_submit_batch(NULL, 1, 100) && !intelgpu_cmd_submit_batch(ebatch, 0, 100) &&
          !intelgpu_cmd_submit_batch(ebatch, 40000, 100));
    sim_submissions = 0; cmd_sim_fail_once = true; ef1 = intelgpu_cmd_last_fence();
    check("executor resets once and retries a timed-out batch",
          intelgpu_cmd_submit_batch(ebatch, 4, 100) && intelgpu_cmd_last_fence() > ef1 &&
          sim_submissions == 2);

    reset(); prime(&p); set_active_plane();
    check("exec wedge setup", intelgpu_gtt_probe(&p) && intelgpu_gtt_selftest() && intelgpu_cmd_probe());
    sim_submissions = 0; sim_elsp_writes = 0; sim_elsp_count = 0;
    cmd_sim_auto = false; cmd_reset_fail = true;
    check("executor failure after reset wedges the engine",
          !intelgpu_cmd_submit_batch(ebatch, 4, 50) && intelgpu_cmd_wedged() && !intelgpu_cmd_ready());
    intelgpu_cmd_diagnostics(diag, sizeof diag);
    check("executor diagnostics report wedged state",
          strstr(diag, "Intel RCS exec:") && strstr(diag, "wedged=1"));
}

static void prepare_modeset(void) {
    prepare_display();
    regs[0x60408 / 4] = 0xC0000000u;             /* TRANS_CONF A enabled */
    regs[0x60400 / 4] = 0x80000000u;             /* TRANS_DDI_FUNC_CTL A: DDI A */
    regs[0x6001C / 4] = ((1080u - 1u) << 16) | (1920u - 1u);
    regs[0x60000 / 4] = 2200u - 1u;
    regs[0x60004 / 4] = 280u - 1u;
    regs[0x60008 / 4] = (2008u - 1u) | ((2052u - 1u) << 16);
    regs[0x6000C / 4] = 1125u - 1u;
    regs[0x60010 / 4] = 45u - 1u;
    regs[0x60014 / 4] = (1084u - 1u) | ((1089u - 1u) << 16);
    regs[0x60024 / 4] = 0x18u;
    regs[0x45400 / 4] = 0x30000000u;
    regs[0x45008 / 4] = 0x40000000u;
    modeset_auto = true;
}

static void modeset_tests(void) {
    pci_dev_t p = dev(0x8086, 0x1916, 0x03);
    char diag[1536];
    reset(); prime(&p); prepare_modeset();
    check("modeset probe reads pipe/transcoder/DDI and current timing",
          intelgpu_modeset_probe() && strstr(intelgpu_modeset_status(), "pipe A trans A DDI A eDP") &&
          strstr(intelgpu_modeset_status(), "1920x1080@60") && !intelgpu_modeset_active());
    check("modeset setup gtt probe+selftest", intelgpu_gtt_probe(&p) && intelgpu_gtt_selftest());
    display_writes = display_surf_writes = display_other_writes = 0; gfx_refresh_calls = 0;
    check("full Gen9 modeset commits current mode and swaps framebuffer",
          intelgpu_modeset_apply(0, 0) && intelgpu_modeset_active() &&
          strstr(intelgpu_modeset_status(), "CDCLK 337500 kHz") && strstr(intelgpu_modeset_status(), "DPLL1") &&
          fb_info.addr != (uintptr_t)display_fb && gfx_refresh_calls == 1 &&
          display_surf_writes == 1 && display_other_writes > 0);
    check("modeset programmed CDCLK/DPLL/DDI/transcoder/pipe/watermarks/plane",
          ((regs[0x46000 / 4] >> 25) & 7u) == 0 &&
          (regs[0x6C05C / 4] & 1u) != 0 && regs[0x6C000 / 4] != 0 && regs[0x6C004 / 4] != 0 &&
          (regs[0x64000 / 4] & 0x80000000u) != 0 &&
          (regs[0x60400 / 4] & 0x80000000u) != 0 && (regs[0x60408 / 4] & 0xC0000000u) == 0xC0000000u &&
          regs[0x60000 / 4] == 2199 && regs[0x6000C / 4] == 1124 &&
          regs[0x70000 / 4] != 0 && regs[0x70004 / 4] != 0 && regs[0x70008 / 4] != 0 &&
          regs[0x70200 / 4] != 0 && (regs[0x70180 / 4] & 0x80000000u) != 0 &&
          (regs[0x701AC / 4] & 0xFFFFF000u) == (regs[0x7019C / 4] & 0xFFFFF000u));
    check("modeset framebuffer is mapped in GGTT and prefilled",
          (fake_pte(regs[0x7019C / 4] & 0xFFFFF000u) & 1u) != 0 &&
          memcmp((const void *)(uintptr_t)fb_info.addr, display_fb, 7680u * 1080u) == 0);
    intelgpu_diagnostics(diag, sizeof diag);
    check("modeset diagnostics appended", strstr(diag, "Intel modeset:") && strstr(diag, "active=1"));
    check("modeset summary and detail reflect active modeset",
          strstr(intelgpu_stage_summary(), "Gen9 full modeset") && strstr(intelgpu_device_detail(), "modeset active"));

    /* Failure paths: power-well guard, invalid target, rollback and cleanup. */
    reset(); prime(&p); prepare_modeset(); regs[0x45400 / 4] = 0;
    check("modeset PW1 setup", intelgpu_gtt_probe(&p) && intelgpu_gtt_selftest());
    check("modeset check rejects PW1 off", intelgpu_modeset_probe() && !intelgpu_modeset_apply(0, 0) &&
          strstr(intelgpu_modeset_status(), "commit failed") && !intelgpu_modeset_active());
    reset(); prime(&p); prepare_modeset();
    check("modeset rejects unsupported target mode", intelgpu_modeset_probe() &&
          !intelgpu_modeset_apply(800, 600) && strstr(intelgpu_modeset_status(), "not in the connector list"));

    reset(); prime(&p); prepare_modeset();
    check("modeset rollback setup", intelgpu_gtt_probe(&p) && intelgpu_gtt_selftest() && intelgpu_modeset_probe());
    uint32_t old_ht = regs[0x60000 / 4], old_cdclk = regs[0x46000 / 4], old_ctl = regs[0x70180 / 4];
    modeset_auto = false;   /* plane enable will never latch SURFLIVE */
    check("modeset timeout restores every touched register",
          !intelgpu_modeset_apply(0, 0) && strstr(intelgpu_modeset_status(), "commit failed") &&
          regs[0x60000 / 4] == old_ht && regs[0x46000 / 4] == old_cdclk &&
          regs[0x70180 / 4] == old_ctl && (regs[0x7019C / 4] & 0xFFFFF000u) == 0x00400000u &&
          fb_info.addr == (uintptr_t)display_fb && gfx_refresh_calls == 0);
    bool leaked = false;
    for (uint32_t i = 0; i < TEST_GTT_PTES; i++)
        if (i != (0x00400000u >> 12) && (gtt_words[i * 2] & 1u)) leaked = true;
    check("modeset rollback frees its GGTT framebuffer", !leaked);

    reset(); bootinfo.cmdline = "intelgpu=modeset"; prepare_modeset();
    check("intelgpu=modeset option probes and commits current mode",
          intelgpu_probe(&p) && intelgpu_modeset_active() && intelgpu_stage_modeset_active() &&
          log_calls >= 3 && strstr(logs[2], "modeset:") && gfx_refresh_calls == 1);
}

static void validate_tests(void) {
    pci_dev_t p = dev(0x8086, 0x1916, 0x03);
    char diag[2048];

    reset(); bootinfo.cmdline = "intelgpu=validate"; prepare_modeset();
    bool ok = intelgpu_probe(&p);
    check("intelgpu=validate parses, implies GTT, and runs read-only validation",
          ok && intelgpu_stage_gtt_passed() && !intelgpu_stage_modeset_active() &&
          strstr(intelgpu_modeset_status(), "validate:") != NULL);
    check("validate reports pipe/trans/DDI/mode/clock plan",
          strstr(intelgpu_modeset_status(), "pipe A") &&
          strstr(intelgpu_modeset_status(), "trans A") &&
          strstr(intelgpu_modeset_status(), "DDI A") &&
          strstr(intelgpu_modeset_status(), "1920x1080@60") &&
          strstr(intelgpu_modeset_status(), "CDCLK 337500 kHz") &&
          strstr(intelgpu_modeset_status(), "DPLL1") &&
          strstr(intelgpu_modeset_status(), "physical validation not performed"));
    check("validate never writes display or clock registers",
          display_writes == 0 && display_surf_writes == 0 && display_other_writes == 0 &&
          other_writes == 0);
    check("validate logs register snapshots and guard/clock results",
          log_calls >= 6 && strstr(logs[2], "validate:") &&
          strstr(logs[2], "TRANS_CONF=") &&
          strstr(logs[3], "HTOTAL=") && strstr(logs[3], "DSP") &&
          strstr(logs[4], "guards PW1=on") && strstr(logs[4], "clock") &&
          strstr(logs[5], "physical validation not performed"));
    intelgpu_diagnostics(diag, sizeof diag);
    check("validate diagnostics remain read-only and inactive",
          strstr(diag, "Intel modeset: validate:") && strstr(diag, "active=0"));

    reset(); bootinfo.cmdline = "intelgpu=probe,gtt,validate"; prepare_modeset();
    check("comma-combined intelgpu=probe,gtt,validate runs validation",
          intelgpu_probe(&p) && strstr(intelgpu_modeset_status(), "validate:") &&
          display_writes == 0 && other_writes == 0);

    pci_dev_t lp = dev(0x8086, 0x3185, 0x03);
    reset(); bootinfo.cmdline = "intelgpu=validate"; prepare_modeset();
    check("validate on Gen9 LP declines safely without display writes",
          intelgpu_probe(&lp) && !intelgpu_stage_modeset_active() &&
          strstr(intelgpu_modeset_status(), "Gen9 LP") &&
          display_writes == 0 && display_surf_writes == 0 &&
          display_other_writes == 0 && other_writes == 0 &&
          fb_info.addr == (uintptr_t)display_fb);
}

int main(void) {
    match_tests();
    probe_tests();
    gtt_tests();
    display_tests();
    modeset_tests();
    validate_tests();
    cmd_tests();
    printf("Intel Gen9 bring-up tests: %s (%d checks)\n", failures ? "FAILED" : "passed", checks);
    return failures ? 1 : 0;
}
