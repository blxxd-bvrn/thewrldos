/* Host tests for the AMD GCN DCE display/modeset stage. MMIO and the core
 * amdgpu_* probe hooks are mocked; DCE 11 offsets are mirrored here from the
 * register abstraction in src/kernel/amdgpu_dce.c. */
#include "kernel.h"
#include "amdgpu_internal.h"

int printf(const char *, ...);
int puts(const char *);

#define MMIO_WORDS 0x10000u
static uint32_t regs[MMIO_WORDS];
static bool dead_mmio, sticky_update, g_avail;
static int g_ver = 11;
static int writes_total, gfx_refresh_calls, checks, failures;
static char logs[32][256];
static int log_count;

fb_info_t fb_info;

/* DCE 11 offsets (mirror the table in amdgpu_dce.c). */
#define CRTC_BASE   0x5E00u
#define CRTC_STRIDE 0x400u
#define GRPH_BASE   0x7E00u
#define GRPH_STRIDE 0x400u
#define GUARD_BASE  0x0440u
#define R_CRTC_H_TOTAL (CRTC_BASE + 0x00u)
#define R_CRTC_H_BLANK (CRTC_BASE + 0x04u)
#define R_CRTC_H_SYNC  (CRTC_BASE + 0x08u)
#define R_CRTC_V_TOTAL (CRTC_BASE + 0x0Cu)
#define R_CRTC_V_BLANK (CRTC_BASE + 0x10u)
#define R_CRTC_V_SYNC  (CRTC_BASE + 0x14u)
#define R_CRTC_CONTROL (CRTC_BASE + 0x20u)
#define R_CRTC_STATUS  (CRTC_BASE + 0x24u)
#define R_CRTC_BLANK   (CRTC_BASE + 0x28u)
#define R_CRTC_SYNC_POL (CRTC_BASE + 0x2Cu)
#define R_GRPH_CONTROL (GRPH_BASE + 0x00u)
#define R_GRPH_PITCH   (GRPH_BASE + 0x04u)
#define R_GRPH_SURF_LO (GRPH_BASE + 0x08u)
#define R_GRPH_SURF_HI (GRPH_BASE + 0x0Cu)
#define R_GRPH_OFFSET  (GRPH_BASE + 0x10u)
#define R_GRPH_X_START (GRPH_BASE + 0x14u)
#define R_GRPH_Y_START (GRPH_BASE + 0x18u)
#define R_GRPH_X_END   (GRPH_BASE + 0x1Cu)
#define R_GRPH_Y_END   (GRPH_BASE + 0x20u)
#define R_GRPH_UPDATE  (GRPH_BASE + 0x24u)
#define R_GUARD_CLK    (GUARD_BASE + 0x00u)
#define R_GUARD_PIPE   (GUARD_BASE + 0x04u)

#define CRTC_MASTER_EN  (1u << 0)
#define CRTC_ACTIVE     (1u << 0)
#define GRPH_ENABLE     (1u << 0)
#define GRPH_FMT_MASK   (3u << 1)
#define GRPH_UPDATE_PENDING (1u << 0)
#define GRPH_UPDATE_CLEAR   (1u << 1)

static void check(const char *name, bool good) {
    checks++;
    if (!good) { printf("FAIL %s\n", name); failures++; }
}
static uint32_t crtc_status_off(uint32_t ctl_off) {
    return CRTC_BASE + ((ctl_off - CRTC_BASE) / CRTC_STRIDE) * CRTC_STRIDE + 0x24u;
}
static bool log_contains(const char *s) {
    for (int i = 0; i < log_count && i < (int)ARRAY_LEN(logs); i++)
        if (strstr(logs[i], s)) return true;
    return false;
}
bool amdgpu_available(void) { return g_avail; }
int amdgpu_dce_version(void) { return g_ver; }
const pci_dev_t *amdgpu_pci(void) { return NULL; }
uint32_t timer_ticks(void) {
    static uint32_t now;
    return now++;
}
void klog(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    if (log_count < (int)ARRAY_LEN(logs)) vsnprintf(logs[log_count], sizeof logs[log_count], fmt, ap);
    va_end(ap);
    log_count++;
}
void gfx_refresh_framebuffer(void) { gfx_refresh_calls++; }

uint32_t amdgpu_mmio_read(uint32_t off) {
    if (dead_mmio) return 0xFFFFFFFFu;
    if ((off & 3u) || off >= AMDGPU_MMIO_BYTES) return 0xFFFFFFFFu;
    return regs[off / 4u];
}
void amdgpu_mmio_write(uint32_t off, uint32_t value) {
    writes_total++;
    if (dead_mmio || (off & 3u) || off >= AMDGPU_MMIO_BYTES) return;
    if (off == R_GRPH_UPDATE) {
        if (value & GRPH_UPDATE_CLEAR)
            regs[off / 4u] = sticky_update ? GRPH_UPDATE_PENDING : 0;
        else
            regs[off / 4u] = value;
        return;
    }
    regs[off / 4u] = value;
    if (off == R_CRTC_CONTROL) {
        uint32_t st = crtc_status_off(off);
        regs[st / 4u] = (value & CRTC_MASTER_EN) ? CRTC_ACTIVE : 0;
    }
}

static void reset_all(void) {
    memset(regs, 0, sizeof regs);
    dead_mmio = false; sticky_update = false;
    g_avail = true; g_ver = 11;
    writes_total = 0; gfx_refresh_calls = 0;
    log_count = 0;
    memset(logs, 0, sizeof logs);
    memset(&fb_info, 0, sizeof fb_info);
}
static void setup_active_1080p(void) {
    const uint32_t w = 1920, h = 1080, pitch = w * 4u;
    regs[R_CRTC_H_TOTAL / 4u] = 2200u - 1u;
    regs[R_CRTC_H_BLANK / 4u] = (w - 1u) | ((2200u - 1u) << 16);
    regs[R_CRTC_H_SYNC / 4u] = (2008u - 1u) | ((2052u - 1u) << 16);
    regs[R_CRTC_V_TOTAL / 4u] = 1125u - 1u;
    regs[R_CRTC_V_BLANK / 4u] = (h - 1u) | ((1125u - 1u) << 16);
    regs[R_CRTC_V_SYNC / 4u] = (1084u - 1u) | ((1089u - 1u) << 16);
    regs[R_CRTC_SYNC_POL / 4u] = 3u;
    regs[R_CRTC_CONTROL / 4u] = CRTC_MASTER_EN;
    regs[R_CRTC_STATUS / 4u] = CRTC_ACTIVE;
    regs[R_CRTC_BLANK / 4u] = 0;
    regs[R_GUARD_CLK / 4u] = 1u;
    regs[R_GUARD_PIPE / 4u] = 1u;
    regs[R_GRPH_CONTROL / 4u] = GRPH_ENABLE;      /* XRGB8888 */
    regs[R_GRPH_PITCH / 4u] = pitch;
    regs[R_GRPH_SURF_LO / 4u] = 0x00400000u;
    regs[R_GRPH_SURF_HI / 4u] = 0;
    regs[R_GRPH_OFFSET / 4u] = 0;
    regs[R_GRPH_X_START / 4u] = 0;
    regs[R_GRPH_Y_START / 4u] = 0;
    regs[R_GRPH_X_END / 4u] = w - 1u;
    regs[R_GRPH_Y_END / 4u] = h - 1u;
    regs[R_GRPH_UPDATE / 4u] = 0;
    fb_info.width = w; fb_info.height = h; fb_info.pitch = pitch; fb_info.bpp = 32;
    fb_info.red_pos = 16; fb_info.red_bits = 8;
    fb_info.green_pos = 8; fb_info.green_bits = 8;
    fb_info.blue_pos = 0; fb_info.blue_bits = 8;
    fb_info.physical = 0x00400000ull;
    fb_info.addr = 0x10000000u;
}

static void test_validate_read_only(void) {
    reset_all(); setup_active_1080p();
    char d[512];
    bool ok = amdgpu_dce_validate();
    check("validate succeeds on active DCE11 topology", ok);
    check("validate performs zero MMIO writes", writes_total == 0);
    check("validate status is read-only warning",
          strstr(amdgpu_dce_status(), "read-only, physical validation not performed") != NULL);
    check("validate logs use amdgpu: validate: prefix", log_contains("amdgpu: validate:"));
    check("validate logs final read-only status",
          log_contains("read-only, physical validation not performed"));
    check("validate does not mark driver active", !amdgpu_dce_active());
    amdgpu_dce_diagnostics(d, sizeof d);
    check("diagnostics report DCE11 and snapshot",
          strstr(d, "version=11") && strstr(d, "crtc=0") && strstr(d, "plane=0") &&
          strstr(d, "active=0"));
}

static void test_rejections(void) {
    reset_all(); setup_active_1080p(); dead_mmio = true;
    check("dead MMIO validate rejected", !amdgpu_dce_validate());
    check("dead MMIO rejection performs no writes", writes_total == 0);
    check("dead MMIO status still read-only",
          strstr(amdgpu_dce_status(), "rejected") &&
          strstr(amdgpu_dce_status(), "read-only, physical validation not performed"));

    reset_all(); setup_active_1080p(); g_ver = 12;
    check("DCE12 unsupported rejected", !amdgpu_dce_validate());
    check("DCE12 status names unsupported version",
          strstr(amdgpu_dce_status(), "unsupported DCE version 12") != NULL);
    check("DCE12 rejection performs no writes", writes_total == 0);

    reset_all(); setup_active_1080p(); g_ver = 0;
    check("unknown DCE version rejected", !amdgpu_dce_validate());

    reset_all(); setup_active_1080p(); g_avail = false;
    check("unavailable GPU rejected", !amdgpu_dce_validate());

    reset_all(); setup_active_1080p();
    regs[R_CRTC_CONTROL / 4u] = 0;
    check("no active CRTC rejected", !amdgpu_dce_validate());
    check("no active CRTC rejection performs no writes", writes_total == 0);

    reset_all(); setup_active_1080p();
    regs[GRPH_BASE / 4u] = 0;   /* primary plane disabled */
    check("disabled primary plane rejected", !amdgpu_dce_validate());

    reset_all(); setup_active_1080p();
    uint32_t c1 = CRTC_BASE + CRTC_STRIDE;
    regs[(c1 + 0x20u) / 4u] = CRTC_MASTER_EN;
    regs[(c1 + 0x24u) / 4u] = CRTC_ACTIVE;
    check("multiple active CRTCs rejected", !amdgpu_dce_validate());
}

static void test_apply_size_mismatch(void) {
    reset_all(); setup_active_1080p();
    fb_info.width = 1280;
    check("validate still succeeds before mismatch apply", amdgpu_dce_validate());
    writes_total = 0;
    check("apply rejects fb_info size mismatch", !amdgpu_dce_apply());
    check("size mismatch performs no MMIO writes", writes_total == 0);
    check("size mismatch status explains failure",
          strstr(amdgpu_dce_status(), "does not match mode") &&
          strstr(amdgpu_dce_status(), "snapshot restored"));
    check("size mismatch leaves driver inactive", !amdgpu_dce_active());
}

static uint32_t saved_regs[MMIO_WORDS];

static void test_apply_timeout_rollback(void) {
    reset_all(); setup_active_1080p();
    check("validate before timeout apply", amdgpu_dce_validate());
    memcpy(saved_regs, regs, sizeof regs);
    sticky_update = true;
    check("apply fails when plane update bit stays set", !amdgpu_dce_apply());
    check("timeout restores every touched register",
          memcmp(regs, saved_regs, sizeof regs) == 0);
    check("timeout status details plane latch failure",
          strstr(amdgpu_dce_status(), "did not latch surface") &&
          strstr(amdgpu_dce_status(), "snapshot restored"));
    check("timeout leaves driver inactive and does not refresh gfx",
          !amdgpu_dce_active() && gfx_refresh_calls == 0);
    check("timeout performs MMIO writes before restore", writes_total > 0);
}

static void test_apply_success_and_status(void) {
    reset_all(); setup_active_1080p();
    check("validate before successful apply", amdgpu_dce_validate());
    writes_total = 0;
    bool ok = amdgpu_dce_apply();
    check("apply succeeds on matching fb_info and active topology", ok);
    check("apply performs MMIO writes", writes_total > 0);
    check("apply programs timing registers",
          regs[R_CRTC_H_TOTAL / 4u] == 2200u - 1u &&
          regs[R_CRTC_H_BLANK / 4u] == ((1920u - 1u) | ((2200u - 1u) << 16)) &&
          regs[R_CRTC_H_SYNC / 4u] == ((2008u - 1u) | ((2052u - 1u) << 16)) &&
          regs[R_CRTC_V_TOTAL / 4u] == 1125u - 1u &&
          regs[R_CRTC_V_BLANK / 4u] == ((1080u - 1u) | ((1125u - 1u) << 16)) &&
          regs[R_CRTC_V_SYNC / 4u] == ((1084u - 1u) | ((1089u - 1u) << 16)) &&
          regs[R_CRTC_SYNC_POL / 4u] == 3u);
    check("apply programs plane registers reusing surface base",
          (regs[R_GRPH_CONTROL / 4u] & GRPH_ENABLE) &&
          (regs[R_GRPH_CONTROL / 4u] & GRPH_FMT_MASK) == 0 &&
          regs[R_GRPH_PITCH / 4u] == 1920u * 4u &&
          regs[R_GRPH_SURF_LO / 4u] == 0x00400000u &&
          regs[R_GRPH_OFFSET / 4u] == 0 &&
          regs[R_GRPH_X_END / 4u] == 1919u &&
          regs[R_GRPH_Y_END / 4u] == 1079u);
    check("apply enables CRTC and plane",
          (regs[R_CRTC_CONTROL / 4u] & CRTC_MASTER_EN) &&
          (regs[R_CRTC_STATUS / 4u] & CRTC_ACTIVE) &&
          (regs[R_CRTC_BLANK / 4u] & 1u) == 0);
    check("apply marks active and refreshes framebuffer",
          amdgpu_dce_active() && gfx_refresh_calls == 1);
    check("apply status logs mode/clocks/active",
          strstr(amdgpu_dce_status(), "active") &&
          strstr(amdgpu_dce_status(), "1920x1080@60") &&
          strstr(amdgpu_dce_status(), "pclk 148500 kHz") &&
          strstr(amdgpu_dce_status(), "CRTC_STATUS="));
    check("apply logs success", log_contains("amdgpu: apply:"));
    check("framebuffer info remains unchanged",
          fb_info.width == 1920 && fb_info.height == 1080 && fb_info.pitch == 7680);
    char d[512];
    amdgpu_dce_diagnostics(d, sizeof d);
    check("diagnostics report active modeset", strstr(d, "active=1") &&
          strstr(d, "version=11") && strstr(d, "pitch=7680"));
}

int main(void) {
    test_validate_read_only();
    test_rejections();
    test_apply_size_mismatch();
    test_apply_timeout_rollback();
    test_apply_success_and_status();
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
