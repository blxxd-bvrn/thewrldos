/* Host checks for the NVIDIA Nouveau-style read-only probe core.
 * PCI config, timer, logging, paging and MMIO are mocked. */
#include "kernel.h"
#include "bootinfo.h"
#include "nouveau.h"
#include "nouveau_internal.h"

int printf(const char *, ...);
int vsnprintf(char *, size_t, const char *, va_list);

static uint32_t mmio[NOUVEAU_BAR0_BYTES / 4];
static uint32_t mmio_snapshot[NOUVEAU_BAR0_BYTES / 4];
static int map_calls, enable_calls, enable_io, enable_mem, cfg_write_calls;
static bool map_result, bar_io;
static uint64_t bar_base, mapped_phys;
static uint32_t mapped_size;
static uintptr_t last_mapped;
static bool dead_mmio;
static char logs[8][512];
static int log_calls;
static int checks, failures;

bootinfo_t bootinfo;

static void check(const char *name, bool good) {
    checks++;
    if (!good) { printf("FAIL %s\n", name); failures++; }
}

static void reset(void) {
    memset(mmio, 0, sizeof mmio);
    mmio[0] = 0x12345678u;
    mmio[1] = 0x9ABCDEF0u;
    memset(&bootinfo, 0, sizeof bootinfo);
    map_calls = enable_calls = enable_io = enable_mem = cfg_write_calls = 0;
    map_result = true; bar_io = false;
    bar_base = 0xFE000000ull;
    mapped_phys = 0; mapped_size = 0; last_mapped = 0;
    dead_mmio = false;
    log_calls = 0;
    memset(logs, 0, sizeof logs);
    memcpy(mmio_snapshot, mmio, sizeof mmio);
}

uint32_t timer_ticks(void) { return 0; }
void klog(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    if (log_calls < (int)ARRAY_LEN(logs)) vsnprintf(logs[log_calls], sizeof logs[log_calls], fmt, ap);
    va_end(ap);
    log_calls++;
}
void pci_enable(const pci_dev_t *p, bool io, bool mem) {
    (void)p;
    enable_calls++;
    if (io) enable_io = 1;
    if (mem) enable_mem = 1;
}
uint32_t pci_cfg_read(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off) {
    (void)bus; (void)dev; (void)fn; (void)off;
    return 0;
}
void pci_cfg_write(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t off, uint32_t v) {
    (void)bus; (void)dev; (void)fn; (void)off; (void)v;
    cfg_write_calls++;
}
uint64_t pci_bar64(const pci_dev_t *p, int i, bool *is_io) {
    (void)p;
    if (is_io) *is_io = (i == 0) ? bar_io : false;
    return (i == 0) ? bar_base : 0;
}
uintptr_t paging_map_mmio(uint64_t physical, uint32_t size) {
    map_calls++;
    mapped_phys = physical; mapped_size = size;
    if (!map_result) return 0;
    if (dead_mmio) memset(mmio, 0xFF, sizeof mmio);
    last_mapped = (uintptr_t)mmio;
    return last_mapped;
}

static pci_dev_t dev(uint16_t vendor, uint16_t device, uint8_t cls) {
    pci_dev_t p = { 0 };
    p.bus = 0; p.dev = 1; p.fn = 0; p.vendor = vendor; p.device = device; p.cls = cls;
    return p;
}

static void match_tests(void) {
    static const struct { uint16_t id; const char *gen; bool gsp; const char *name_part; } ids[] = {
        { 0x1180, "Kepler", false, "GTX 680" },
        { 0x1380, "Maxwell", false, "GTX 750 Ti" },
        { 0x1B81, "Pascal", false, "GTX 1070" },
        { 0x1C82, "Pascal", false, "GTX 1050 Ti" },
        { 0x1DB6, "Volta", false, "Titan V" },
        { 0x1E82, "Turing", true, "RTX 2080" },
        { 0x2182, "Turing", true, "GTX 1660 Ti" },
        { 0x2204, "Ampere", true, "RTX 3090" },
        { 0x2504, "Ampere", true, "RTX 3060" },
        { 0x2684, "Ada", true, "RTX 4090" },
        { 0x2704, "Ada", true, "RTX 4080" },
        { 0x2803, "Ada", true, "RTX 4060 Ti" },
        { 0x2B85, "Blackwell", true, "RTX 5090" },
    };
    bool all = true;
    for (size_t i = 0; i < ARRAY_LEN(ids); i++) {
        pci_dev_t p = dev(0x10DE, ids[i].id, 0x03);
        if (!nouveau_match(&p)) all = false;
        reset(); bootinfo.cmdline = "nouveau=probe";
        if (!nouveau_probe(&p) || strcmp(nouveau_generation(), ids[i].gen) != 0 ||
            strstr(nouveau_name(), ids[i].name_part) == NULL) all = false;
        if (ids[i].gsp) {
            if (strstr(nouveau_status(), "GSP required") == NULL) all = false;
        } else {
            if (strstr(nouveau_status(), "GSP not required") == NULL) all = false;
        }
    }
    check("known NVIDIA generation IDs match and map name/generation/GSP", all);

    pci_dev_t p = dev(0x10DE, 0x1234, 0x03);
    check("unknown NVIDIA display ID is rejected", !nouveau_match(&p));
    reset(); bootinfo.cmdline = "nouveau=probe";
    check("unknown NVIDIA probe fails without touching BAR",
          !nouveau_probe(&p) && enable_calls == 0 && map_calls == 0 && cfg_write_calls == 0);
    p = dev(0x1002, 0x67DF, 0x03);
    check("non-NVIDIA vendor is rejected", !nouveau_match(&p));
    reset(); bootinfo.cmdline = "nouveau=probe";
    check("non-NVIDIA probe is rejected", !nouveau_probe(&p) && map_calls == 0);
    p = dev(0x10DE, 0x2803, 0x02);
    check("non-display NVIDIA function is rejected", !nouveau_match(&p));
    check("NULL device is rejected", !nouveau_match(NULL));
}

static void probe_tests(void) {
    pci_dev_t p = dev(0x10DE, 0x2803, 0x03);

    reset();
    check("default boot does not probe or claim",
          !nouveau_probe(&p) && enable_calls == 0 && map_calls == 0 &&
          !nouveau_available() && strstr(nouveau_status(), "not requested"));
    reset();
    check("default helper reports no request", !nouveau_cmdline_requested());
    reset(); bootinfo.cmdline = "quiet splash";
    check("unrelated cmdline does not probe", !nouveau_probe(&p) && map_calls == 0);
    reset(); bootinfo.cmdline = "nouveau=off";
    check("nouveau=off declines the probe",
          !nouveau_probe(&p) && map_calls == 0 && enable_calls == 0 &&
          strstr(nouveau_status(), "off"));
    bootinfo.cmdline = "nouveau=off";
    check("nouveau=off is not a request", !nouveau_cmdline_requested());

    bootinfo.cmdline = "nouveau";
    check("bare nouveau token requests probe", nouveau_cmdline_requested());
    reset(); bootinfo.cmdline = "nouveau";
    check("bare nouveau token probes", nouveau_probe(&p) && nouveau_available());
    bootinfo.cmdline = "nouveau=validate";
    check("nouveau=validate requests probe", nouveau_cmdline_requested());

    reset(); bootinfo.cmdline = "nouveau=probe";
    check("read-only probe succeeds on a live BAR0", nouveau_probe(&p) && nouveau_available());
    check("probe enables memory decode and maps 16 MiB BAR0",
          enable_calls == 1 && enable_mem == 1 && enable_io == 0 && map_calls == 1 &&
          mapped_phys == bar_base && mapped_size == NOUVEAU_BAR0_BYTES &&
          nouveau_bar0_physical() == bar_base && nouveau_bar0_mapped() == (uintptr_t)mmio);
    check("probe performs no MMIO or config writes",
          memcmp(mmio, mmio_snapshot, sizeof mmio) == 0 && cfg_write_calls == 0);
    check("probe reports name, Ada generation and GSP requirement",
          strcmp(nouveau_generation(), "Ada") == 0 &&
          strstr(nouveau_name(), "RTX 4060 Ti") != NULL &&
          nouveau_pci() != NULL && strstr(nouveau_status(), "GSP") != NULL);
    check("probe status explicitly says read-only and disclaims driver/modeset/3D",
          strstr(nouveau_status(), "read-only") &&
          strstr(nouveau_status(), "no driver") &&
          strstr(nouveau_status(), "no modeset") &&
          strstr(nouveau_status(), "no 3D") &&
          strstr(nouveau_status(), "no GSP firmware loading"));
    check("probe logs name, generation, GSP, BAR0 and BOOT0/BOOT1",
          log_calls >= 1 && strstr(logs[0], "10de:2803") &&
          strstr(logs[0], "RTX 4060 Ti") && strstr(logs[0], "generation=Ada") &&
          strstr(logs[0], "GSP required") && strstr(logs[0], "BAR0") &&
          strstr(logs[0], "12345678/9abcdef0") && strstr(logs[0], "read-only"));

    char diag[768];
    nouveau_diagnostics(diag, sizeof diag);
    check("diagnostics state no GSP firmware loading/modeset/3D and no physical validation",
          strstr(diag, "generation=Ada") && strstr(diag, "GSP=required") &&
          strstr(diag, "read-only") &&
          strstr(diag, "no driver") && strstr(diag, "no modeset") &&
          strstr(diag, "no 3D") && strstr(diag, "no GSP firmware loading") &&
          strstr(diag, "physical validation not performed") &&
          strstr(diag, "physical validation performed") == NULL);
    check("stage summary is read-only probe only",
          strstr(nouveau_stage_summary(), "read-only MMIO probe") != NULL);
    check("out-of-bounds MMIO reads return all ones",
          nouveau_mmio_read(NOUVEAU_BAR0_BYTES) == 0xFFFFFFFFu);

    reset(); bootinfo.cmdline = "nouveau=probe";
    bar_base = 0x200000000ull;
    check("64-bit BAR0 above 4 GiB is mapped",
          nouveau_probe(&p) && mapped_phys == bar_base &&
          mapped_size == NOUVEAU_BAR0_BYTES);
}

static void validate_tests(void) {
    pci_dev_t p = dev(0x10DE, 0x2684, 0x03);

    reset(); bootinfo.cmdline = "nouveau=validate";
    check("nouveau=validate probes and emits read-only diagnostics",
          nouveau_probe(&p) && nouveau_available() && map_calls == 1 &&
          log_calls >= 2 && strstr(logs[log_calls - 1], "validate") != NULL &&
          strstr(logs[log_calls - 1], "no GSP firmware loading") != NULL &&
          memcmp(mmio, mmio_snapshot, sizeof mmio) == 0 && cfg_write_calls == 0);
    check("validate status stays read-only and not physically validated",
          strstr(nouveau_status(), "read-only") &&
          strstr(nouveau_status(), "no driver") &&
          strstr(nouveau_status(), "no modeset") &&
          strstr(nouveau_status(), "no 3D") &&
          strstr(nouveau_status(), "physical validation not performed") &&
          strstr(nouveau_status(), "physical validation performed") == NULL);
    char diag[768];
    nouveau_diagnostics(diag, sizeof diag);
    check("validate diagnostics include BOOT0/BOOT1 and read-only wording",
          strstr(diag, "BOOT0=12345678") && strstr(diag, "BOOT1=9abcdef0") &&
          strstr(diag, "generation=Ada") && strstr(diag, "GSP=required") &&
          strstr(diag, "no GSP firmware loading") &&
          strstr(diag, "physical validation not performed"));
    check("validate stage summary mentions validation diagnostics",
          strstr(nouveau_stage_summary(), "validation diagnostics") != NULL);
}

static void modeset_tests(void) {
    pci_dev_t p = dev(0x10DE, 0x2803, 0x03);

    reset(); bootinfo.cmdline = "nouveau=modeset";
    check("nouveau=modeset helper still routes to a probe attempt",
          nouveau_cmdline_requested());
    reset(); bootinfo.cmdline = "nouveau=modeset";
    check("GSP card rejects legacy modeset",
          !nouveau_probe(&p) && !nouveau_available() &&
          strstr(nouveau_status(), "requires the GSP backend") != NULL &&
          enable_calls == 0 && map_calls == 0 && cfg_write_calls == 0 &&
          memcmp(mmio, mmio_snapshot, sizeof mmio) == 0);
    reset(); bootinfo.cmdline = "nouveau=probe,modeset";
    check("comma-combined probe+modeset on GSP card is rejected",
          !nouveau_probe(&p) && strstr(nouveau_status(), "requires the GSP backend"));
    reset(); bootinfo.cmdline = "nouveau=validate,modeset";
    check("comma-combined validate+modeset on GSP card is rejected",
          !nouveau_probe(&p) && strstr(nouveau_status(), "requires the GSP backend"));
    reset(); bootinfo.cmdline = "nouveau=probe,validate";
    check("comma-combined probe+validate runs read-only validation",
          nouveau_probe(&p) && nouveau_available() &&
          strstr(nouveau_status(), "validation diagnostics") != NULL &&
          log_calls >= 2 && cfg_write_calls == 0 &&
          memcmp(mmio, mmio_snapshot, sizeof mmio) == 0);

    pci_dev_t old = dev(0x10DE, 0x1B81, 0x03);
    reset(); bootinfo.cmdline = "nouveau=modeset";
    mmio[0x600000 / 4] = 0x1000;
    mmio[0x600004 / 4] = 0x1000;
    check("legacy PCRTC discovery accepts a plausible base",
          nouveau_probe(&old) && nouveau_available() &&
          strstr(nouveau_status(), "legacy") != NULL);
}

static void failure_tests(void) {
    pci_dev_t p = dev(0x10DE, 0x2204, 0x03);
    char diag[512];

    reset(); bootinfo.cmdline = "nouveau=probe"; bar_io = true;
    check("I/O BAR0 is rejected before enable/map",
          !nouveau_probe(&p) && enable_calls == 0 && map_calls == 0);
    reset(); bootinfo.cmdline = "nouveau=probe"; bar_base = 0;
    check("zero BAR0 is rejected before enable/map",
          !nouveau_probe(&p) && enable_calls == 0 && map_calls == 0);
    reset(); bootinfo.cmdline = "nouveau=probe"; map_result = false;
    check("unmappable BAR0 fails cleanly",
          !nouveau_probe(&p) && map_calls == 1 &&
          strstr(nouveau_status(), "cannot map"));
    reset(); bootinfo.cmdline = "nouveau=probe"; dead_mmio = true;
    check("dead all-ones MMIO is rejected",
          !nouveau_probe(&p) && !nouveau_available() &&
          strstr(nouveau_status(), "did not respond"));
    nouveau_diagnostics(diag, sizeof diag);
    check("failed probe diagnostics remain read-only and unvalidated",
          strstr(diag, "read-only") && strstr(diag, "no GSP firmware loading") &&
          strstr(diag, "no modeset") && strstr(diag, "no 3D") &&
          strstr(diag, "physical validation not performed") &&
          strstr(diag, "physical validation performed") == NULL);

    reset(); bootinfo.cmdline = "nouveau=probe";
    mmio[0] = 0xFFFFFFFFu; mmio[1] = 0x11111111u;
    check("one live BOOT word is enough when only BOOT0 is dead",
          nouveau_probe(&p) && nouveau_available());

    reset(); bootinfo.cmdline = "nouveau=probe";
    mmio[0] = 0x22222222u; mmio[1] = 0xFFFFFFFFu;
    check("one live BOOT word is enough when only BOOT1 is dead",
          nouveau_probe(&p) && nouveau_available());

    reset(); bootinfo.cmdline = "nouveau=probe";
    check("successful probe never writes MMIO or config space",
          nouveau_probe(&p) && memcmp(mmio, mmio_snapshot, sizeof mmio) == 0 &&
          cfg_write_calls == 0);
}

int main(void) {
    match_tests();
    probe_tests();
    validate_tests();
    modeset_tests();
    failure_tests();
    printf("nouveautest: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
