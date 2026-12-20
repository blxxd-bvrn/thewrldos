/* Host checks for the Intel Gen9 bring-up driver. PCI config space, MMIO and
 * the timer are mocked; no GPU, VM or privileged instruction is needed. */
#include "kernel.h"
#include "devmgr.h"
#include "intelgpu.h"

int printf(const char *, ...);
int vsnprintf(char *, size_t, const char *, va_list);

#define TEST_FW_RENDER 0x0A278u
#define TEST_FW_ACK    0x00D84u
#define TEST_GTT_OFF   0x00800000u
#define TEST_WORDS     (2u * 1024u * 1024u / 4u)

static uint32_t regs[TEST_WORDS];
static bool auto_ack, leave_ack, sticky_ack, dead_mmio;
static uint32_t now;
static int map_calls, enable_calls;
static bool map_result, bar_io;
static uint64_t bar_base;
static uint32_t mapped_phys_size;
static uint64_t mapped_phys;
static int reads_ack, writes_fw, reads_total, writes_total, bad_access, other_writes;
static uint32_t max_read_off, max_write_off;
static char logs[2][256];
static int log_calls;
static int checks, failures;

static void check(const char *name, bool good) {
    checks++;
    if (!good) { printf("FAIL %s\n", name); failures++; }
}

static void reset(void) {
    memset(regs, 0, sizeof regs);
    auto_ack = true; leave_ack = false; sticky_ack = false; dead_mmio = false; now = 0;
    map_calls = enable_calls = 0; map_result = true; bar_io = false;
    bar_base = 0xE0000000ull; mapped_phys = 0; mapped_phys_size = 0;
    reads_ack = writes_fw = reads_total = writes_total = bad_access = other_writes = 0;
    max_read_off = max_write_off = 0; log_calls = 0;
    memset(logs, 0, sizeof logs);
    regs[0x2030 / 4] = 0x00000140;   /* RCS ring tail */
    regs[0x2034 / 4] = 0x00000120;   /* head */
    regs[0x2038 / 4] = 0x10000000;   /* start */
    regs[0x203C / 4] = 0x00003001;   /* ctl: 4 pages, valid */
    regs[0x209C / 4] = 0x01000000;
    regs[0x229C / 4] = 0x00008000;
}

uint32_t timer_ticks(void) { return now++; }
void klog(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    if (log_calls < 2) vsnprintf(logs[log_calls], sizeof logs[log_calls], fmt, ap);
    va_end(ap);
    log_calls++;
}
void pci_enable(const pci_dev_t *p, bool io, bool mem) {
    (void)p; (void)io; (void)mem;
    enable_calls++;
}
uint64_t pci_bar64(const pci_dev_t *p, int i, bool *is_io) {
    (void)p;
    if (is_io) *is_io = bar_io;
    return i == 0 ? bar_base : 0;
}
uintptr_t paging_map_mmio(uint64_t physical, uint32_t size) {
    map_calls++;
    mapped_phys = physical;
    mapped_phys_size = size;
    return map_result ? (uintptr_t)0x1000 : 0;
}

uint32_t intelgpu_test_mmio_read(uint32_t off) {
    reads_total++;
    if (off > max_read_off) max_read_off = off;
    if ((off & 3) || off >= TEST_GTT_OFF || off >= TEST_WORDS * 4) { bad_access++; return 0xFFFFFFFFu; }
    if (dead_mmio) return 0xFFFFFFFFu;
    if (off == TEST_FW_ACK) reads_ack++;
    return regs[off / 4];
}
void intelgpu_test_mmio_write(uint32_t off, uint32_t value) {
    writes_total++;
    if (off > max_write_off) max_write_off = off;
    if ((off & 3) || off >= TEST_GTT_OFF || off >= TEST_WORDS * 4) { bad_access++; return; }
    if (off != TEST_FW_RENDER) other_writes++;
    regs[off / 4] = value;
    if (off == TEST_FW_RENDER) {
        writes_fw++;
        if (value & 1) { if (auto_ack) regs[TEST_FW_ACK / 4] = 1; }
        else if (!leave_ack && !sticky_ack) regs[TEST_FW_ACK / 4] = 0;
    }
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
    bar_base = 0x2E0000000ull;   /* 64-bit BAR above 4 GiB, as on many real machines */
    check("Gen9 Skylake probe succeeds", intelgpu_probe(&p));
    check("probe enables memory decode and maps the full 16 MiB BAR0",
          enable_calls == 1 && map_calls == 1 && mapped_phys == bar_base && mapped_phys_size == 16u * 1024u * 1024u);
    check("probe requests and releases render forcewake",
          writes_fw == 2 && regs[TEST_FW_RENDER / 4] == 0 && reads_ack > 0);
    check("probe reports the detected model", !strcmp(intelgpu_name(), "Intel Skylake GT2") &&
          intelgpu_available() && strstr(intelgpu_status(), "render forcewake OK"));
    check("probe keeps firmware scanout and CPU rendering", strstr(intelgpu_status(), "firmware scanout and CPU rendering remain active") != NULL);
    check("probe logs the register readback", log_calls == 2 && strstr(logs[0], "8086:1916") &&
          strstr(logs[0], "render forcewake ack=00000001") && strstr(logs[1], "CPU 3D fallback active"));
    check("probe only touches MMIO below the GTT half",
          bad_access == 0 && other_writes == 0 && max_write_off == TEST_FW_RENDER && max_read_off < TEST_GTT_OFF);
    {
        char diag[640];
        intelgpu_diagnostics(diag, sizeof diag);
        check("diagnostics include adapter, BAR and ring readback",
              strstr(diag, "8086:1916") && strstr(diag, "GTTMMADR mapped") &&
              strstr(diag, "ctl=00003001") && strstr(diag, "start=10000000") &&
              strstr(diag, "head=00000120") && strstr(diag, "tail=00000140") &&
              strstr(diag, "render forcewake OK"));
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
          map_calls == 1 && writes_fw == 0 && strstr(intelgpu_status(), "cannot map") != NULL);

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

    /* One representative ID from each family reaches the right name through the probe. */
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

int main(void) {
    match_tests();
    probe_tests();
    printf("Intel Gen9 bring-up tests: %s (%d checks)\n", failures ? "FAILED" : "passed", checks);
    return failures ? 1 : 0;
}
