/* Host checks for the Realtek RTL8169/8111/8125/8126 polled driver.
 * PCI config space, register space (MMIO and I/O), DMA memory, timers and the
 * network receive callback are mocked; no Realtek card or VM is required.
 * These checks verify the RTL8126/8125 bring-up sequence, descriptor handling
 * and fail-closed behaviour, not real-hardware link or DHCP success. */
#include "kernel.h"
#include "net.h"
#include "devmgr.h"

int printf(const char *, ...);
int vsnprintf(char *, size_t, const char *, va_list);
void *malloc(size_t);
void free(void *);
int memcmp(const void *, const void *, size_t);

#define REG_SPACE 0x10000u
#define ARENA_SIZE (512u * 1024u)
#define NRX_DESC 64
#define NTX_DESC 32
#define RX_BUFSZ 2048

typedef struct PACKED { uint32_t opts1, opts2; uint64_t addr; } test_rdesc_t;

static uint8_t regs[REG_SPACE];
static uint16_t ocp[0x10000];
static uint16_t ocp_rd_reg;
static uint32_t cfg[64];
static pci_dev_t devices[2];
static int device_count;

static uint8_t arena[ARENA_SIZE] __attribute__((aligned(4096)));
static size_t arena_used;
static int alloc_count;
static void *alloc_ptrs[8];
static size_t alloc_sizes[8];
static int fail_alloc_at;

static int mmio_accesses, io_accesses, high_io_accesses, max_io_off;
static int mmio_writes, io_writes;
static int map_calls, map_fail, fail_big_map;
static uint64_t map_phys[8];
static uint32_t map_sizes[8];
static int enable_calls, enable_io, enable_mem;
static int claim_calls;
static const char *claim_name;
static int ephy_writes;
static uint32_t tick;

static char logs[32][512];
static int log_calls;

static uint8_t rx_capture[2048];
static uint32_t rx_capture_len;
static int rx_calls;
netif_t netif;

static int checks, failures;

static void check(const char *name, bool good) {
    checks++;
    if (!good) { printf("FAIL %s\n", name); failures++; }
}

static uint16_t get16(uint32_t off) {
    return (uint16_t)(regs[off] | ((uint16_t)regs[off + 1] << 8));
}
static uint32_t get32(uint32_t off) {
    return regs[off] | ((uint32_t)regs[off + 1] << 8) |
           ((uint32_t)regs[off + 2] << 16) | ((uint32_t)regs[off + 3] << 24);
}
static void put16(uint32_t off, uint16_t v) {
    regs[off] = (uint8_t)v; regs[off + 1] = (uint8_t)(v >> 8);
}
static void put32(uint32_t off, uint32_t v) {
    regs[off] = (uint8_t)v; regs[off + 1] = (uint8_t)(v >> 8);
    regs[off + 2] = (uint8_t)(v >> 16); regs[off + 3] = (uint8_t)(v >> 24);
}

/* ---- mock register bus (shared by MMIO and I/O hooks) ---- */

static void note_bus(uint32_t off, uint32_t width, bool is_mmio, bool write) {
    if (is_mmio) {
        if (write) { mmio_writes++; mmio_accesses++; }
        else mmio_accesses++;
    } else {
        if (write) io_writes++;
        io_accesses++;
        uint32_t end = off + width;
        if (end > 0x100u) high_io_accesses++;
        if (end > (uint32_t)max_io_off) max_io_off = (int)end;
    }
}

uint8_t rtl8169_test_r8(uint32_t off, bool is_mmio) {
    note_bus(off, 1, is_mmio, false);
    if (off >= REG_SPACE) return 0xFF;
    return regs[off];
}
uint16_t rtl8169_test_r16(uint32_t off, bool is_mmio) {
    note_bus(off, 2, is_mmio, false);
    if (off + 2 > REG_SPACE) return 0xFFFF;
    return get16(off);
}
uint32_t rtl8169_test_r32(uint32_t off, bool is_mmio) {
    note_bus(off, 4, is_mmio, false);
    if (off == 0xB0u) return ocp[ocp_rd_reg];              /* OCPDR data */
    if (off + 4 > REG_SPACE) return 0xFFFFFFFFu;
    return get32(off);
}
void rtl8169_test_w8(uint32_t off, uint8_t v, bool is_mmio) {
    note_bus(off, 1, is_mmio, true);
    if (off >= REG_SPACE) return;
    if (off == 0x37u && (v & 0x10u)) v = 0;               /* CmdReset self-clears */
    if (off == 0xD8u) regs[off] = v;
    else regs[off] = v;
}
void rtl8169_test_w16(uint32_t off, uint16_t v, bool is_mmio) {
    note_bus(off, 2, is_mmio, true);
    if (off + 2 > REG_SPACE) return;
    put16(off, v);
}
void rtl8169_test_w32(uint32_t off, uint32_t v, bool is_mmio) {
    note_bus(off, 4, is_mmio, true);
    if (off == 0xB0u) {                                    /* MAC OCP access */
        /* register field is bits 16..30 (even addresses); bit 15 is data
         * for the even OCP registers used by the MAC. */
        uint16_t reg = (uint16_t)(((v >> 15) & 0xFFFFu) & 0xFFFEu);
        if (v & 0x80000000u) ocp[reg] = (uint16_t)v;
        else ocp_rd_reg = reg;
        put32(off, v);
        return;
    }
    if (off == 0x80u) {                                    /* EPHYAR */
        if (v & 0x80000000u) { ephy_writes++; put32(off, v & 0x7FFFFFFFu); }
        else put32(off, v | 0x80000000u | 0x1234u);         /* read: done + data */
        return;
    }
    if (off == 0x68u) {                                    /* CSIAR */
        if (v & 0x80000000u) put32(off, v & 0x7FFFFFFFu);   /* write command completes */
        else {
            put32(0x64u, 0x12345678u);
            put32(off, v | 0x80000000u);                    /* read command completes */
        }
        return;
    }
    if (off + 4 > REG_SPACE) return;
    put32(off, v);
}

/* ---- mocked kernel services ---- */

void klog(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    if (log_calls < (int)ARRAY_LEN(logs)) vsnprintf(logs[log_calls], sizeof logs[log_calls], fmt, ap);
    va_end(ap);
    log_calls++;
}
uint32_t timer_ticks(void) { return tick += 1; }
void sleep_ms(uint32_t ms) { tick += ms; }
void *kmalloc_aligned(size_t n, size_t align) {
    int idx = alloc_count++;
    if (fail_alloc_at >= 0 && idx == fail_alloc_at) return NULL;
    if (align < 1) align = 1;
    arena_used = (arena_used + align - 1) & ~(align - 1);
    if (arena_used + n > ARENA_SIZE) return NULL;
    void *p = arena + arena_used;
    arena_used += n;
    memset(p, 0, n);
    if (idx < (int)ARRAY_LEN(alloc_ptrs)) { alloc_ptrs[idx] = p; alloc_sizes[idx] = n; }
    return p;
}
int pci_list(pci_dev_t **out) { *out = devices; return device_count; }
uint32_t pci_cfg_read(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    (void)bus; (void)dev; (void)fn;
    return cfg[(off >> 2) & 63];
}
void pci_cfg_write(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t v) {
    (void)bus; (void)dev; (void)fn;
    cfg[(off >> 2) & 63] = v;
}
uintptr_t pci_bar(const pci_dev_t *p, int i, bool *is_io) {
    (void)p;
    uint32_t v = cfg[(0x10 >> 2) + i];
    if (!v || v == 0xFFFFFFFFu) { if (is_io) *is_io = false; return 0; }
    if (is_io) *is_io = (v & 1u) != 0;
    if (v & 1u) return v & ~3u;
    return v & ~0xFu;
}
void pci_enable(const pci_dev_t *p, bool io, bool mem) {
    (void)p;
    enable_calls++;
    if (io) enable_io = 1;
    if (mem) enable_mem = 1;
}
uintptr_t paging_map_mmio(uint64_t physical, uint32_t size) {
    map_calls++;
    if (map_calls <= (int)ARRAY_LEN(map_phys)) { map_phys[map_calls - 1] = physical; map_sizes[map_calls - 1] = size; }
    if (map_fail || (fail_big_map && size > 0x100u)) return 0;
    return (uintptr_t)regs;
}
void dev_claim(const pci_dev_t *p, const driver_t *drv, const char *name) {
    (void)p; (void)drv;
    claim_calls++;
    claim_name = name;
}
void net_rx(const uint8_t *frame, uint32_t len) {
    rx_calls++;
    rx_capture_len = len;
    if (len <= sizeof rx_capture) memcpy(rx_capture, frame, len);
}

/* ---- helpers ---- */

enum { BAR_MMIO32, BAR_MMIO64, BAR_IO_ONLY, BAR_NONE };

static void reset_world(void) {
    memset(regs, 0, sizeof regs);
    memset(ocp, 0, sizeof ocp);
    memset(cfg, 0, sizeof cfg);
    memset(devices, 0, sizeof devices);
    memset(&netif, 0, sizeof netif);
    memset(logs, 0, sizeof logs);
    memset(rx_capture, 0, sizeof rx_capture);
    memset(alloc_ptrs, 0, sizeof alloc_ptrs);
    memset(alloc_sizes, 0, sizeof alloc_sizes);
    memset(map_phys, 0, sizeof map_phys);
    memset(map_sizes, 0, sizeof map_sizes);
    arena_used = 0; alloc_count = 0; fail_alloc_at = -1;
    mmio_accesses = io_accesses = high_io_accesses = max_io_off = 0;
    mmio_writes = io_writes = 0;
    map_calls = map_fail = fail_big_map = 0;
    enable_calls = enable_io = enable_mem = claim_calls = 0;
    claim_name = NULL;
    ephy_writes = 0; tick = 0;
    log_calls = 0; rx_capture_len = 0; rx_calls = 0;
    ocp_rd_reg = 0;
}

static void prep(uint16_t dev, uint16_t xid, int bar_mode) {
    reset_world();
    devices[0].vendor = 0x10EC; devices[0].device = dev; devices[0].cls = 0x02; devices[0].bus = 0; devices[0].dev = 1; devices[0].fn = 0;
    device_count = 1;
    if (bar_mode != BAR_NONE) cfg[0x10 / 4] = 0xE001u;      /* BAR0 I/O, as on real Realtek cards */
    if (bar_mode == BAR_MMIO32) cfg[0x18 / 4] = 0xFE000000u;
    if (bar_mode == BAR_MMIO64) { cfg[0x18 / 4] = 0xFE000004u; cfg[0x1C / 4] = 0; }
    /* hardware ID in TxConfig */
    put32(0x40, (uint32_t)xid << 20);
    /* MAC0 and factory backup */
    static const uint8_t mac0[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
    static const uint8_t bkp[6] = { 0x30, 0x56, 0x0F, 0x4D, 0x9E, 0x30 };
    for (int k = 0; k < 6; k++) { regs[0x00 + k] = mac0[k]; regs[0x19E0 + k] = bkp[k]; }
    put16(0x6C, 0x03);                                      /* PHYSTATUS: link up, full duplex */
    regs[0x54] |= 0x02;                                     /* Config3 Rdy_to_L23 */
    regs[0x52] |= 0x10;                                     /* Config1 Speed_down */
    regs[0x56] |= 0x01;                                     /* Config5 ASPM_en */
    put16(0xE0, 0x8060);                                    /* CPlusCmd with RxVlan/RxChkSum and an extra bit */
    put16(0xE2, 0x0103);                                    /* IntrMitigate: fifo-empty condition true */
    regs[0xD3] = 0xB2;                                      /* MCU: OOB set, RXTX empty + LINK_LIST_RDY */
    regs[0xA80] = 0xAB; regs[0xAFC] = 0xCD;                 /* coalescing sentinels */
    ocp[0xE00E] = 0x2000;                                   /* OCP e00e bit13 ready */
    ocp[0xEB58] = 0x0001;                                   /* new TX descriptor format bit set */
    ocp[0xE614] = 0xFFFF;
    ocp[0xE63E] = 0xFFFF;
    ocp[0xE040] = 0x1000;
    ocp[0xEA1C] = 0xFFFF;
}

static nic_ops_t ops;

static bool do_probe(void) {
    memset(&ops, 0, sizeof ops);
    return rtl8169_probe(&ops);
}

static bool log_contains(const char *needle) {
    for (int i = 0; i < log_calls && i < (int)ARRAY_LEN(logs); i++)
        if (strstr(logs[i], needle)) return true;
    return false;
}

static bool all_io_below_100(void) { return high_io_accesses == 0; }

/* ---- tests ---- */

static void test_rtl8126_full(void) {
    prep(0x8126, 0x64A, BAR_MMIO64);
    check("RTL8126 probe succeeds", do_probe());
    check("RTL8126 claimed and named", claim_calls == 1 && claim_name && strstr(claim_name, "RTL8126 5GbE"));
    check("RTL8126 enabled memory decode, not I/O", enable_calls == 1 && enable_mem && !enable_io);
    check("RTL8126 mapped 256 B first, then full 64 KiB BAR",
          map_calls == 2 && map_phys[0] == 0xFE000000ull && map_sizes[0] == 0x100u &&
          map_phys[1] == 0xFE000000ull && map_sizes[1] == 0x10000u);
    check("RTL8126 uses MMIO only", mmio_accesses > 0 && io_accesses == 0 && mmio_writes > 0);
    check("RTL8126 MAC comes from MAC0_BKP backup register",
          netif.mac[0] == 0x30 && netif.mac[1] == 0x56 && netif.mac[2] == 0x0F &&
          netif.mac[3] == 0x4D && netif.mac[4] == 0x9E && netif.mac[5] == 0x30);
    check("RTL8126 active MAC registers match the backup address",
          get32(0x00) == 0x4D0F5630u && get16(0x04) == 0x309Eu);
    check("RTL8126 driver name is shortened to Realtek RTL8126 5GbE",
          strstr(netif.driver, "Realtek RTL8126 5GbE") != NULL);
    check("RTL8126 hardware init clears OOB and writes LL share FIFO values",
          (regs[0xD3] & 0x80) == 0 && ocp[0xC0AA] == 0x07D0 && ocp[0xC0A6] == 0x0150 && ocp[0xC01E] == 0x5555);
    check("RTL8126 start applies 0x382/0x4500/0x4800 and Config3 L2/L3 workaround",
          get16(0x382) == 0x221B && regs[0x4500] == 0x00 && get16(0x4800) == 0x0000 &&
          (regs[0x54] & 0x02) == 0);
    check("RTL8126 clears Config1 Speed_down and Config5 ASPM",
          (regs[0x52] & 0x10) == 0 && (regs[0x56] & 0x01) == 0);
    check("RTL8126 selects legacy TX descriptor format and clears 0xD8 bit1",
          (ocp[0xEB58] & 0x0001) == 0 && (regs[0xD8] & 0x02) == 0);
    check("RTL8126 OCP generation values are applied",
          (ocp[0xE614] & 0x0700) == 0x0400 && (ocp[0xE63E] & 0x0C30) == 0x0020 &&
          (ocp[0xE040] & 0x1000) == 0 && (ocp[0xE040] & 0x0003) == 0x0003 &&
          (ocp[0xEA1C] & 0x0003) == 0x0001 && (ocp[0xEA1C] & 0x0300) == 0 && (ocp[0xEA1C] & 0x0004) == 0);
    check("RTL8126 OCP extra MAC setup writes completed",
          (ocp[0xE860] & 0x0080) == 0x0080 && (ocp[0xC0B4] & 0x000C) == 0x000C &&
          (ocp[0xEB6A] & 0x00FF) == 0x0033 && (ocp[0xEB50] & 0x03E0) == 0x0040 &&
          (ocp[0xE056] & 0x00F0) == 0x0030 && (ocp[0xE0C0] & 0x4F0F) == 0x4403 &&
          ocp[0xE052] == 0x0068 && (ocp[0xD430] & 0x0FFF) == 0x047F);
    check("RTL8126 writes EEE TX idle timer and disables RXDV gate",
          get16(0x6048) == 1546 && (get32(0xF0) & (1u << 19)) == 0);
    check("RTL8126 disables interrupt coalescing and INT_CFG0/1",
          regs[0x34] == 0 && get16(0x7A) == 0 && get32(0xA00) == 0 && get32(0xA7C) == 0);
    check("RTL8126 clears RX VLAN offload, enables fetch defaults and pause slot",
          (get32(0x44) & (3u << 22)) == 0 && (get32(0x44) & (8u << 27)) != 0 &&
          (get32(0x44) & (1u << 11)) != 0 && (get32(0x44) & 0x0F) == 0x0E);
    check("RTL8126 TX config matches Linux (no auto-FIFO bit on 8125/8126)",
          get32(0x40) == 0x03000700u);
    check("RTL8126 clears RxVlan/RxChkSum in CPlusCmd and uses CPCMD mask",
          (get16(0xE0) & 0x8060) == 0);
    check("RTL8126 sets RxMaxSize and final ChipCmd TE|RE",
          get16(0xDA) == 1600 && regs[0x37] == 0x0C);
    check("RTL8126 enables exit-L1 interrupt triggers over OCP",
          (ocp[0xC0AC] & 0x1F80) == 0x1F80);
    check("RTL8126 link callback reflects PHYSTATUS", ops.link_up && ops.link_up());
    regs[0x6C] = 0;
    check("RTL8126 link callback reports down", !ops.link_up());
    regs[0x6C] = 0x03;
    check("RTL8126 log reports mmio and link up", log_contains("RTL8126 5GbE") && log_contains("mmio") && log_contains("link up"));

    prep(0x8126, 0x64A, BAR_MMIO64);
    cfg[0x18 / 4] = 0x00000004u;                            /* 64-bit BAR low dword: address 0, type 64-bit */
    cfg[0x1C / 4] = 0x00000002u;                            /* high dword: 2 GiB * 4 = above 4 GiB */
    check("RTL8126 combines the high dword of a 64-bit memory BAR",
          do_probe() && map_phys[0] == 0x200000000ull && map_phys[1] == 0x200000000ull &&
          map_sizes[1] == 0x10000u && mmio_accesses > 0 && io_accesses == 0);
}

static void test_rtl8125_generations(void) {
    prep(0x8125, 0x641, BAR_MMIO64);                       /* RTL8125B */
    check("RTL8125B probe succeeds", do_probe());
    check("RTL8125B named and uses MMIO", strstr(netif.driver, "RTL8125 2.5GbE") && io_accesses == 0);
    check("RTL8125B OCP generation values (E614=0x200, E63E=0)",
          (ocp[0xE614] & 0x0700) == 0x0200 && (ocp[0xE63E] & 0x0C30) == 0);
    check("RTL8125B EEE MAC config writes only E040 bits",
          ocp[0xE040] == 0x0003 && (ocp[0xE040] & 0x1000) == 0 && (ocp[0xE040] & 0x0003) == 0x0003);
    check("RTL8125B coalescing clears 0xa00..0xa7f, keeps 0xa80 sentinel, zeros INT_CFG1",
          get32(0xA00) == 0 && get32(0xA7C) == 0 && regs[0xA80] == 0xAB && get16(0x7A) == 0);
    check("RTL8125B RCR has pause slot (bit 11)", (get32(0x44) & (1u << 11)) != 0);

    prep(0x8125, 0x609, BAR_MMIO64);                       /* RTL8125A */
    check("RTL8125A probe succeeds", do_probe());
    check("RTL8125A OCP generation values (E614=0x300, E63E=0x20)",
          (ocp[0xE614] & 0x0700) == 0x0300 && (ocp[0xE63E] & 0x0C30) == 0x0020);
    check("RTL8125A EEE MAC config also sets EB62 bits",
          (ocp[0xEB62] & 0x0006) == 0x0006 && (ocp[0xE040] & 0x0003) == 0x0003);
    check("RTL8125A clears 0xa00..0xaff coalescing range",
          get32(0xA00) == 0 && get32(0xAFC) == 0);
    check("RTL8125A RCR omits pause slot (bit 11)", (get32(0x44) & (1u << 11)) == 0);
    check("RTL8125A runs EPHY configuration writes", ephy_writes == 12);
}

static void test_legacy_paths(void) {
    prep(0x8168, 0x300, BAR_IO_ONLY);                       /* RTL8111/8168, I/O BAR only */
    check("legacy RTL8168 succeeds with I/O BAR only", do_probe());
    check("legacy I/O path has no MMIO access and stays below 0x100",
          mmio_accesses == 0 && io_accesses > 0 && all_io_below_100() && map_calls == 0);
    check("legacy I/O fallback enables I/O decode, not memory decode", enable_io && !enable_mem);
    check("legacy MAC falls back to MAC0 (no backup register on non-8125)",
          netif.mac[0] == 0x02 && netif.mac[5] == 0x01);
    check("legacy does not run RTL8125 OCP init", (ocp[0xEB58] & 1) == 1 && get16(0x382) == 0);
    check("legacy RCR uses 8111/8168 layout", get32(0x44) == ((1u << 15) | (7u << 8) | 0x0E));
    check("legacy TX config keeps auto-FIFO for 8168E-VL generation",
          get32(0x40) == (0x03000700u | (1u << 7)));
    check("legacy sets MTPS and CPlusCmd PCIMulRW only where expected",
          regs[0xEC] == 0x3B && (get16(0xE0) & 0x60) == 0 && (get16(0xE0) & 0x08) == 0);

    prep(0x8168, 0x300, BAR_MMIO32);                        /* RTL8111/8168 over MMIO */
    check("legacy RTL8168 succeeds over 32-bit memory BAR", do_probe());
    check("legacy MMIO path maps 256 B and uses no I/O",
          map_calls == 1 && map_sizes[0] == 0x100u && mmio_accesses > 0 && io_accesses == 0);

    prep(0x8169, 0x980, BAR_IO_ONLY);                       /* RTL8169 */
    check("RTL8169 succeeds with I/O BAR only", do_probe());
    check("RTL8169 old path sets PCIMulRW and old RCR/TCR layout",
          (get16(0xE0) & 0x08) != 0 && get32(0x44) == ((7u << 13) | (7u << 8) | 0x0E) &&
          get32(0x40) == 0x03000700u);
}

static void test_fail_closed(void) {
    prep(0x8126, 0x64A, BAR_IO_ONLY);
    int before_writes = io_writes + mmio_writes;
    check("RTL8126 with I/O BAR only is refused", !do_probe() && claim_calls == 0);
    check("RTL8126 I/O-only refusal happens before any device write",
          io_writes + mmio_writes == before_writes && all_io_below_100());
    check("RTL8126 I/O-only refusal is logged honestly", log_contains("needs its memory BAR"));

    prep(0x8125, 0x641, BAR_IO_ONLY);
    check("RTL8125 with I/O BAR only is refused", !do_probe() && claim_calls == 0);
    check("RTL8125 I/O-only refusal happens before any device write", io_writes + mmio_writes == 0);

    prep(0x8126, 0x64A, BAR_MMIO64);
    map_fail = 1;
    check("RTL8126 fails cleanly when memory BAR cannot be mapped", !do_probe() && claim_calls == 0);
    check("RTL8126 mapping failure falls back to no half-init on I/O", all_io_below_100() && log_contains("needs its memory BAR"));

    prep(0x8126, 0x64A, BAR_MMIO64);
    fail_big_map = 1;
    check("RTL8126 refuses when its 64 KiB BAR cannot be mapped",
          !do_probe() && claim_calls == 0 && map_calls == 2 && log_contains("64 KiB memory BAR"));

    prep(0x8126, 0x64A, BAR_NONE);
    check("adapter with no usable BAR is refused before enable/map",
          !do_probe() && enable_calls == 0 && map_calls == 0 && claim_calls == 0);

    prep(0x8126, 0x64A, BAR_MMIO64);
    fail_alloc_at = 2;                                      /* alloc order: rx ring=0, tx ring=1, rxbuf=2 */
    check("RTL8126 out-of-memory ring allocation fails cleanly",
          !do_probe() && claim_calls == 0 && log_contains("out of memory"));
}

static void test_tx_rx_descriptors(void) {
    prep(0x8126, 0x64A, BAR_MMIO64);
    check("descriptor test probe succeeds", do_probe());
    check("ring allocations have expected sizes/alignment",
          alloc_count == 4 && alloc_sizes[0] == sizeof(test_rdesc_t) * NRX_DESC &&
          alloc_sizes[1] == sizeof(test_rdesc_t) * NTX_DESC &&
          alloc_sizes[2] == NRX_DESC * RX_BUFSZ && alloc_sizes[3] == NTX_DESC * RX_BUFSZ &&
          (((uintptr_t)alloc_ptrs[0] & 255u) == 0));
    test_rdesc_t *txd = alloc_ptrs[1];
    uint8_t *txbuf = alloc_ptrs[3];
    test_rdesc_t *rxd = alloc_ptrs[0];
    uint8_t *rxbuf = alloc_ptrs[2];
    check("TX ring last descriptor marked EOR", (txd[NTX_DESC - 1].opts1 & (1u << 30)) != 0);

    /* TX: short frame padded to 60 bytes, legacy descriptor bits, 8125 doorbell */
    uint8_t frame[64];
    for (int i = 0; i < 42; i++) frame[i] = (uint8_t)(i * 3 + 1);
    check("RTL8126 send accepts frame", ops.send && ops.send(frame, 42));
    check("RTL8126 TX descriptor uses OWN|FS|LS and padded length 60",
          txd[0].opts1 == ((1u << 31) | (1u << 29) | (1u << 28) | 60) && txd[0].opts2 == 0);
    check("RTL8126 TX buffer contains frame and zero padding",
          memcmp(txbuf, frame, 42) == 0 && txbuf[42] == 0 && txbuf[59] == 0);
    check("RTL8126 TX doorbell is written to 0x90", get16(0x90) == 0x0001);

    /* RX: one valid frame (length includes FCS), poll re-arms descriptor */
    rx_calls = 0;
    uint8_t dhcp_like[590];
    for (int i = 0; i < (int)sizeof dhcp_like; i++) dhcp_like[i] = (uint8_t)(i ^ 0x5A);
    memcpy(rxbuf, dhcp_like, sizeof dhcp_like);
    memset(rxbuf + sizeof dhcp_like, 0xAA, 4);              /* FCS bytes */
    rxd[0].opts1 = (1u << 29) | (1u << 28) | (uint32_t)(sizeof dhcp_like + 4);
    rxd[0].opts2 = 0x12345678u;
    put32(0x3C, 0x00000001u);                               /* ISR_8125 */
    ops.poll();
    check("RTL8126 RX delivers frame without FCS",
          rx_calls == 1 && rx_capture_len == sizeof dhcp_like &&
          memcmp(rx_capture, dhcp_like, sizeof dhcp_like) == 0);
    check("RTL8126 RX re-arms descriptor and clears ISR",
          rxd[0].opts1 == ((1u << 31) | RX_BUFSZ) && rxd[0].opts2 == 0 && get32(0x3C) == 1);

    /* RX: error and fragment cases are dropped and counted, ring still advances */
    uint32_t drops = netif.rx_dropped;
    rxd[1].opts1 = (1u << 29) | (1u << 28) | (1u << 21) | 100;   /* RX_RES */
    ops.poll();
    check("RTL8126 RX status-error frame is dropped", rx_calls == 1 && netif.rx_dropped == drops + 1);
    check("RTL8126 RX dropped descriptor is still re-armed", rxd[1].opts1 == ((1u << 31) | RX_BUFSZ));
    rxd[2].opts1 = (1u << 29) | 100;                             /* no LS: fragmented */
    ops.poll();
    check("RTL8126 RX fragmented frame is dropped", rx_calls == 1 && netif.rx_dropped == drops + 2);
    rxd[3].opts1 = (1u << 29) | (1u << 28) | 4;                  /* runt (only FCS) */
    ops.poll();
    check("RTL8126 RX FCS-only frame is dropped", rx_calls == 1 && netif.rx_dropped == drops + 3);
    rxd[4].opts1 = (1u << 29) | (1u << 28) | (RX_BUFSZ + 20);    /* longer than buffer */
    ops.poll();
    check("RTL8126 RX oversized descriptor frame is dropped", rx_calls == 1 && netif.rx_dropped == drops + 4);

    /* RX ring wrap: all remaining descriptors ready, last one re-arms with EOR */
    for (int i = 5; i < NRX_DESC; i++) {
        memcpy(rxbuf + (size_t)i * RX_BUFSZ, dhcp_like, 18);
        rxd[i].opts1 = (1u << 29) | (1u << 28) | (18 + 4);
    }
    ops.poll();
    check("RTL8126 RX drains full ring and wraps with EOR on last descriptor",
          rx_calls == 1 + (NRX_DESC - 5) &&
          rxd[NRX_DESC - 1].opts1 == ((1u << 31) | (1u << 30) | RX_BUFSZ));
    check("RTL8126 RX delivered last tiny frame without FCS",
          rx_capture_len == 18 && memcmp(rx_capture, dhcp_like, 18) == 0);
    check("RTL8126 link callback reads PHYSTATUS", ops.link_up && ops.link_up());

    /* Legacy RTL8168 TX doorbell uses the 0x38 register with NPQ */
    prep(0x8168, 0x300, BAR_IO_ONLY);
    check("legacy descriptor test probe succeeds", do_probe());
    check("legacy send uses TPPOLL 0x38", ops.send && ops.send(frame, 42) && regs[0x38] == 0x40);
}

int main(void) {
    test_rtl8126_full();
    test_rtl8125_generations();
    test_legacy_paths();
    test_fail_closed();
    test_tx_rx_descriptors();
    printf("rtl8169test: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
