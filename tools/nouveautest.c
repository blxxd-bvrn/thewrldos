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
static bool mem_result = true, vm_result = true, cmd_result = true;
static int mem_calls, vm_calls, cmd_calls, mem_diag_calls, vm_diag_calls, cmd_diag_calls;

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
    mem_result = vm_result = cmd_result = true;
    mem_calls = vm_calls = cmd_calls = 0;
    mem_diag_calls = vm_diag_calls = cmd_diag_calls = 0;
    memcpy(mmio_snapshot, mmio, sizeof mmio);
}

/* Weak stubs so nouveau.c can be linked without the core modules; the real
 * nouveau_mem.c/nouveau_cmd.c paths are exercised in nouveaucoretest. */
__attribute__((weak)) bool nouveau_legacy_init(void) { return false; }
__attribute__((weak)) bool nouveau_mem_probe(void) { mem_calls++; return mem_result; }
__attribute__((weak)) bool nouveau_vm_probe(void) { vm_calls++; return vm_result; }
__attribute__((weak)) bool nouveau_cmd_probe(void) { cmd_calls++; return cmd_result; }
__attribute__((weak)) const char *nouveau_mem_status(void) {
    return mem_result ? "stub VRAM ready (not physically validated)" : "stub VRAM failed";
}
__attribute__((weak)) const char *nouveau_vm_status(void) {
    return vm_result ? "stub VMM ready (not physically validated)" : "stub VMM failed";
}
__attribute__((weak)) const char *nouveau_cmd_status(void) {
    return cmd_result ? "stub PFIFO ready (not physically validated)" : "stub PFIFO failed";
}
__attribute__((weak)) void nouveau_mem_diagnostics(char *out, size_t cap) {
    mem_diag_calls++;
    if (out && cap) snprintf(out, cap, "NVIDIA VRAM: stub diagnostics");
}
__attribute__((weak)) void nouveau_vm_diagnostics(char *out, size_t cap) {
    vm_diag_calls++;
    if (out && cap) snprintf(out, cap, "NVIDIA VMM: stub diagnostics");
}
__attribute__((weak)) void nouveau_cmd_diagnostics(char *out, size_t cap) {
    cmd_diag_calls++;
    if (out && cap) snprintf(out, cap, "NVIDIA PFIFO: stub diagnostics");
}
__attribute__((weak)) bool nouveau_mem_ready(void) { return mem_calls > 0 && mem_result; }
__attribute__((weak)) bool nouveau_vm_ready(void) { return vm_calls > 0 && vm_result; }
__attribute__((weak)) bool nouveau_cmd_ready(void) { return cmd_calls > 0 && cmd_result; }
__attribute__((weak)) uint64_t nouveau_vm_root_addr(void) { return 0; }
__attribute__((weak)) bool nouveau_cmd_wedged(void) { return false; }
__attribute__((weak)) uint64_t nouveau_cmd_last_completed(void) { return 0; }
__attribute__((weak)) bool nouveau_cmd_submit(const uint32_t *w, uint32_t n, uint32_t t, uint64_t *f) {
    (void)w; (void)n; (void)t; if (f) *f = 0; return false;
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

    reset(); bootinfo.cmdline = "nouveau=gspbootpre";
    check("nouveau=gspbootpre requests the GSP preflight path",
          nouveau_cmdline_requested());
    check("host probe parses gspbootpre option",
          nouveau_probe(&p) && nouveau_available() &&
          strstr(nouveau_status(), "GSP option parsed") != NULL);
    reset(); bootinfo.cmdline = "nouveau=gspbootpre,off";
    check("gspbootpre,off is declined", !nouveau_cmdline_requested());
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

    /* New pre-GSP memory/VMM/PFIFO option parsing with stage stubs. */
    pci_dev_t pascal = dev(0x10DE, 0x1C82, 0x03); /* GP107 */
    reset(); bootinfo.cmdline = "nouveau=mem";
    check("nouveau=mem probes and runs only the VRAM stage",
          nouveau_probe(&pascal) && mem_calls == 1 && vm_calls == 0 && cmd_calls == 0 &&
          strstr(nouveau_stage_summary(), "VRAM foundation") != NULL &&
          strstr(nouveau_status(), "physical validation pending") != NULL);
    reset(); bootinfo.cmdline = "nouveau=vm";
    check("nouveau=vm implies mem and runs the VMM stage",
          nouveau_probe(&pascal) && mem_calls == 1 && vm_calls == 1 && cmd_calls == 0 &&
          strstr(nouveau_stage_summary(), "VMM foundation") != NULL);
    reset(); bootinfo.cmdline = "nouveau=cmd";
    check("nouveau=cmd implies mem+vm and runs PFIFO",
          nouveau_probe(&pascal) && mem_calls == 1 && vm_calls == 1 && cmd_calls == 1 &&
          strstr(nouveau_stage_summary(), "PFIFO channel foundation") != NULL);
    reset(); bootinfo.cmdline = "nouveau=ring";
    check("nouveau=ring alias runs mem+vm+cmd",
          nouveau_probe(&pascal) && mem_calls == 1 && vm_calls == 1 && cmd_calls == 1);
    reset(); bootinfo.cmdline = "nouveau=all";
    check("nouveau=all runs mem+vm+cmd (not modeset/gsp)",
          nouveau_probe(&pascal) && mem_calls == 1 && vm_calls == 1 && cmd_calls == 1 &&
          memcmp(mmio, mmio_snapshot, sizeof mmio) == 0);
    reset(); bootinfo.cmdline = "nouveau=mem,off";
    check("nouveau=mem,off clears the memory stage request",
          !nouveau_cmdline_requested());
    bootinfo.cmdline = "nouveau=off,mem";
    check("nouveau=off,mem re-enables the memory stage request",
          nouveau_cmdline_requested());
    reset(); bootinfo.cmdline = "nouveau=cmd"; mem_result = false;
    check("failed VRAM stage stops VMM/PFIFO and falls back",
          !nouveau_probe(&pascal) && !nouveau_available() &&
          mem_calls == 1 && vm_calls == 0 && cmd_calls == 0 &&
          strstr(nouveau_status(), "stub VRAM failed") &&
          strstr(nouveau_status(), "CPU fallback") != NULL);
    reset(); bootinfo.cmdline = "nouveau=cmd"; vm_result = false;
    check("failed VMM stage skips PFIFO",
          !nouveau_probe(&pascal) && mem_calls == 1 && vm_calls == 1 && cmd_calls == 0 &&
          strstr(nouveau_status(), "stub VMM failed"));
    reset(); bootinfo.cmdline = "nouveau=cmd"; cmd_result = false;
    check("failed PFIFO stage fails the probe cleanly",
          !nouveau_probe(&pascal) && mem_calls == 1 && vm_calls == 1 && cmd_calls == 1 &&
          strstr(nouveau_status(), "stub PFIFO failed"));
    reset(); bootinfo.cmdline = "nouveau=mem";
    check("GSP card rejects pre-GSP memory stage before BAR map",
          !nouveau_probe(&p) && !nouveau_available() &&
          strstr(nouveau_status(), "requires the GSP backend") &&
          enable_calls == 0 && map_calls == 0 && cfg_write_calls == 0 &&
          memcmp(mmio, mmio_snapshot, sizeof mmio) == 0);
    reset(); bootinfo.cmdline = "nouveau=cmd";
    check("GSP card rejects PFIFO stage before BAR map",
          !nouveau_probe(&p) && !nouveau_available() &&
          strstr(nouveau_status(), "requires the GSP backend") &&
          enable_calls == 0 && map_calls == 0);
    reset(); bootinfo.cmdline = "nouveau=cmd";
    check("successful core-stage probe appends stage diagnostics",
          nouveau_probe(&pascal) && mem_diag_calls >= 1 && vm_diag_calls >= 1 &&
          cmd_diag_calls >= 1);
    char stage_diag[1200];
    nouveau_diagnostics(stage_diag, sizeof stage_diag);
    check("diagnostics include VRAM/VMM/PFIFO stage lines",
          strstr(stage_diag, "NVIDIA VRAM: stub") &&
          strstr(stage_diag, "NVIDIA VMM: stub") &&
          strstr(stage_diag, "NVIDIA PFIFO: stub") &&
          strstr(stage_diag, "physical validation not performed"));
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
