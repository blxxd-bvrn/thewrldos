/* Host tests for the generic modeset core: EDID, timings, atomic validation. */
#include "kernel.h"
#include "modeset.h"

int printf(const char *, ...);

static int checks, failures;
static void check(const char *name, bool good) {
    checks++;
    if (!good) { printf("FAIL %s\n", name); failures++; }
}
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void edid_finish(uint8_t e[128]) {
    uint8_t sum = 0;
    for (int i = 0; i < 127; i++) sum = (uint8_t)(sum + e[i]);
    e[127] = (uint8_t)(0 - sum);
}
static void edid_dtd_1080p(uint8_t *d) {
    memset(d, 0, 18);
    put16(d, 14850);
    d[2] = 1920 & 0xFF; d[3] = 280 & 0xFF;
    d[4] = (uint8_t)(((1920 >> 8) << 4) | ((280 >> 8) & 0x0F));
    d[5] = 1080 & 0xFF; d[6] = 45 & 0xFF;
    d[7] = (uint8_t)(((1080 >> 8) << 4) | ((45 >> 8) & 0x0F));
    d[8] = 88; d[9] = 44;
    d[10] = (4 << 4) | 5;
    d[17] = 0x1E;
}
static void make_edid(uint8_t e[128]) {
    memset(e, 0, 128);
    static const uint8_t hdr[8] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    memcpy(e, hdr, 8);
    uint16_t m = (uint16_t)((('W' - 'A' + 1) << 10) | (('R' - 'A' + 1) << 5) | ('L' - 'A' + 1));
    e[8] = (uint8_t)(m >> 8); e[9] = (uint8_t)m;
    put16(e + 10, 0x1234);
    e[12] = 0x78; e[13] = 0x56; e[14] = 0x34; e[15] = 0x12;
    e[16] = 1; e[17] = 36;   /* week 1, 2026 (year - 1990) */
    e[18] = 1; e[19] = 3;
    e[20] = 0x80; e[21] = 52; e[22] = 32;
    for (int i = 38; i < 54; i += 2) { e[i] = 0x01; e[i + 1] = 0x01; }
    edid_dtd_1080p(e + 54);
    e[72 + 3] = 0xFC;
    memcpy(e + 72 + 5, "WRLD Panel\n", 11);
    e[90 + 3] = 0xFD; e[90 + 5] = 60; e[90 + 6] = 144; e[90 + 7] = 30; e[90 + 8] = 90;
    e[90 + 9] = 60;
    e[126] = 0;
    edid_finish(e);
}

static void edid_tests(void) {
    uint8_t e[128];
    make_edid(e);
    ms_edid_info_t info;
    ms_mode_t modes[MS_MAX_MODES];
    int n = 0, pref = -1;
    char err[96];
    check("valid EDID parses", ms_edid_parse(e, sizeof e, &info, modes, MS_MAX_MODES, &n, &pref, err, sizeof err));
    check("EDID identity fields", !strcmp(info.manufacturer, "WRL") && info.product == 0x1234 &&
          info.serial == 0x12345678u && info.digital && info.width_cm == 52 && info.height_cm == 32);
    check("EDID monitor name and range", !strcmp(info.monitor_name, "WRLD Panel") &&
          info.max_pixel_clock_khz == 600000u && info.extension_count == 0);
    check("EDID preferred DTD", n >= 1 && pref == 0 && modes[0].hdisplay == 1920 && modes[0].vdisplay == 1080 &&
          modes[0].htotal == 2200 && modes[0].vtotal == 1125 && modes[0].pixel_clock_khz == 148500 &&
          modes[0].hsync_start == 2008 && modes[0].hsync_end == 2052 &&
          modes[0].vsync_start == 1084 && modes[0].vsync_end == 1089 && modes[0].hsync_pos && modes[0].vsync_pos);
    check("EDID refresh is about 60 Hz", ms_mode_refresh_mhz(&modes[0]) >= 59900 &&
          ms_mode_refresh_mhz(&modes[0]) <= 60100);
    check("EDID mode is valid", ms_mode_valid(&modes[0], err, sizeof err));

    uint8_t bad[128];
    memcpy(bad, e, 128); bad[0] = 1;
    check("bad EDID header rejected", !ms_edid_parse(bad, 128, NULL, NULL, 0, NULL, NULL, err, sizeof err) &&
          strstr(err, "header"));
    memcpy(bad, e, 128); bad[127] ^= 1;
    check("bad EDID checksum rejected", !ms_edid_parse(bad, 128, NULL, NULL, 0, NULL, NULL, err, sizeof err) &&
          strstr(err, "checksum"));
    check("short EDID rejected", !ms_edid_parse(e, 100, NULL, NULL, 0, NULL, NULL, err, sizeof err) &&
          strstr(err, "shorter"));
    memcpy(bad, e, 128); bad[18] = 2; edid_finish(bad);
    check("unsupported EDID version rejected", !ms_edid_parse(bad, 128, NULL, NULL, 0, NULL, NULL, err, sizeof err) &&
          strstr(err, "version"));

    /* Standard timing slot: 1280x1024@60 (5:4 aspect, 60 Hz). */
    make_edid(e);
    memset(e + 54, 0, 72);
    e[38] = (1280 / 8) - 31; e[39] = (2 << 6) | 0;
    edid_finish(e);
    n = 0; pref = -1;
    check("standard timing parsed", ms_edid_parse(e, 128, NULL, modes, MS_MAX_MODES, &n, &pref, err, sizeof err) &&
          n == 1 && modes[0].hdisplay == 1280 && modes[0].vdisplay == 1024 && pref == -1);
}

static int check_calls, commit_calls, rollback_calls;
static bool fail_check, fail_commit;
static bool t_check(void *ctx, const ms_display_t *o, const ms_display_t *n, const ms_plan_t *p, char *err, size_t cap) {
    (void)ctx; (void)o; (void)n; (void)p;
    check_calls++;
    if (fail_check) { snprintf(err, cap, "check refused"); return false; }
    return true;
}
static bool t_commit(void *ctx, const ms_display_t *o, const ms_display_t *n, const ms_plan_t *p, char *err, size_t cap) {
    (void)ctx; (void)o; (void)n; (void)p;
    commit_calls++;
    if (fail_commit) { snprintf(err, cap, "commit refused"); return false; }
    return true;
}
static void t_rollback(void *ctx, const ms_display_t *o) { (void)ctx; (void)o; rollback_calls++; }

static void state_tests(void) {
    uint8_t e[128]; make_edid(e);
    ms_display_t d; ms_display_init(&d, 1, 1, 0);
    int conn = ms_connector_add(&d, "Panel", MS_CONN_EDP);
    check("connector added", conn == 0 && d.nconnectors == 1);
    char err[96];
    check("connector accepts EDID", ms_connector_set_edid(&d, conn, e, 128, err, sizeof err) &&
          d.connectors[0].connected && d.connectors[0].has_edid && d.connectors[0].nmodes == 1);
    ms_mode_t m; check("standard 1080p mode", ms_mode_std(1920, 1080, 60, &m));
    check("connector adds duplicate-free mode", ms_connector_add_mode(&d, conn, &m) >= 0 && d.connectors[0].nmodes == 1);
    ms_ops_t ops = { NULL, t_check, t_commit, t_rollback };
    ms_commit_t c; ms_plan_t plan;
    check("atomic begin", ms_atomic_begin(&c, &d));
    check("set mode", ms_atomic_set_mode(&c, 0, conn, &m, 0x100000, MS_FMT_XRGB8888, err, sizeof err));
    check("atomic commit succeeds", ms_atomic_commit(&c, &d, &ops, &plan, err, sizeof err) &&
          plan.any && (plan.modeset_mask & 1) && (plan.crtcs_changed & 1) && (plan.planes_changed & 1) &&
          check_calls == 1 && commit_calls == 1 && rollback_calls == 0 &&
          d.crtcs[0].enabled && d.crtcs[0].fb == 0x100000 && d.planes[0].enabled && d.planes[0].fb == 0x100000);
    check("identical commit is a no-op plan", ms_atomic_begin(&c, &d) &&
          ms_atomic_set_mode(&c, 0, conn, &m, 0x100000, MS_FMT_XRGB8888, err, sizeof err) &&
          ms_atomic_commit(&c, &d, &ops, &plan, err, sizeof err) && !plan.any && commit_calls == 2);

    ms_mode_t badm = m; badm.hsync_end = badm.htotal + 1;
    check("invalid mode rejected by set_mode", ms_atomic_begin(&c, &d) &&
          !ms_atomic_set_mode(&c, 0, conn, &badm, 0x100000, MS_FMT_XRGB8888, err, sizeof err));
    check("mode not in connector list rejected", ms_atomic_begin(&c, &d) &&
          ms_atomic_set_mode(&c, 0, conn, &(ms_mode_t){ .pixel_clock_khz = 65000, .hdisplay = 1024, .hsync_start = 1048,
              .hsync_end = 1184, .htotal = 1344, .vdisplay = 768, .vsync_start = 771, .vsync_end = 777, .vtotal = 806 },
              0x100000, MS_FMT_XRGB8888, err, sizeof err) &&
          !ms_atomic_validate(&c, &plan, err, sizeof err) && strstr(err, "not supported"));
    check("zero framebuffer rejected", ms_atomic_begin(&c, &d) &&
          ms_atomic_set_mode(&c, 0, conn, &m, 0, MS_FMT_XRGB8888, err, sizeof err) &&
          !ms_atomic_validate(&c, &plan, err, sizeof err) && strstr(err, "framebuffer"));
    check("bad format rejected", ms_atomic_begin(&c, &d) &&
          !ms_atomic_set_mode(&c, 0, conn, &m, 0x100000, 99, err, sizeof err));
    check("check failure aborts before commit", ms_atomic_begin(&c, &d) &&
          ms_atomic_set_mode(&c, 0, conn, &m, 0x200000, MS_FMT_XRGB8888, err, sizeof err));
    fail_check = true;
    int commits = commit_calls;
    check("ops check refusal reported", !ms_atomic_commit(&c, &d, &ops, &plan, err, sizeof err) &&
          strstr(err, "check refused") && commit_calls == commits && d.crtcs[0].fb == 0x100000);
    fail_check = false;
    fail_commit = true;
    check("ops commit failure rolls back", !ms_atomic_commit(&c, &d, &ops, &plan, err, sizeof err) &&
          strstr(err, "commit refused") && rollback_calls == 1 && d.crtcs[0].fb == 0x100000);
    fail_commit = false;
    check("disable CRTC", ms_atomic_begin(&c, &d) && ms_atomic_disable(&c, 0) &&
          ms_atomic_commit(&c, &d, &ops, &plan, err, sizeof err) && !d.crtcs[0].enabled && !d.planes[0].enabled &&
          (plan.modeset_mask & 1));
    d.connectors[conn].connected = false;
    check("disconnected connector rejected", ms_atomic_begin(&c, &d) &&
          ms_atomic_set_mode(&c, 0, conn, &m, 0x100000, MS_FMT_XRGB8888, err, sizeof err) &&
          !ms_atomic_commit(&c, &d, &ops, &plan, err, sizeof err) && strstr(err, "disconnected"));

    ms_display_t d2; ms_display_init(&d2, 2, 2, 0);
    int c0 = ms_connector_add(&d2, "A", MS_CONN_EDP), c1 = ms_connector_add(&d2, "B", MS_CONN_DP);
    ms_connector_set_edid(&d2, c0, e, 128, err, sizeof err);
    ms_connector_set_edid(&d2, c1, e, 128, err, sizeof err);
    check("same connector on two CRTCs rejected", ms_atomic_begin(&c, &d2) &&
          ms_atomic_set_mode(&c, 0, c0, &m, 0x100000, MS_FMT_XRGB8888, err, sizeof err) &&
          ms_atomic_set_mode(&c, 1, c0, &m, 0x200000, MS_FMT_XRGB8888, err, sizeof err) &&
          !ms_atomic_validate(&c, &plan, err, sizeof err) && strstr(err, "two CRTCs"));
}

int main(void) {
    edid_tests();
    state_tests();
    printf("Generic modeset tests: %s (%d checks)\n", failures ? "FAILED" : "passed", checks);
    return failures ? 1 : 0;
}
