/* Host checks for the pre-GSP Pascal VRAM/VMM/PFIFO foundation.
 *
 * PCI/MMIO, VRAM (through the BAR0 0x700000 instance-memory window) and a
 * mocked channel processor that only advances GPFIFO GET when enabled are
 * simulated here.  Nothing in this suite touches real NVIDIA firmware or
 * hardware; passing it is host-mock validation only. */
#include "kernel.h"
#include "nouveau.h"
#include "nouveau_internal.h"

int printf(const char *, ...);
int vsnprintf(char *, size_t, const char *, va_list);
void *calloc(size_t, size_t);
void free(void *);

static uint32_t mmio[NOUVEAU_BAR0_BYTES / 4];
static uint8_t *vram;
static uint32_t vram_bytes;
static uint64_t window_base;
static bool mock_cp_online = true;
static bool mock_bar1_busy = false;
static bool mock_runlist_busy = false;
static bool mock_kick_busy = false;
static uint32_t mock_ticks;
static char mock_gen[16] = "Pascal";
static char mock_log[512];
static int checks, failures;
static pci_dev_t mock_pci = { .vendor = 0x10DE, .device = 0x1C82, .cls = 0x03 };

static void check(const char *name, bool good) {
    checks++;
    if (!good) { printf("FAIL %s\n", name); failures++; }
}

/* ---------------- mocked kernel/GPU services ---------------- */
uint32_t timer_ticks(void) { return mock_ticks++; }
void klog(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(mock_log, sizeof mock_log, fmt, ap);
    va_end(ap);
}
bool nouveau_available(void) { return true; }
uintptr_t nouveau_bar0_mapped(void) { return (uintptr_t)mmio; }
#define NV_FIFO_PUSHBUF_BYTES 0x1000u
uint64_t nouveau_bar0_physical(void) { return 0xFE000000ull; }
const pci_dev_t *nouveau_pci(void) { return &mock_pci; }
const char *nouveau_generation(void) { return mock_gen; }
const char *nouveau_name(void) { return "Mock Pascal GP107"; }
const char *nouveau_status(void) { return mock_log; }

static uint32_t mock_window_sel(void) {
    return (uint32_t)(((uint64_t)(mmio[NOUVEAU_VRAM_WINDOW_REG / 4] & 0xFFFFFFu) << 16) & 0xFFFFFF00000ull);
}
static bool mock_window_addr(uint32_t off, uint64_t *out) {
    if (off < NOUVEAU_VRAM_WINDOW_BASE ||
        off >= NOUVEAU_VRAM_WINDOW_BASE + NOUVEAU_VRAM_WINDOW_SIZE) return false;
    *out = window_base + (off - NOUVEAU_VRAM_WINDOW_BASE);
    return true;
}
uint32_t nouveau_mmio_read(uint32_t off) {
    if (off > NOUVEAU_BAR0_BYTES - 4u) return 0xFFFFFFFFu;
    if (off == NOUVEAU_PBAR_FLUSH_REG) return 0;
    if (off == NOUVEAU_PBAR1_BUSY_REG) return mock_bar1_busy ? 3u : 0u;
    if (off == 0x002284u) return mock_runlist_busy ? 0x00100000u : 0u;
    if (off == 0x002634u) return mock_kick_busy ? 0x00100000u : 0u;
    uint64_t addr = 0;
    if (mock_window_addr(off, &addr)) {
        if (addr + 4u > vram_bytes || !vram) return 0xFFFFFFFFu;
        return (uint32_t)vram[addr] | ((uint32_t)vram[addr + 1] << 8) |
               ((uint32_t)vram[addr + 2] << 16) | ((uint32_t)vram[addr + 3] << 24);
    }
    return mmio[off / 4u];
}
void nouveau_mmio_write(uint32_t off, uint32_t value) {
    if (off > NOUVEAU_BAR0_BYTES - 4u) return;
    if (off == NOUVEAU_VRAM_WINDOW_REG) {
        mmio[off / 4u] = value;
        window_base = mock_window_sel();
        return;
    }
    uint64_t addr = 0;
    if (mock_window_addr(off, &addr)) {
        if (addr + 4u <= vram_bytes && vram) {
            vram[addr] = (uint8_t)value;
            vram[addr + 1] = (uint8_t)(value >> 8);
            vram[addr + 2] = (uint8_t)(value >> 16);
            vram[addr + 3] = (uint8_t)(value >> 24);
            /* Simulated PBDMA: when the host writes the GPFIFO PUT pointer in
             * the channel user page, the engine consumes the entry and updates
             * GET only when mock_cp_online is set. */
            if ((addr & 0xfffu) == 0x8cu && value <= 1023u && mock_cp_online) {
                uint64_t page = addr & ~(uint64_t)0xfffu;
                if (page + 0x90u <= vram_bytes) {
                    uint32_t *get = (uint32_t *)(void *)(vram + page + 0x88u);
                    *get = value;
                }
            }
        }
        return;
    }
    mmio[off / 4u] = value;
}

/* ---------------- mock VRAM helpers ---------------- */
static uint32_t vr32(uint64_t addr) {
    if (addr + 4u > vram_bytes || !vram) return 0xFFFFFFFFu;
    return (uint32_t)vram[addr] | ((uint32_t)vram[addr + 1] << 8) |
           ((uint32_t)vram[addr + 2] << 16) | ((uint32_t)vram[addr + 3] << 24);
}
static uint64_t vr64(uint64_t addr) {
    return (uint64_t)vr32(addr) | ((uint64_t)vr32(addr + 4u) << 32);
}
static void vw64(uint64_t addr, uint64_t v) {
    if (addr + 8u > vram_bytes || !vram) return;
    for (int i = 0; i < 8; i++) vram[addr + (uint64_t)i] = (uint8_t)(v >> (i * 8));
}

static void mock_reset_all(void) {
    nouveau_cmd_reset();
    nouveau_vm_reset();
    nouveau_mem_reset();
    memset(mmio, 0, sizeof mmio);
    memset(mock_gen, 0, sizeof mock_gen);
    snprintf(mock_gen, sizeof mock_gen, "Pascal");
    memset(mock_log, 0, sizeof mock_log);
    window_base = 0;
    mock_ticks = 0;
    mock_cp_online = true;
    mock_bar1_busy = false;
    mock_runlist_busy = false;
    mock_kick_busy = false;
    if (vram) { free(vram); vram = NULL; }
    vram_bytes = 0;
    mmio[0] = 0x12345678u; mmio[1] = 0x9ABCDEF0u;
}
static bool mock_alloc_vram(uint32_t bytes) {
    if (vram) { free(vram); vram = NULL; }
    vram = (uint8_t *)calloc(1, bytes);
    if (!vram) return false;
    vram_bytes = bytes;
    return true;
}
static void mock_pfb(uint32_t fbps, uint32_t fbpas, uint32_t ltcs,
                     uint32_t size_mb_per_fbpa) {
    mmio[0x022438 / 4] = fbps;
    mmio[0x022458 / 4] = fbpas;
    mmio[0x022450 / 4] = ltcs;
    mmio[0x021c14 / 4] = 0;
    mmio[0x021d38 / 4] = 0;
    for (uint32_t i = 0; i < 16; i++)
        mmio[(0x021d70 / 4) + i] = 0;
    for (uint32_t i = 0; i < 64; i++)
        mmio[(0x090020c / 4) + i * 0x1000] = size_mb_per_fbpa;
}
static void mock_pfifo(uint32_t pbdma_nr, uint32_t map0) {
    mmio[0x002004 / 4] = pbdma_nr;
    for (uint32_t i = 0; i < 16; i++)
        mmio[(0x002390 / 4) + i] = 0;
    mmio[0x002390 / 4] = map0;
    mmio[0x000204 / 4] = 0;
    mmio[0x001704 / 4] = 0x12345678u;
    mmio[0x001710 / 4] = 0;
}
static bool setup_mem_cmd(void) {
    mock_reset_all();
    if (!mock_alloc_vram(128u * 1024u * 1024u)) return false;
    mock_pfb(1, 1, 4, 128);
    mock_pfifo(1, 1);
    return nouveau_mem_probe() && nouveau_vm_probe() && nouveau_cmd_probe();
}
static bool prepare_mem_vm(void) {
    mock_reset_all();
    if (!mock_alloc_vram(128u * 1024u * 1024u)) return false;
    mock_pfb(1, 1, 4, 128);
    mock_pfifo(1, 1);
    return nouveau_mem_probe() && nouveau_vm_probe();
}

/* ---------------- tests ---------------- */
static void mem_tests(void) {
    mock_reset_all();
    check("VRAM probe fails without allocated mock VRAM", !nouveau_mem_probe());
    mock_reset_all();
    if (!mock_alloc_vram(128u * 1024u * 1024u)) { check("mock VRAM allocation", false); return; }
    mock_pfb(1, 1, 4, 128);
    check("mem probe discovers 128 MiB Pascal VRAM and passes window self-test",
          nouveau_mem_probe() && nouveau_mem_ready() &&
          nouveau_vram_total_mb() == 128 && nouveau_vram_usable_mb() == 48 &&
          strstr(nouveau_mem_status(), "128 MiB total, 48 MiB usable") &&
          strstr(nouveau_mem_status(), "physical validation pending") &&
          strstr(nouveau_mem_status(), "self-test passed"));
    check("mem probe wrote BAR flush register and used window register",
          mmio[NOUVEAU_PBAR_FLUSH_REG / 4] == 1u &&
          mmio[NOUVEAU_VRAM_WINDOW_REG / 4] != 0xFFFFFFFFu);

    nouveau_vram_obj_t a, b, c, d;
    check("allocator first object starts after 64 MiB reserve",
          nouveau_vram_alloc(&a, 4096, 4096) && a.offset == 0x04000000u &&
          a.bytes == 4096 && a.vram_addr == a.offset && a.live);
    check("allocator honours alignment and avoids overlap",
          nouveau_vram_alloc(&b, 8192, 8192) && b.offset == 0x04002000u &&
          b.bytes == 8192 && b.offset >= a.offset + a.bytes);
    nouveau_vram_free(&a);
    check("allocator reuses a freed aligned hole",
          nouveau_vram_alloc(&c, 4096, 4096) && c.offset == 0x04000000u);
    check("allocator rejects invalid/oversized requests",
          !nouveau_vram_alloc(&d, 0, 4096) &&
          !nouveau_vram_alloc(&d, 4096, 8193) &&
          !nouveau_vram_alloc(&d, 64u * 1024u * 1024u, 4096));
    uint32_t pattern[4] = { 0x11223344u, 0x55667788u, 0x99AABBCCu, 0xDDEEFF00u };
    check("VRAM window write/read round-trip",
          nouveau_vram_write(&b, 0, pattern, sizeof pattern) &&
          ({ uint32_t got[4] = { 0 }; bool ok = nouveau_vram_read(&b, 0, got, sizeof got) &&
             !memcmp(got, pattern, sizeof got); ok; }));
    check("VRAM access rejects unaligned/out-of-bounds",
          !nouveau_vram_write(&b, 2, pattern, 4) &&
          !nouveau_vram_write(&b, 8192, pattern, 4) &&
          !nouveau_vram_read(&b, 0, pattern, 8196));
    nouveau_vram_free(&b);
    nouveau_vram_free(&c);
    check("large allocation crosses the 1 MiB window boundary",
          nouveau_vram_alloc(&d, 2u * 1024u * 1024u, 4096) &&
          nouveau_vram_write(&d, 0x100000u - 4u, pattern, 4) &&
          nouveau_vram_write(&d, 0x100000u, pattern + 1, 4) &&
          ({ uint32_t x = 0, y = 0;
             nouveau_vram_read(&d, 0x100000u - 4u, &x, 4);
             nouveau_vram_read(&d, 0x100000u, &y, 4);
             x == pattern[0] && y == pattern[1]; }));
    nouveau_vram_free(&d);
    char md[512];
    nouveau_mem_diagnostics(md, sizeof md);
    check("mem diagnostics report live object count zero and passed self-test",
          strstr(md, "live_objects=0") && strstr(md, "selftest=passed"));

    /* Fail-closed probe cases. */
    mock_reset_all();
    if (!mock_alloc_vram(128u * 1024u * 1024u)) return;
    mock_pfb(1, 1, 4, 128);
    snprintf(mock_gen, sizeof mock_gen, "Turing");
    uint32_t before[64];
    memcpy(before, mmio, sizeof before);
    check("mem probe rejects non-Pascal generation before touching MMIO",
          !nouveau_mem_probe() && strstr(nouveau_mem_status(), "Turing") &&
          strstr(nouveau_mem_status(), "Pascal") &&
          !memcmp(mmio, before, sizeof before));

    mock_reset_all();
    if (!mock_alloc_vram(256u * 1024u * 1024u)) return;
    mmio[0x022438 / 4] = 1; mmio[0x022458 / 4] = 1; mmio[0x022450 / 4] = 4;
    mmio[0x090020c / 4] = 64;
    check("mem probe rejects VRAM below 128 MiB",
          !nouveau_mem_probe() && strstr(nouveau_mem_status(), "below minimum"));

    mock_reset_all();
    if (!mock_alloc_vram(256u * 1024u * 1024u)) return;
    mmio[0x022438 / 4] = 2; mmio[0x022458 / 4] = 1; mmio[0x022450 / 4] = 4;
    mmio[0x021c14 / 4] = 0; mmio[0x021d38 / 4] = 0;
    mmio[0x090020c / 4] = 128;
    mmio[(0x090020c / 4) + 0x1000] = 64;
    check("mem probe rejects mixed/asymmetric FBPA layout",
          !nouveau_mem_probe() && strstr(nouveau_mem_status(), "mixed"));

    mock_reset_all();
    if (!mock_alloc_vram(128u * 1024u * 1024u)) return;
    memset(mmio + 0x022438 / 4, 0xFF, 4 * 64);
    mmio[0x022458 / 4] = 1; mmio[0x022450 / 4] = 4; mmio[0x021c14 / 4] = 0;
    mmio[0x021d38 / 4] = 0; mmio[0x090020c / 4] = 128;
    check("mem probe rejects unreadable PFB registers",
          !nouveau_mem_probe() && strstr(nouveau_mem_status(), "did not respond"));
}

static void vm_tests(void) {
    mock_reset_all();
    if (!mock_alloc_vram(128u * 1024u * 1024u)) return;
    mock_pfb(1, 1, 4, 128);
    mock_pfifo(1, 1);
    mmio[0x001704 / 4] = 0x12345678u;
    check("VM probe requires VRAM stage", !nouveau_vm_probe());
    check("mem probe succeeds before VM probe", nouveau_mem_probe());
    check("VM probe builds GP100 page tree and programs BAR1 context",
          nouveau_vm_probe() && nouveau_vm_ready() &&
          strstr(nouveau_vm_status(), "GP100 49-bit") &&
          strstr(nouveau_vm_status(), "physical validation pending"));
    uint64_t root = nouveau_vm_root_addr();
    uint64_t l2 = root + 0x1000u, l1 = root + 0x2000u, leaf = root + 0x3000u;
    check("root/l2/l1 PDEs chain to the leaf table with VRAM target type",
          vr64(root) == ((l2 >> 4) | 2ull) &&
          vr64(l2) == ((l1 >> 4) | 2ull) &&
          vr64(l1) == ((leaf >> 4) | 2ull));
    check("2 MiB leaf PTEs encode identity VRAM pages and stop at VRAM end",
          vr64(leaf) == 1ull && vr64(leaf + 8) == 0 &&
          vr64(leaf + 16) == ((2ull * 1024u * 1024u >> 4) | 1ull) &&
          vr64(leaf + 63u * 16u) == (((126ull * 1024u * 1024u) >> 4) | 1ull) &&
          vr64(leaf + 64u * 16u) == 0);
    uint32_t bar1_reg = mmio[0x001704 / 4];
    uint64_t bar1_inst = ((uint64_t)(bar1_reg & 0x7fffffffu)) << 12;
    check("BAR1 register points at a VRAM context with join metadata",
          (bar1_reg & 0x80000000u) && bar1_inst >= 0x04000000u &&
          vr64(bar1_inst + 0x200) == ((1ull << 10) | (1ull << 11) | root) &&
          vr64(bar1_inst + 0x208) == (128ull * 1024u * 1024u - 1u));

    /* BAR1 wait timeout restores the previous INST value and frees objects. */
    mock_reset_all();
    if (!mock_alloc_vram(128u * 1024u * 1024u)) return;
    mock_pfb(1, 1, 4, 128);
    mock_pfifo(1, 1);
    mmio[0x001704 / 4] = 0x12345678u;
    mock_bar1_busy = true;
    check("BAR1 busy timeout fails closed and restores previous register",
          nouveau_mem_probe() && !nouveau_vm_probe() && !nouveau_vm_ready() &&
          strstr(nouveau_vm_status(), "timed out") &&
          mmio[0x001704 / 4] == 0x12345678u &&
          nouveau_vm_root_addr() == 0);
    char md[512];
    nouveau_mem_diagnostics(md, sizeof md);
    check("failed VM probe frees its temporary VRAM objects",
          strstr(md, "live_objects=0") != NULL);
}

static void cmd_tests(void) {
    mock_reset_all();
    if (!mock_alloc_vram(128u * 1024u * 1024u)) return;
    mock_pfb(1, 1, 4, 128);
    mock_pfifo(1, 1);
    check("PFIFO probe requires VMM stage", !nouveau_cmd_probe() &&
          strstr(nouveau_cmd_status(), "VMM/BAR1"));
    check("setup mem+vm before PFIFO", nouveau_mem_probe() && nouveau_vm_probe());
    mock_bar1_busy = false;
    check("PFIFO probe allocates channel objects and passes empty-GPFIFO self-test",
          nouveau_cmd_probe() && nouveau_cmd_ready() && !nouveau_cmd_wedged() &&
          strstr(nouveau_cmd_status(), "Pascal GP10x channel") &&
          strstr(nouveau_cmd_status(), "self-test passed") &&
          strstr(nouveau_cmd_status(), "physical validation pending"));

    check("PBDMA enable and init registers programmed",
          mmio[0x000204 / 4] == 1u &&
          mmio[0x040108 / 4] == 0xffffffffu &&
          mmio[0x04010c / 4] == 0xfffffeffu &&
          mmio[0x04012c / 4] == 0x0000ffffu &&
          mmio[0x040148 / 4] == 0xffffffffu &&
          mmio[0x04014c / 4] == 0xffffffffu &&
          mmio[0x002100 / 4] == 0xffffffffu &&
          mmio[0x002140 / 4] == 0x7fffffffu);
    uint32_t runlist_off = (mmio[0x002270 / 4] & 0x0fffffffu) << 12;
    check("runlist 0 submit uses VRAM target, 2 entries and channel group+channel",
          (mmio[0x002270 / 4] >> 28) == 0u &&
          mmio[0x002274 / 4] == 2u &&
          mmio[0x002a00 / 4] == 1u &&
          vr32(runlist_off) == ((1u << 26) | (128u << 18) | (3u << 14) | 0x2000u) &&
          vr32(runlist_off + 4) == 0u &&
          vr32(runlist_off + 8) == 0u &&
          (vr32(runlist_off + 12) >= (0x04000000u >> 12)));
    uint64_t inst = ((uint64_t)vr32(runlist_off + 12)) << 12;
    check("RAMFC fields match the gk104/gp100 channel layout",
          vr32(inst + 0x10) == 0x0000faceu &&
          vr32(inst + 0x30) == 0xfffff902u &&
          vr32(inst + 0x84) == 0x20400000u &&
          vr32(inst + 0x94) == 0x30000001u &&
          vr32(inst + 0x9c) == 0x00000100u &&
          vr32(inst + 0xac) == 0x0000001fu &&
          vr32(inst + 0xb8) == 0xf8000000u &&
          vr32(inst + 0xe4) == 0u &&
          vr32(inst + 0xe8) == 0u &&
          vr32(inst + 0xf8) == 0x10003080u &&
          vr32(inst + 0xfc) == 0x10000010u);
    uint64_t user = vr64(inst + 0x08);
    uint64_t gpfifo = vr32(inst + 0x48);
    check("RAMFC GPFIFO/VMM/user fields and channel control/user-base registers",
          vr32(inst + 0x4c) == (10u << 16) &&
          vr64(inst + 0x200) == ((1ull << 10) | (1ull << 11) | nouveau_vm_root_addr()) &&
          vr64(inst + 0x208) == ((1ull << 49) - 1ull) &&
          mmio[0x002254 / 4] == (0x10000000u | ((uint32_t)(user >> 12) & 0xfffffu)) &&
          mmio[0x00800000 / 4] == (0x80000000u | (uint32_t)(inst >> 12)) &&
          (mmio[0x00800004 / 4] & 0x00000400u) != 0 &&
          mmio[0x002634 / 4] == 0x01000000u);
    uint32_t put = vr32(user + 0x8c), get = vr32(user + 0x88);
    uint64_t pushbuf = vr64(gpfifo);
    check("selftest submitted one empty GPFIFO entry and observed real GET advance",
          put == 1u && get == 1u &&
          vr32(gpfifo) == (uint32_t)pushbuf &&
          vr32(gpfifo + 4) == (uint32_t)(pushbuf >> 32));

    /* Public submit path with a bounded push-buffer copy. */
    uint32_t words[2] = { 0x2000e000u, 0x12345678u };
    uint64_t fence = 0;
    check("public submit copies push buffer, writes GPFIFO entry and completes on GET",
          nouveau_cmd_submit(words, 2, 2000u, &fence) && fence == 1 &&
          nouveau_cmd_last_completed() == 1 &&
          vr32(pushbuf) == words[0] && vr32(pushbuf + 4) == words[1] &&
          vr32(gpfifo + 8) == (uint32_t)pushbuf &&
          vr32(gpfifo + 12) == ((uint32_t)(pushbuf >> 32) | (8u << 8)) &&
          vr32(user + 0x8c) == 2u && vr32(user + 0x88) == 2u &&
          strstr(nouveau_cmd_status(), "submit OK"));
    check("public submit rejects empty or oversized push buffers without wedging",
          !nouveau_cmd_submit(NULL, 0, 100u, &fence) && !nouveau_cmd_wedged() &&
          !nouveau_cmd_submit(words, NV_FIFO_PUSHBUF_BYTES / 4u + 1u, 100u, &fence) &&
          !nouveau_cmd_wedged());
    char cd[512];
    nouveau_cmd_diagnostics(cd, sizeof cd);
    check("diagnostics report completed submit and passed self-test",
          strstr(cd, "state=ready") && strstr(cd, "completed=1") &&
          strstr(cd, "selftest=passed") && strstr(cd, "failed_submits=0"));

    /* Submit timeout: GET never advances, channel wedges and VRAM is pinned. */
    mock_reset_all();
    if (!mock_alloc_vram(128u * 1024u * 1024u)) return;
    mock_pfb(1, 1, 4, 128);
    mock_pfifo(1, 1);
    check("setup for timeout test", setup_mem_cmd() && !nouveau_cmd_wedged());
    mock_cp_online = false;
    memset(&fence, 0xAA, sizeof fence);
    check("submit timeout fails closed without a fake fence",
          !nouveau_cmd_submit(words, 2, 100u, &fence) && fence == 0 &&
          nouveau_cmd_wedged() && !nouveau_cmd_ready() &&
          strstr(nouveau_cmd_status(), "timed out"));
    nouveau_cmd_diagnostics(cd, sizeof cd);
    check("timeout marks wedged, counts failure and pins all resident objects",
          strstr(cd, "state=wedged") && strstr(cd, "failed_submits=1") &&
          strstr(cd, "pinned=5") && strstr(cd, "GET did not reach PUT"));
    check("wedged channel rejects further submits and probe retries",
          !nouveau_cmd_submit(words, 1, 100u, &fence) && !nouveau_cmd_probe());

    /* Missing prerequisites and PBDMA map failure. */
    mock_reset_all();
    if (!mock_alloc_vram(128u * 1024u * 1024u)) return;
    mock_pfb(1, 1, 4, 128);
    mock_pfifo(0, 0);
    check("zero PBDMA count fails closed before programming",
          nouveau_mem_probe() && nouveau_vm_probe() && !nouveau_cmd_probe() &&
          strstr(nouveau_cmd_status(), "invalid PBDMA"));
    mock_reset_all();
    if (!mock_alloc_vram(128u * 1024u * 1024u)) return;
    mock_pfb(1, 1, 4, 128);
    mock_pfifo(1, 0);
    check("no PBDMA mapped to runlist 0 fails closed",
          nouveau_mem_probe() && nouveau_vm_probe() && !nouveau_cmd_probe() &&
          strstr(nouveau_cmd_status(), "no PBDMA maps runlist 0"));
    check("prepare mem+vm before self-test timeout",
          prepare_mem_vm());
    mock_cp_online = false;
    check("self-test timeout fails probe closed and pins objects",
          !nouveau_cmd_probe() && nouveau_cmd_wedged() &&
          !nouveau_cmd_ready() && strstr(nouveau_cmd_status(), "timed out"));
}

int main(void) {
    mem_tests();
    vm_tests();
    cmd_tests();
    mock_reset_all();
    printf("nouveaucoretest: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
