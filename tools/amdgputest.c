/* Host checks for the AMD GCN read-only probe core.
 * PCI config, timer, logging, paging and the DCE stage are mocked. */
#include "kernel.h"
#include "bootinfo.h"
#include "amdgpu.h"
#include "amdgpu_internal.h"

int printf(const char *, ...);
int vsnprintf(char *, size_t, const char *, va_list);

static uint32_t mmio[AMDGPU_MMIO_BYTES / 4];
static uint32_t mmio_snapshot[AMDGPU_MMIO_BYTES / 4];
static int map_calls, enable_calls, enable_io, enable_mem;
static bool map_result, bar_io;
static uint64_t bar_base, mapped_phys;
static uint32_t mapped_size;
static uintptr_t last_mapped;
static bool dead_mmio;
static char logs[8][512];
static int log_calls;
static int checks, failures;
static bool dce_active, dce_validate_result, dce_apply_result;
static int validate_calls, apply_calls, dce_diag_calls;
static bool mem_result = true, gart_result = true, cmd_result = true;
static int mem_calls, gart_calls, cmd_calls, mem_diag_calls, gart_diag_calls, cmd_diag_calls;

bootinfo_t bootinfo;
fb_info_t fb_info;
void gfx_refresh_framebuffer(void) {}

static void check(const char *name, bool good) {
    checks++;
    if (!good) { printf("FAIL %s\n", name); failures++; }
}

static void reset(void) {
    memset(mmio, 0, sizeof mmio);
    mmio[0] = 0x00001234u;
    mmio[1] = 0x00005678u;
    memset(&bootinfo, 0, sizeof bootinfo);
    map_calls = enable_calls = enable_io = enable_mem = 0;
    map_result = true; bar_io = false;
    bar_base = 0xFE000000ull;
    mapped_phys = 0; mapped_size = 0; last_mapped = 0;
    dead_mmio = false;
    log_calls = 0;
    memset(logs, 0, sizeof logs);
    dce_active = false;
    dce_validate_result = dce_apply_result = true;
    validate_calls = apply_calls = dce_diag_calls = 0;
    mem_result = gart_result = cmd_result = true;
    mem_calls = gart_calls = cmd_calls = mem_diag_calls = gart_diag_calls = cmd_diag_calls = 0;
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
}
uint64_t pci_bar64(const pci_dev_t *p, int i, bool *is_io) {
    (void)p;
    if (is_io) *is_io = (i == 5) ? bar_io : false;
    return (i == 5) ? bar_base : 0;
}
uintptr_t paging_map_mmio(uint64_t physical, uint32_t size) {
    map_calls++;
    mapped_phys = physical; mapped_size = size;
    if (!map_result) return 0;
    if (dead_mmio) memset(mmio, 0xFF, sizeof mmio);
    last_mapped = (uintptr_t)mmio;
    return last_mapped;
}

/* DCE stage stubs (weak so a real amdgpu_dce.c can also be linked). */
__attribute__((weak)) bool amdgpu_dce_validate(void) { validate_calls++; return dce_validate_result; }
__attribute__((weak)) bool amdgpu_dce_apply(void) { apply_calls++; dce_active = dce_apply_result; return dce_apply_result; }
__attribute__((weak)) bool amdgpu_dce_active(void) { return dce_active; }
__attribute__((weak)) const char *amdgpu_dce_status(void) {
    if (apply_calls) return dce_active ? "stub DCE modeset applied (not physically validated)" : "stub DCE modeset failed";
    if (validate_calls) return "stub DCE validate report only (read-only, physical validation not performed)";
    return "stub DCE idle";
}
__attribute__((weak)) void amdgpu_dce_diagnostics(char *out, size_t cap) {
    dce_diag_calls++;
    if (out && cap) snprintf(out, cap, "DCE stage: read-only stub diagnostics");
}

/* VRAM/GART/PM4 stubs (weak so the real stages can also be linked). */
__attribute__((weak)) bool amdgpu_mem_probe(void) { mem_calls++; return mem_result; }
__attribute__((weak)) bool amdgpu_gart_probe(void) { gart_calls++; return gart_result; }
__attribute__((weak)) bool amdgpu_cmd_probe(void) { cmd_calls++; return cmd_result; }
__attribute__((weak)) const char *amdgpu_mem_status(void) { return mem_result ? "stub VRAM ready (not physically validated)" : "stub VRAM failed"; }
__attribute__((weak)) const char *amdgpu_gart_status(void) { return gart_result ? "stub GART ready (not physically validated)" : "stub GART failed"; }
__attribute__((weak)) const char *amdgpu_cmd_status(void) { return cmd_result ? "stub PM4 ring ready (not physically validated)" : "stub PM4 ring failed"; }
__attribute__((weak)) void amdgpu_mem_diagnostics(char *out, size_t cap) {
    mem_diag_calls++;
    if (out && cap) snprintf(out, cap, "VRAM stage: stub diagnostics");
}
__attribute__((weak)) void amdgpu_gart_diagnostics(char *out, size_t cap) {
    gart_diag_calls++;
    if (out && cap) snprintf(out, cap, "GART stage: stub diagnostics");
}
__attribute__((weak)) void amdgpu_cmd_diagnostics(char *out, size_t cap) {
    cmd_diag_calls++;
    if (out && cap) snprintf(out, cap, "CMD stage: stub diagnostics");
}

static pci_dev_t dev(uint16_t vendor, uint16_t device, uint8_t cls) {
    pci_dev_t p = { 0 };
    p.bus = 0; p.dev = 1; p.fn = 0; p.vendor = vendor; p.device = device; p.cls = cls;
    return p;
}

static void match_tests(void) {
    static const struct { uint16_t id; int gen, dce; } ids[] = {
        { 0x6780, 1, 6 }, { 0x6810, 1, 6 }, { 0x6640, 2, 8 },
        { 0x67B0, 2, 8 }, { 0x9830, 2, 8 }, { 0x6920, 3, 10 },
        { 0x7300, 3, 10 }, { 0x9870, 3, 10 }, { 0x67DF, 4, 11 },
        { 0x67EF, 4, 11 }, { 0x6985, 4, 11 }, { 0x687F, 4, 12 },
        { 0x66AF, 4, 12 }, { 0x15DD, 4, 12 }
    };
    bool all = true;
    for (size_t i = 0; i < ARRAY_LEN(ids); i++) {
        pci_dev_t p = dev(0x1002, ids[i].id, 0x03);
        if (!amdgpu_match(&p)) all = false;
        reset(); bootinfo.cmdline = "amdgpu=probe";
        if (!amdgpu_probe(&p) || amdgpu_generation() != ids[i].gen || amdgpu_dce_version() != ids[i].dce) all = false;
    }
    check("known GCN family IDs match and map generation/DCE", all);

    pci_dev_t p = dev(0x1002, 0x1234, 0x03);
    check("unknown AMD display ID is rejected", !amdgpu_match(&p));
    reset(); bootinfo.cmdline = "amdgpu=probe";
    check("unknown AMD probe fails without touching BAR", !amdgpu_probe(&p) && enable_calls == 0 && map_calls == 0);
    p = dev(0x10DE, 0x67DF, 0x03);
    check("non-AMD vendor is rejected", !amdgpu_match(&p));
    reset(); bootinfo.cmdline = "amdgpu=probe";
    check("non-AMD probe is rejected", !amdgpu_probe(&p) && map_calls == 0);
    p = dev(0x1002, 0x67DF, 0x02);
    check("non-display AMD function is rejected", !amdgpu_match(&p));
    check("NULL device is rejected", !amdgpu_match(NULL));
}

static void probe_tests(void) {
    pci_dev_t p = dev(0x1002, 0x67DF, 0x03);

    reset();
    check("default boot does not probe or claim", !amdgpu_probe(&p) && enable_calls == 0 &&
          map_calls == 0 && !amdgpu_available() && strstr(amdgpu_status(), "not requested"));
    reset(); bootinfo.cmdline = "quiet splash";
    check("unrelated cmdline does not probe", !amdgpu_probe(&p) && map_calls == 0);
    reset(); bootinfo.cmdline = "amdgpu=off";
    check("amdgpu=off declines the probe", !amdgpu_probe(&p) && map_calls == 0 && enable_calls == 0 &&
          strstr(amdgpu_status(), "off"));
    check("cmdline request helper follows opt-in tokens",
          !amdgpu_cmdline_requested());
    bootinfo.cmdline = "amdgpu"; check("bare amdgpu token requests probe", amdgpu_cmdline_requested());
    bootinfo.cmdline = "amdgpu=validate"; check("amdgpu=validate requests probe", amdgpu_cmdline_requested());
    bootinfo.cmdline = "amdgpu=off"; check("amdgpu=off is not a request", !amdgpu_cmdline_requested());

    reset(); bootinfo.cmdline = "amdgpu=probe";
    check("read-only probe succeeds on a live BAR5", amdgpu_probe(&p) && amdgpu_available());
    check("probe enables memory decode and maps 256 KiB BAR5",
          enable_calls == 1 && enable_mem == 1 && enable_io == 0 && map_calls == 1 &&
          mapped_phys == bar_base && mapped_size == AMDGPU_MMIO_BYTES &&
          amdgpu_bar_physical() == bar_base && amdgpu_bar_mapped() == (uintptr_t)mmio);
    check("probe performs no MMIO writes", memcmp(mmio, mmio_snapshot, sizeof mmio) == 0);
    check("probe reports name, GCN4 and DCE11", amdgpu_generation() == 4 && amdgpu_dce_version() == 11 &&
          strstr(amdgpu_name(), "Polaris") && amdgpu_pci() != NULL);
    check("probe status explicitly says read-only probe",
          strstr(amdgpu_status(), "read-only") && strstr(amdgpu_status(), "probe") &&
          strstr(amdgpu_status(), "no driver or modeset claimed"));
    check("probe logs read-only stage", log_calls >= 1 && strstr(logs[0], "read-only probe") &&
          strstr(logs[0], "1002:67df"));

    char diag[768];
    amdgpu_diagnostics(diag, sizeof diag);
    check("diagnostics say read-only/probe and never claim physical validation",
          strstr(diag, "read-only probe") && strstr(diag, "generation=GCN4") &&
          strstr(diag, "DCE=11") && strstr(diag, "physical validation not performed") &&
          strstr(diag, "DCE stage:") && dce_diag_calls == 1);
    check("stage summary is probe-only", strstr(amdgpu_stage_summary(), "read-only MMIO probe") != NULL);

    reset(); bootinfo.cmdline = "amdgpu";
    check("bare amdgpu token probes", amdgpu_probe(&p) && amdgpu_available());
    reset(); bootinfo.cmdline = "amdgpu=probe";
    bar_base = 0x200000000ull;
    check("64-bit BAR5 above 4 GiB is mapped", amdgpu_probe(&p) && mapped_phys == bar_base &&
          mapped_size == AMDGPU_MMIO_BYTES);
}

static void failure_tests(void) {
    pci_dev_t p = dev(0x1002, 0x67DF, 0x03);
    char diag[512];

    reset(); bootinfo.cmdline = "amdgpu=probe"; bar_io = true;
    check("I/O BAR5 is rejected before enable/map", !amdgpu_probe(&p) && enable_calls == 0 && map_calls == 0);
    reset(); bootinfo.cmdline = "amdgpu=probe"; bar_base = 0;
    check("zero BAR5 is rejected", !amdgpu_probe(&p) && enable_calls == 0 && map_calls == 0);
    reset(); bootinfo.cmdline = "amdgpu=probe"; map_result = false;
    check("unmappable BAR5 fails cleanly", !amdgpu_probe(&p) && map_calls == 1 &&
          strstr(amdgpu_status(), "cannot map"));
    reset(); bootinfo.cmdline = "amdgpu=probe"; dead_mmio = true;
    check("dead all-ones MMIO is rejected", !amdgpu_probe(&p) && !amdgpu_available() &&
          strstr(amdgpu_status(), "did not respond"));
    amdgpu_diagnostics(diag, sizeof diag);
    check("failed probe diagnostics remain read-only",
          strstr(diag, "read-only") && strstr(diag, "physical validation not performed") &&
          !strstr(diag, "physical validation performed"));
}

static void stage_tests(void) {
    pci_dev_t p = dev(0x1002, 0x67DF, 0x03);

    reset(); bootinfo.cmdline = "amdgpu=validate";
    check("amdgpu=validate calls the DCE validate stub", amdgpu_probe(&p) && validate_calls == 1 &&
          apply_calls == 0 && !amdgpu_dce_active() && log_calls >= 2 &&
          strstr(logs[log_calls - 1], "validate"));
    check("validate stage summary is read-only", strstr(amdgpu_stage_summary(), "validation report") &&
          strstr(amdgpu_status(), "physical validation not performed"));

    reset(); bootinfo.cmdline = "amdgpu=modeset";
    check("amdgpu=modeset calls the DCE apply stub", amdgpu_probe(&p) && apply_calls == 1 &&
          validate_calls == 0 && amdgpu_dce_active() && log_calls >= 2 &&
          strstr(logs[log_calls - 1], "modeset"));

    reset(); bootinfo.cmdline = "amdgpu=validate,modeset";
    check("comma-combined validate+modeset runs both stubs", amdgpu_probe(&p) &&
          validate_calls == 1 && apply_calls == 1 && amdgpu_dce_active());
    reset(); bootinfo.cmdline = "amdgpu=probe,validate";
    check("comma-combined probe+validate runs validation only", amdgpu_probe(&p) &&
          validate_calls == 1 && apply_calls == 0);

    reset(); bootinfo.cmdline = "amdgpu=mem";
    check("amdgpu=mem runs only VRAM stage", amdgpu_probe(&p) &&
          mem_calls == 1 && gart_calls == 0 && cmd_calls == 0 &&
          validate_calls == 0 && strstr(amdgpu_stage_summary(), "VRAM"));
    reset(); bootinfo.cmdline = "amdgpu=gtt";
    check("amdgpu=gtt implies VRAM and runs GART", amdgpu_probe(&p) &&
          mem_calls == 1 && gart_calls == 1 && cmd_calls == 0);
    reset(); bootinfo.cmdline = "amdgpu=cmd";
    check("amdgpu=cmd implies VRAM and runs PM4 ring", amdgpu_probe(&p) &&
          mem_calls == 1 && gart_calls == 0 && cmd_calls == 1);
    reset(); bootinfo.cmdline = "amdgpu=all";
    check("amdgpu=all runs VRAM+GART+CMD+validate (not modeset)", amdgpu_probe(&p) &&
          mem_calls == 1 && gart_calls == 1 && cmd_calls == 1 &&
          validate_calls == 1 && apply_calls == 0);
    check("amdgpu=all does not enable the 3D stage", !amdgpu_3d_stage_requested());
    bootinfo.cmdline = "amdgpu=3d";
    check("amdgpu=3d requests the opt-in 3D stage", amdgpu_cmdline_requested() &&
          amdgpu_3d_stage_requested());
    reset(); bootinfo.cmdline = "amdgpu=3d";
    check("amdgpu=3d implies VRAM and PM4 ring, skips GART/validate/modeset",
          amdgpu_probe(&p) && mem_calls == 1 && gart_calls == 0 && cmd_calls == 1 &&
          validate_calls == 0 && apply_calls == 0 &&
          strstr(amdgpu_stage_summary(), "3D stage requested") != NULL &&
          amdgpu_3d_stage_requested() &&
          log_calls > 0 && strstr(logs[log_calls - 1], "3D stage requested") != NULL);
    bootinfo.cmdline = "amdgpu=3d,off";
    check("amdgpu=3d,off clears the 3D request", !amdgpu_3d_stage_requested() &&
          !amdgpu_cmdline_requested());
    bootinfo.cmdline = "amdgpu=off,3d";
    check("amdgpu=off,3d re-enables the 3D request", amdgpu_3d_stage_requested());
    reset(); bootinfo.cmdline = "amdgpu=mem,cmd"; mem_result = false;
    check("failed VRAM stage skips GART/command and reports fallback", amdgpu_probe(&p) &&
          mem_calls == 1 && gart_calls == 0 && cmd_calls == 0 &&
          strstr(amdgpu_stage_summary(), "unavailable") &&
          strstr(amdgpu_status(), "CPU fallback"));
    char dg[1536];
    amdgpu_diagnostics(dg, sizeof dg);
    check("diagnostics include VRAM/GART/CMD stage stubs",
          mem_diag_calls == 1 && gart_diag_calls == 1 && cmd_diag_calls == 1 &&
          strstr(dg, "VRAM stage:") && strstr(dg, "GART stage:") &&
          strstr(dg, "CMD stage:"));
}

int main(void) {
    match_tests();
    probe_tests();
    failure_tests();
    stage_tests();
    printf("amdgputest: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
