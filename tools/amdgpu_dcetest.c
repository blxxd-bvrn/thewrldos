/* Host tests for the AMD GCN DCE display/modeset stage (real DCE6/8/10/11
 * register layout as used by GCN1..GCN4). MMIO and the core amdgpu_* probe
 * hooks are mocked; no hardware access is performed. */
#include "kernel.h"
#include "amdgpu_internal.h"

int printf(const char *, ...);
int puts(const char *);

#define MMIO_WORDS 0x10000u
static uint32_t regs[MMIO_WORDS];
static bool dead_mmio, sticky_update, sticky_pending, g_avail;
static int g_ver = 11;
static int writes_total, gfx_refresh_calls, checks, failures;
static char logs[32][256];
static int log_count;

fb_info_t fb_info;

/* Real DCE register bases relative to CRTC0/DCP0. */
#define R_CRTC_H_TOTAL              0x1b80u
#define R_CRTC_H_BLANK_START_END    0x1b81u
#define R_CRTC_H_SYNC_A             0x1b82u
#define R_CRTC_H_SYNC_A_CNTL        0x1b83u
#define R_CRTC_V_TOTAL              0x1b87u
#define R_CRTC_V_TOTAL_MIN          0x1b88u
#define R_CRTC_V_TOTAL_MAX          0x1b89u
#define R_CRTC_V_BLANK_START_END    0x1b8du
#define R_CRTC_V_SYNC_A             0x1b8eu
#define R_CRTC_V_SYNC_A_CNTL        0x1b8fu
#define R_CRTC_CONTROL              0x1b9cu
#define R_CRTC_BLANK_CONTROL        0x1b9du
#define R_CRTC_STATUS               0x1ba3u
#define R_CRTC_STATUS_HV_COUNT      0x1ba8u
#define R_CRTC_UPDATE_LOCK          0x1bb5u
#define R_MASTER_UPDATE_MODE        0x1bbeu
#define R_VIEWPORT_START            0x1b5cu
#define R_VIEWPORT_SIZE             0x1b5du
#define R_GRPH_ENABLE               0x1a00u
#define R_GRPH_CONTROL              0x1a01u
#define R_GRPH_LUT_10BIT_BYPASS     0x1a02u
#define R_GRPH_SWAP_CNTL            0x1a03u
#define R_GRPH_PRIMARY_SURF         0x1a04u
#define R_GRPH_PRIMARY_SURF_HI      0x1a07u
#define R_GRPH_SECONDARY_SURF       0x1a05u
#define R_GRPH_SECONDARY_SURF_HI    0x1a08u
#define R_GRPH_PITCH                0x1a06u
#define R_GRPH_OFFSET_X             0x1a09u
#define R_GRPH_OFFSET_Y             0x1a0au
#define R_GRPH_X_START              0x1a0bu
#define R_GRPH_Y_START              0x1a0cu
#define R_GRPH_X_END                0x1a0du
#define R_GRPH_Y_END                0x1a0eu
#define R_GRPH_UPDATE               0x1a11u
#define R_GRPH_FLIP_CONTROL         0x1a12u
#define R_DESKTOP_HEIGHT_6          0x1ac1u
#define R_DESKTOP_HEIGHT            0x1ac3u

#define CRTC_MASTER_EN     (1u << 0)
#define CRTC_BLANK_DATA_EN (1u << 8)
#define GRPH_ENABLE        (1u << 0)
#define GRPH_UPDATE_PENDING (1u << 2)

static void check(const char *name, bool good) {
    checks++;
    if (!good) { printf("FAIL %s\n", name); failures++; }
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
    if (sticky_update && sticky_pending && off == R_GRPH_UPDATE * 4u)
        return GRPH_UPDATE_PENDING;
    return regs[off / 4u];
}
void amdgpu_mmio_write(uint32_t off, uint32_t value) {
    writes_total++;
    if (dead_mmio || (off & 3u) || off >= AMDGPU_MMIO_BYTES) return;
    regs[off / 4u] = value;
    if (off == R_GRPH_ENABLE * 4u && (value & GRPH_ENABLE))
        sticky_pending = true;
}

static uint32_t pipe_offset_6_8(int i) {
    static const uint32_t off[6] = { 0x0000u, 0x0300u, 0x2600u, 0x2900u, 0x2c00u, 0x2f00u };
    return off[i & 5];
}
static uint32_t pipe_offset_10_11(int i) {
    static const uint32_t off[6] = { 0x0000u, 0x0200u, 0x0400u, 0x2600u, 0x2800u, 0x2a00u };
    return off[i & 5];
}
static uint32_t pipe_off(int ver, int i) {
    return (ver == 6 || ver == 8) ? pipe_offset_6_8(i) : pipe_offset_10_11(i);
}
static uint32_t desktop_base(int ver) { return ver == 6 ? R_DESKTOP_HEIGHT_6 : R_DESKTOP_HEIGHT; }

static void put(uint32_t off, uint32_t v) { regs[off] = v; }
static uint32_t get(uint32_t off) { return regs[off]; }

static void reset_all(void) {
    memset(regs, 0, sizeof regs);
    dead_mmio = false; sticky_update = false; sticky_pending = false;
    g_avail = true; g_ver = 11;
    writes_total = 0; gfx_refresh_calls = 0;
    log_count = 0;
    memset(logs, 0, sizeof logs);
    memset(&fb_info, 0, sizeof fb_info);
}
static void setup_active_1080p_ver(int ver, bool xbgr) {
    const uint32_t w = 1920, h = 1080, pitch = w * 4u;
    uint32_t cr = pipe_off(ver, 0);
    uint32_t dc = pipe_off(ver, 0);
    put(cr + R_CRTC_H_TOTAL, 2200u - 1u);
    put(cr + R_CRTC_H_BLANK_START_END, 2112u | ((2200u - 2008u) << 16));
    put(cr + R_CRTC_H_SYNC_A, (44u << 16));
    put(cr + R_CRTC_H_SYNC_A_CNTL, 0);
    put(cr + R_CRTC_V_TOTAL, 1125u - 1u);
    put(cr + R_CRTC_V_BLANK_START_END, 1121u | ((1125u - 1084u) << 16));
    put(cr + R_CRTC_V_SYNC_A, (5u << 16));
    put(cr + R_CRTC_V_SYNC_A_CNTL, 0);
    put(cr + R_CRTC_CONTROL, CRTC_MASTER_EN);
    put(cr + R_CRTC_STATUS, 0);
    put(cr + R_CRTC_STATUS_HV_COUNT, 0x1234u);
    put(cr + R_CRTC_BLANK_CONTROL, 0);
    put(cr + R_CRTC_UPDATE_LOCK, 0);
    put(cr + R_MASTER_UPDATE_MODE, 0);
    put(cr + R_VIEWPORT_START, 0);
    put(cr + R_VIEWPORT_SIZE, (w << 16) | h);

    put(dc + R_GRPH_ENABLE, GRPH_ENABLE);
    put(dc + R_GRPH_CONTROL, 2u);             /* 32bpp, ARGB8888 */
    put(dc + R_GRPH_SWAP_CNTL, xbgr ? 0x220u : 0u);
    put(dc + R_GRPH_PITCH, w);                /* pixels */
    put(dc + R_GRPH_PRIMARY_SURF, 0x00400000u);
    put(dc + R_GRPH_PRIMARY_SURF_HI, 0);
    put(dc + R_GRPH_SECONDARY_SURF, 0x00400000u);
    put(dc + R_GRPH_SECONDARY_SURF_HI, 0);
    put(dc + R_GRPH_OFFSET_X, 0);
    put(dc + R_GRPH_OFFSET_Y, 0);
    put(dc + R_GRPH_X_START, 0);
    put(dc + R_GRPH_Y_START, 0);
    put(dc + R_GRPH_X_END, w);
    put(dc + R_GRPH_Y_END, h);
    put(dc + R_GRPH_UPDATE, 0);
    put(desktop_base(ver) + dc, h);
    fb_info.width = w; fb_info.height = h; fb_info.pitch = pitch; fb_info.bpp = 32;
    fb_info.red_pos = xbgr ? 0 : 16; fb_info.red_bits = 8;
    fb_info.green_pos = 8; fb_info.green_bits = 8;
    fb_info.blue_pos = xbgr ? 16 : 0; fb_info.blue_bits = 8;
    fb_info.physical = 0x00400000ull;
    fb_info.addr = 0x10000000u;
}
static void setup_active_1080p(void) { reset_all(); setup_active_1080p_ver(11, false); }

static void test_validate_read_only(void) {
    setup_active_1080p();
    char d[512];
    bool ok = amdgpu_dce_validate();
    check("validate succeeds on active DCE11 real-register topology", ok);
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
          strstr(d, "active=0") && strstr(d, "pitch=7680"));
}

static void test_generations(void) {
    static const int vers[] = { 6, 8, 10, 11 };
    for (size_t k = 0; k < ARRAY_LEN(vers); k++) {
        int ver = vers[k];
        reset_all(); g_ver = ver;
        setup_active_1080p_ver(ver, false);
        bool vok = amdgpu_dce_validate();
        uint32_t cr = pipe_off(ver, 0), dc = pipe_off(ver, 0);
        check("real DCE generation validates 1080p", vok);
        writes_total = 0;
        bool aok = amdgpu_dce_apply();
        check("real DCE generation applies same mode", aok && writes_total > 0);
        check("real DCE generation programs totals/blanking/sync fields",
              get(cr + R_CRTC_H_TOTAL) == 2199u &&
              get(cr + R_CRTC_H_BLANK_START_END) == (2112u | (192u << 16)) &&
              get(cr + R_CRTC_H_SYNC_A) == (44u << 16) &&
              get(cr + R_CRTC_V_TOTAL) == 1124u &&
              get(cr + R_CRTC_V_BLANK_START_END) == (1121u | (41u << 16)) &&
              get(cr + R_CRTC_V_SYNC_A) == (5u << 16) &&
              get(cr + R_CRTC_V_TOTAL_MIN) == 1124u &&
              get(cr + R_CRTC_V_TOTAL_MAX) == 1124u &&
              get(cr + R_CRTC_H_SYNC_A_CNTL) == 0 &&
              get(cr + R_CRTC_V_SYNC_A_CNTL) == 0 &&
              get(cr + R_CRTC_UPDATE_LOCK) == 0);
        check("real DCE generation programs pixel pitch/dims/format",
              get(dc + R_GRPH_ENABLE) == 1u &&
              get(dc + R_GRPH_CONTROL) == 2u &&
              get(dc + R_GRPH_SWAP_CNTL) == 0u &&
              get(dc + R_GRPH_PITCH) == 1920u &&
              get(dc + R_GRPH_X_END) == 1920u &&
              get(dc + R_GRPH_Y_END) == 1080u &&
              get(dc + R_GRPH_PRIMARY_SURF) == 0x00400000u &&
              get(dc + R_GRPH_PRIMARY_SURF_HI) == 0u &&
              get(desktop_base(ver) + dc) == 1080u);
        check("real DCE generation enables CRTC/plane without blanking",
              (get(cr + R_CRTC_CONTROL) & CRTC_MASTER_EN) &&
              (get(cr + R_CRTC_BLANK_CONTROL) & CRTC_BLANK_DATA_EN) == 0 &&
              amdgpu_dce_active() && gfx_refresh_calls == 1);
        char dx[512];
        amdgpu_dce_diagnostics(dx, sizeof dx);
        check("real DCE generation diagnostics report active/pitch px",
              strstr(dx, "active=1") && strstr(dx, "pitch=7680"));
    }
    /* XBGR uses the swap crossbar rather than a format bit. */
    reset_all(); g_ver = 11;
    setup_active_1080p_ver(11, true);
    check("XBGR firmware plane validates", amdgpu_dce_validate());
    check("XBGR same-mode apply succeeds", amdgpu_dce_apply());
    check("XBGR programs red/blue crossbar swap",
          get(R_GRPH_SWAP_CNTL) == 0x220u && get(R_GRPH_CONTROL) == 2u);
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
    regs[R_CRTC_CONTROL] = 0;
    check("no active CRTC rejected", !amdgpu_dce_validate());
    check("no active CRTC rejection performs no writes", writes_total == 0);

    reset_all(); setup_active_1080p();
    regs[R_GRPH_ENABLE] = 0;
    check("disabled primary plane rejected", !amdgpu_dce_validate());

    reset_all(); setup_active_1080p();
    uint32_t c1 = pipe_offset_10_11(1);
    put(c1 + R_CRTC_CONTROL, CRTC_MASTER_EN);
    put(c1 + R_CRTC_STATUS, 0);
    put(c1 + R_CRTC_STATUS_HV_COUNT, 0);
    check("multiple active CRTCs rejected", !amdgpu_dce_validate());

    reset_all(); setup_active_1080p();
    regs[R_GRPH_CONTROL] = 0x100u;  /* wrong format index */
    check("unsupported plane format rejected", !amdgpu_dce_validate());

    reset_all(); setup_active_1080p();
    regs[R_GRPH_CONTROL] = 1u;      /* 16bpp */
    check("unsupported plane depth rejected", !amdgpu_dce_validate());

    reset_all(); setup_active_1080p();
    regs[R_GRPH_SWAP_CNTL] = 0x30u; /* unsupported crossbar */
    check("unsupported plane swap rejected", !amdgpu_dce_validate());

    reset_all(); setup_active_1080p();
    regs[R_GRPH_PITCH] = 1000u;
    check("plane pitch smaller than mode rejected", !amdgpu_dce_validate());

    reset_all(); setup_active_1080p();
    regs[R_GRPH_OFFSET_X] = 8u;
    check("plane panning offset rejected", !amdgpu_dce_validate());

    reset_all(); setup_active_1080p();
    regs[R_GRPH_X_END] = 1900u;
    check("plane viewport mismatch rejected", !amdgpu_dce_validate());

    /* Active plane on CRTC1 with CRTC0 active is rejected. */
    reset_all(); setup_active_1080p();
    uint32_t dc1 = pipe_offset_10_11(1);
    regs[R_GRPH_ENABLE] = 0;
    put(dc1 + R_GRPH_ENABLE, GRPH_ENABLE);
    check("plane/CRTC index mismatch rejected", !amdgpu_dce_validate());
}

static void test_apply_size_mismatch(void) {
    setup_active_1080p();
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
    setup_active_1080p();
    check("validate before timeout apply", amdgpu_dce_validate());
    memcpy(saved_regs, regs, sizeof regs);
    sticky_update = true;
    check("apply fails when plane update pending stays set", !amdgpu_dce_apply());
    check("timeout restores every touched register",
          memcmp(regs, saved_regs, sizeof regs) == 0);
    check("timeout status details plane latch failure",
          strstr(amdgpu_dce_status(), "did not latch") &&
          strstr(amdgpu_dce_status(), "snapshot restored"));
    check("timeout leaves driver inactive and does not refresh gfx",
          !amdgpu_dce_active() && gfx_refresh_calls == 0);
    check("timeout performs MMIO writes before restore", writes_total > 0);
}

static void test_apply_success_and_status(void) {
    setup_active_1080p();
    check("validate before successful apply", amdgpu_dce_validate());
    writes_total = 0;
    bool ok = amdgpu_dce_apply();
    check("apply succeeds on matching fb_info and active topology", ok);
    check("apply performs MMIO writes", writes_total > 0);
    check("apply programs real timing registers",
          regs[R_CRTC_H_TOTAL] == 2200u - 1u &&
          regs[R_CRTC_H_BLANK_START_END] == (2112u | (192u << 16)) &&
          regs[R_CRTC_H_SYNC_A] == (44u << 16) &&
          regs[R_CRTC_V_TOTAL] == 1125u - 1u &&
          regs[R_CRTC_V_BLANK_START_END] == (1121u | (41u << 16)) &&
          regs[R_CRTC_V_SYNC_A] == (5u << 16) &&
          regs[R_CRTC_H_SYNC_A_CNTL] == 0 &&
          regs[R_CRTC_V_SYNC_A_CNTL] == 0);
    check("apply programs real plane registers reusing surface base",
          (regs[R_GRPH_ENABLE] & GRPH_ENABLE) &&
          regs[R_GRPH_CONTROL] == 2u &&
          regs[R_GRPH_SWAP_CNTL] == 0u &&
          regs[R_GRPH_PITCH] == 1920u &&
          regs[R_GRPH_PRIMARY_SURF] == 0x00400000u &&
          regs[R_GRPH_PRIMARY_SURF_HI] == 0u &&
          regs[R_GRPH_SECONDARY_SURF] == 0x00400000u &&
          regs[R_GRPH_X_START] == 0u &&
          regs[R_GRPH_Y_START] == 0u &&
          regs[R_GRPH_X_END] == 1920u &&
          regs[R_GRPH_Y_END] == 1080u &&
          regs[R_DESKTOP_HEIGHT] == 1080u &&
          regs[R_VIEWPORT_SIZE] == ((1920u << 16) | 1080u));
    check("apply enables CRTC and plane",
          (regs[R_CRTC_CONTROL] & CRTC_MASTER_EN) &&
          (regs[R_CRTC_BLANK_CONTROL] & CRTC_BLANK_DATA_EN) == 0 &&
          regs[R_MASTER_UPDATE_MODE] == 0u &&
          regs[R_CRTC_UPDATE_LOCK] == 0u);
    check("apply marks active and refreshes framebuffer",
          amdgpu_dce_active() && gfx_refresh_calls == 1);
    check("apply status logs mode/clocks/active",
          strstr(amdgpu_dce_status(), "active") &&
          strstr(amdgpu_dce_status(), "1920x1080@60") &&
          strstr(amdgpu_dce_status(), "pclk 148500 kHz") &&
          strstr(amdgpu_dce_status(), "CRTC_STATUS=") &&
          strstr(amdgpu_dce_status(), "DCE11"));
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
    test_generations();
    test_rejections();
    test_apply_size_mismatch();
    test_apply_timeout_rollback();
    test_apply_success_and_status();
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
