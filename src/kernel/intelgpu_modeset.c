/* Intel Gen9 (Skylake/Kaby/Coffee/Comet Lake) full modeset path, built on the
 * generic modeset core (src/kernel/modeset.c).
 *
 * Opt-in with intelgpu=modeset. It reads the active pipe/transcoder/DDI and
 * timing, validates a full atomic commit through the generic core, then
 * programs CDCLK, a shared DPLL, DDI/transcoder, pipe timings, watermarks and
 * the primary plane in the safe enable order. Every touched register is
 * snapshotted first and restored on any timeout or failure. Firmware scanout
 * remains authoritative unless the complete sequence succeeds.
 * Host-tested with mocked MMIO; physical validation is still required. */
#include "kernel.h"
#include "modeset.h"
#include "intelgpu_internal.h"

void gfx_refresh_framebuffer(void);

#define REG_PIPE_HTOTAL(p)       (0x60000u + (uint32_t)(p) * 0x1000u)
#define REG_PIPE_HBLANK(p)       (0x60004u + (uint32_t)(p) * 0x1000u)
#define REG_PIPE_HSYNC(p)        (0x60008u + (uint32_t)(p) * 0x1000u)
#define REG_PIPE_VTOTAL(p)       (0x6000Cu + (uint32_t)(p) * 0x1000u)
#define REG_PIPE_VBLANK(p)       (0x60010u + (uint32_t)(p) * 0x1000u)
#define REG_PIPE_VSYNC(p)        (0x60014u + (uint32_t)(p) * 0x1000u)
#define REG_PIPE_PIPESRC(p)      (0x6001Cu + (uint32_t)(p) * 0x1000u)
#define REG_PIPE_PIPEMISC(p)     (0x60024u + (uint32_t)(p) * 0x1000u)
#define REG_TRANS_DDI_CTL(t)     (0x60400u + (uint32_t)(t) * 0x1000u)
#define REG_TRANS_DDI_CTL2(t)    (0x60404u + (uint32_t)(t) * 0x1000u)
#define REG_TRANS_CONF(t)        (0x60408u + (uint32_t)(t) * 0x1000u)
#define REG_DSP_CTL(p)           (0x70180u + (uint32_t)(p) * 0x1000u)
#define REG_DSP_STRIDE(p)        (0x70188u + (uint32_t)(p) * 0x1000u)
#define REG_DSP_POS(p)           (0x7018Cu + (uint32_t)(p) * 0x1000u)
#define REG_DSP_SIZE(p)          (0x70190u + (uint32_t)(p) * 0x1000u)
#define REG_DSP_SURF(p)          (0x7019Cu + (uint32_t)(p) * 0x1000u)
#define REG_DSP_OFFSET(p)        (0x701A4u + (uint32_t)(p) * 0x1000u)
#define REG_DSP_LIVE(p)          (0x701ACu + (uint32_t)(p) * 0x1000u)
#define REG_DDI_BUF_CTL(port)    (0x64000u + (uint32_t)(port) * 0x100u)
#define REG_DP_TP_CTL(port)      (0x64040u + (uint32_t)(port) * 0x100u)
#define REG_CDCLK_CTL            0x46000u
#define REG_DBUF_CTL             0x45008u
#define REG_PW_CTL1              0x45400u
#define REG_PW_CTL2              0x45404u
#define REG_DPLL_CTRL1           0x6C05Cu
#define REG_DPLL_CTRL2           0x6C060u
#define REG_DPLL_CFGCR1(n)       (0x6C000u + (uint32_t)((n) - 1) * 0x40u)
#define REG_DPLL_CFGCR2(n)       (0x6C004u + (uint32_t)((n) - 1) * 0x40u)
#define REG_SKL_WM_LINETIME(p)   (0x70000u + (uint32_t)(p) * 0x1000u)
#define REG_SKL_WM_TRANS(p)      (0x70004u + (uint32_t)(p) * 0x1000u)
#define REG_SKL_WM_PIPE(p)       (0x70008u + (uint32_t)(p) * 0x1000u)
#define REG_SKL_WM_PLANE(p, pl)  (0x70200u + (uint32_t)(p) * 0x1000u + (uint32_t)(pl) * 0x40u)
#define REG_DSP_FBC_CTL(p)       (0x43208u + (uint32_t)(p) * 0x40u)
#define REG_DSP_PSR_CTL(p)       (0x60800u + (uint32_t)(p) * 0x1000u)

#define TRANS_ENABLE             0x80000000u
#define TRANS_STATE_ENABLED      0x40000000u
#define PLANE_ENABLE             0x80000000u
#define DDI_BUF_ENABLE           0x80000000u
#define PW_STATE_ENABLED         0x30000000u
#define PW_REQUEST               0x10000000u

typedef struct { uint32_t off, value; } ms_regsave_t;
#define IM_MAX_SAVED 32
typedef struct {
    bool probed, active, failed;
    int pipe, trans, port;
    ms_display_t disp;
    int conn;
    ms_mode_t cur_mode;
    uint32_t fb_ggtt;
    uint32_t fb_bytes;
    intelgpu_gtt_obj_t fb;
    bool owns_fb;
    uint32_t cdclk_khz, pclk_khz;
    int pll;
    ms_regsave_t saved[IM_MAX_SAVED];
    int nsaved;
    char status[384];
    char why[96];
} im_state_t;
static im_state_t IM;

static void im_status(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(IM.status, sizeof IM.status, fmt, ap);
    va_end(ap);
}
static bool im_fail(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(IM.why, sizeof IM.why, fmt, ap);
    va_end(ap);
    IM.failed = true;
    im_status("modeset: %s", IM.why);
    return false;
}
static uint32_t im_rd(uint32_t off) { return intelgpu_mmio_read(off); }
static void im_wr(uint32_t off, uint32_t val) { intelgpu_mmio_write(off, val); }
static void im_save(uint32_t off) {
    for (int i = 0; i < IM.nsaved; i++) if (IM.saved[i].off == off) return;
    if (IM.nsaved < IM_MAX_SAVED) {
        IM.saved[IM.nsaved].off = off;
        IM.saved[IM.nsaved].value = im_rd(off);
        IM.nsaved++;
    }
}
static void im_restore(void) {
    for (int i = IM.nsaved - 1; i >= 0; i--) im_wr(IM.saved[i].off, IM.saved[i].value);
    IM.nsaved = 0;
}

/* Gen9 CDCLK selection: 337.5, 450, 540 and 675 MHz. */
static const struct { uint32_t khz, sel; } im_cdclk[] = {
    { 337500, 0 }, { 450000, 1 }, { 540000, 2 }, { 675000, 3 },
};
static bool im_choose_cdclk(uint32_t pclk, uint32_t *khz, uint32_t *sel) {
    for (size_t i = 0; i < ARRAY_LEN(im_cdclk); i++) {
        if (im_cdclk[i].khz >= pclk) {
            *khz = im_cdclk[i].khz; *sel = im_cdclk[i].sel;
            return true;
        }
    }
    return false;
}

/* Shared DPLL 1..4: pclk = cdclk * (NDIV + FRAC/65536) / (P * Q * K).
 * P=Q=K=1 keeps the ratio in the documented 1..255 NDIV range for every
 * CDCLK/pixel-clock pair selected above. Register field positions follow the
 * Gen9 PRM; physical validation is still required. */
static bool im_pll_calc(uint32_t pclk, uint32_t cdclk, int *pll, uint32_t *cfg1, uint32_t *cfg2) {
    if (!pclk || !cdclk || cdclk < pclk) return false;
    uint32_t ndiv = cdclk / pclk;
    uint32_t rem = cdclk % pclk;
    uint32_t frac = (uint32_t)(((uint64_t)rem * 65536u + pclk / 2u) / pclk);
    if (frac >= 65536u) { frac = 0; ndiv++; }
    if (ndiv < 1 || ndiv > 255) return false;
    *pll = 1;
    *cfg1 = (1u << 12) | (1u << 16);            /* P=1, Q=1, K=1 */
    *cfg2 = (ndiv << 16) | (frac & 0xFFFFu);
    return true;
}
static bool im_read_timing(int pipe, ms_mode_t *m) {
    uint32_t ht = im_rd(REG_PIPE_HTOTAL(pipe)) & 0xFFFFu;
    uint32_t hb = im_rd(REG_PIPE_HBLANK(pipe)) & 0xFFFFu;
    uint32_t hs = im_rd(REG_PIPE_HSYNC(pipe));
    uint32_t vt = im_rd(REG_PIPE_VTOTAL(pipe)) & 0xFFFFu;
    uint32_t vb = im_rd(REG_PIPE_VBLANK(pipe)) & 0xFFFFu;
    uint32_t vs = im_rd(REG_PIPE_VSYNC(pipe));
    uint32_t ps = im_rd(REG_PIPE_PIPESRC(pipe));
    if (ht == 0xFFFFu || hb == 0xFFFFu || vt == 0xFFFFu || vb == 0xFFFFu || ps == 0xFFFFFFFFu) return false;
    memset(m, 0, sizeof *m);
    m->htotal = (uint16_t)(ht + 1u); m->hdisplay = (uint16_t)(m->htotal - (hb + 1u));
    m->hsync_start = (uint16_t)((hs & 0xFFFFu) + 1u);
    m->hsync_end = (uint16_t)(((hs >> 16) & 0xFFFFu) + 1u);
    m->vtotal = (uint16_t)(vt + 1u); m->vdisplay = (uint16_t)(m->vtotal - (vb + 1u));
    m->vsync_start = (uint16_t)((vs & 0xFFFFu) + 1u);
    m->vsync_end = (uint16_t)(((vs >> 16) & 0xFFFFu) + 1u);
    if (!m->hdisplay || !m->vdisplay) return false;
    uint32_t w = (ps & 0xFFFFu) + 1u, h = ((ps >> 16) & 0xFFFFu) + 1u;
    if (w != m->hdisplay || h != m->vdisplay) return false;
    ms_mode_t std;
    if (ms_mode_std(m->hdisplay, m->vdisplay, 60, &std) &&
        std.htotal == m->htotal && std.vtotal == m->vtotal) {
        m->pixel_clock_khz = std.pixel_clock_khz;
        m->hsync_pos = std.hsync_pos; m->vsync_pos = std.vsync_pos;
    } else {
        m->pixel_clock_khz = (uint32_t)(((uint64_t)m->htotal * m->vtotal * 60u + 500u) / 1000u);
        m->hsync_pos = true; m->vsync_pos = true;
    }
    ms_mode_name(m);
    return ms_mode_valid(m, NULL, 0);
}
static void im_write_timing(int pipe, const ms_mode_t *m) {
    im_save(REG_PIPE_HTOTAL(pipe)); im_save(REG_PIPE_HBLANK(pipe)); im_save(REG_PIPE_HSYNC(pipe));
    im_save(REG_PIPE_VTOTAL(pipe)); im_save(REG_PIPE_VBLANK(pipe)); im_save(REG_PIPE_VSYNC(pipe));
    im_save(REG_PIPE_PIPESRC(pipe)); im_save(REG_PIPE_PIPEMISC(pipe));
    uint32_t hb = m->htotal - m->hdisplay, vb = m->vtotal - m->vdisplay;
    im_wr(REG_PIPE_HTOTAL(pipe), (uint32_t)(m->htotal - 1u));
    im_wr(REG_PIPE_HBLANK(pipe), hb - 1u);
    im_wr(REG_PIPE_HSYNC(pipe), (uint32_t)(m->hsync_start - 1u) |
          ((uint32_t)(m->hsync_end - 1u) << 16));
    im_wr(REG_PIPE_VTOTAL(pipe), (uint32_t)(m->vtotal - 1u));
    im_wr(REG_PIPE_VBLANK(pipe), vb - 1u);
    im_wr(REG_PIPE_VSYNC(pipe), (uint32_t)(m->vsync_start - 1u) |
          ((uint32_t)(m->vsync_end - 1u) << 16));
    im_wr(REG_PIPE_PIPESRC(pipe), (uint32_t)(m->hdisplay - 1u) |
          ((uint32_t)(m->vdisplay - 1u) << 16));
    uint32_t misc = im_rd(REG_PIPE_PIPEMISC(pipe)) & ~0x18u;
    if (m->hsync_pos) misc |= 1u << 3;
    if (m->vsync_pos) misc |= 1u << 4;
    im_wr(REG_PIPE_PIPEMISC(pipe), misc);
}

static bool im_wait_mask(uint32_t off, uint32_t mask, uint32_t want, uint32_t timeout_ms) {
    uint32_t start = timer_ticks(), polls = 0;
    for (;;) {
        uint32_t v = im_rd(off);
        if (v == 0xFFFFFFFFu) return false;
        if ((v & mask) == want) return true;
        if ((uint32_t)(timer_ticks() - start) >= timeout_ms || ++polls >= 2000000u) return false;
        __asm__ volatile("pause" ::: "memory");
    }
}
static void im_write_watermarks(int pipe, const ms_mode_t *m, int plane) {
    uint32_t line_time = (uint32_t)(((uint64_t)m->htotal * 1000u) / MAX(1u, m->pixel_clock_khz));
    if (line_time < 1) line_time = 1;
    im_save(REG_SKL_WM_LINETIME(pipe)); im_save(REG_SKL_WM_TRANS(pipe));
    im_save(REG_SKL_WM_PIPE(pipe)); im_save(REG_SKL_WM_PLANE(pipe, plane));
    im_wr(REG_SKL_WM_LINETIME(pipe), line_time);
    im_wr(REG_SKL_WM_TRANS(pipe), 32u);
    im_wr(REG_SKL_WM_PIPE(pipe), 16u);
    im_wr(REG_SKL_WM_PLANE(pipe, plane), 8u);
}
static void im_write_plane(int pipe, const ms_mode_t *m, uint32_t ggtt_va, uint8_t fmt) {
    uint32_t pitch = (uint32_t)m->hdisplay * 4u;
    uint32_t ctl = PLANE_ENABLE | (4u << 24);
    if (fmt == MS_FMT_XBGR8888) ctl |= 1u << 20;
    im_save(REG_DSP_CTL(pipe)); im_save(REG_DSP_STRIDE(pipe)); im_save(REG_DSP_POS(pipe));
    im_save(REG_DSP_SIZE(pipe)); im_save(REG_DSP_OFFSET(pipe)); im_save(REG_DSP_SURF(pipe));
    im_wr(REG_DSP_STRIDE(pipe), (pitch / 64u) & 0xFFFu);
    im_wr(REG_DSP_POS(pipe), 0);
    im_wr(REG_DSP_SIZE(pipe), ((uint32_t)(m->vdisplay - 1u) << 16) | (uint32_t)(m->hdisplay - 1u));
    im_wr(REG_DSP_OFFSET(pipe), 0);
    im_wr(REG_DSP_SURF(pipe), ggtt_va & ~0xFFFu);
    im_wr(REG_DSP_CTL(pipe), ctl);
}

static bool im_check(void *ctx, const ms_display_t *old_s, const ms_display_t *next,
                     const ms_plan_t *plan, char *err, size_t cap) {
    (void)ctx; (void)old_s; (void)plan;
    if (IM.pipe < 0 || IM.trans < 0 || IM.port < 0 || IM.port > 5) {
        snprintf(err, cap, "no active pipe/transcoder/DDI"); return false;
    }
    if (!next->crtcs[0].enabled || next->crtcs[0].connector != IM.conn) {
        snprintf(err, cap, "modeset requires CRTC 0 on the probed connector"); return false;
    }
    const ms_mode_t *m = &next->crtcs[0].mode;
    uint32_t cdclk = 0, sel = 0, c1 = 0, c2 = 0; int pll = 0;
    if (!im_choose_cdclk(m->pixel_clock_khz, &cdclk, &sel)) { snprintf(err, cap, "no CDCLK for pixel clock"); return false; }
    if (!im_pll_calc(m->pixel_clock_khz, cdclk, &pll, &c1, &c2)) { snprintf(err, cap, "no DPLL ratio for pixel clock"); return false; }
    if (IM.fb_ggtt != next->crtcs[0].fb || !IM.fb.backing ||
        (uint64_t)IM.fb.bytes < (uint64_t)m->hdisplay * 4u * m->vdisplay) {
        snprintf(err, cap, "framebuffer is not the prepared GGTT buffer"); return false;
    }
    uint32_t pw = im_rd(REG_PW_CTL1) | (IM.pipe ? im_rd(REG_PW_CTL2) : 0);
    uint32_t dbuf = im_rd(REG_DBUF_CTL);
    if (pw == 0xFFFFFFFFu || dbuf == 0xFFFFFFFFu) { snprintf(err, cap, "display power registers unreadable"); return false; }
    if ((pw & PW_STATE_ENABLED) != PW_STATE_ENABLED) { snprintf(err, cap, "display power well 1 is off"); return false; }
    if (IM.pipe && (im_rd(REG_PW_CTL2) & PW_STATE_ENABLED) != PW_STATE_ENABLED) {
        snprintf(err, cap, "display power well 2 is off"); return false;
    }
    if (!(dbuf & 0x40000000u)) { snprintf(err, cap, "DBUF power state is off"); return false; }
    IM.cdclk_khz = cdclk; IM.pclk_khz = m->pixel_clock_khz; IM.pll = pll;
    return true;
}

static bool im_commit(void *ctx, const ms_display_t *old_s, const ms_display_t *next,
                      const ms_plan_t *plan, char *err, size_t cap) {
    (void)ctx; (void)old_s; (void)plan;
    const ms_crtc_t *cr = &next->crtcs[0];
    const ms_mode_t *m = &cr->mode;
    uint32_t sel = 0, cdclk = 0, c1 = 0, c2 = 0; int pll = 0;
    if (!im_choose_cdclk(m->pixel_clock_khz, &cdclk, &sel) ||
        !im_pll_calc(m->pixel_clock_khz, cdclk, &pll, &c1, &c2)) {
        snprintf(err, cap, "clock calculation failed"); return false;
    }
    IM.nsaved = 0;
    im_save(REG_TRANS_CONF(IM.trans));
    im_wr(REG_TRANS_CONF(IM.trans), im_rd(REG_TRANS_CONF(IM.trans)) & ~(TRANS_ENABLE | TRANS_STATE_ENABLED));
    if (!im_wait_mask(REG_TRANS_CONF(IM.trans), TRANS_ENABLE | TRANS_STATE_ENABLED, 0, 50)) {
        uint32_t tc = im_rd(REG_TRANS_CONF(IM.trans));
        im_restore();
        snprintf(err, cap, "transcoder %c did not disable (TRANS_CONF=%08x)",
                 'A' + IM.trans, tc);
        return false;
    }
    im_save(REG_DSP_CTL(IM.pipe));
    im_wr(REG_DSP_CTL(IM.pipe), im_rd(REG_DSP_CTL(IM.pipe)) & ~PLANE_ENABLE);
    im_save(REG_CDCLK_CTL);
    im_wr(REG_CDCLK_CTL, (im_rd(REG_CDCLK_CTL) & ~(7u << 25)) | (sel << 25));
    im_save(REG_DPLL_CTRL1); im_save(REG_DPLL_CTRL2);
    im_save(REG_DPLL_CFGCR1(pll)); im_save(REG_DPLL_CFGCR2(pll));
    im_wr(REG_DPLL_CFGCR1(pll), c1);
    im_wr(REG_DPLL_CFGCR2(pll), c2);
    im_wr(REG_DPLL_CTRL1, (im_rd(REG_DPLL_CTRL1) & ~0xFu) | (1u << (pll - 1)));
    im_wr(REG_DPLL_CTRL2, im_rd(REG_DPLL_CTRL2) & ~(1u << (pll - 1)));
    im_save(REG_DDI_BUF_CTL(IM.port));
    im_wr(REG_DDI_BUF_CTL(IM.port), (im_rd(REG_DDI_BUF_CTL(IM.port)) & ~0xFu) | DDI_BUF_ENABLE);
    im_save(REG_TRANS_DDI_CTL(IM.trans)); im_save(REG_TRANS_DDI_CTL2(IM.trans));
    im_wr(REG_TRANS_DDI_CTL(IM.trans), TRANS_ENABLE | ((uint32_t)IM.port << 24) |
          ((IM.port == 0 ? 2u : 1u) << 28));
    im_write_timing(IM.pipe, m);
    im_write_watermarks(IM.pipe, m, 0);
    im_write_plane(IM.pipe, m, cr->fb, cr->format);
    im_wr(REG_DSP_CTL(IM.pipe), im_rd(REG_DSP_CTL(IM.pipe)) & ~PLANE_ENABLE);
    im_wr(REG_TRANS_CONF(IM.trans), TRANS_ENABLE | TRANS_STATE_ENABLED);
    if (!im_wait_mask(REG_TRANS_CONF(IM.trans), TRANS_ENABLE | TRANS_STATE_ENABLED,
                      TRANS_ENABLE | TRANS_STATE_ENABLED, 50)) {
        uint32_t tc = im_rd(REG_TRANS_CONF(IM.trans));
        im_restore();
        snprintf(err, cap, "transcoder %c did not enable (TRANS_CONF=%08x)",
                 'A' + IM.trans, tc);
        return false;
    }
    im_wr(REG_DSP_CTL(IM.pipe), im_rd(REG_DSP_CTL(IM.pipe)) | PLANE_ENABLE);
    if (!im_wait_mask(REG_DSP_LIVE(IM.pipe), 0xFFFFF000u, cr->fb & 0xFFFFF000u, 200)) {
        uint32_t live = im_rd(REG_DSP_LIVE(IM.pipe));
        im_restore();
        snprintf(err, cap, "plane %c did not latch framebuffer (SURFLIVE=%08x want=%08x)",
                 'A' + IM.pipe, live, cr->fb & 0xFFFFF000u);
        return false;
    }
    return true;
}
static void im_rollback(void *ctx, const ms_display_t *old_s) { (void)ctx; (void)old_s; im_restore(); }
static ms_ops_t im_ops = { NULL, im_check, im_commit, im_rollback };

bool intelgpu_modeset_probe(void) {
    memset(&IM, 0, sizeof IM);
    IM.pipe = IM.trans = IM.port = -1;
    if (!intelgpu_available()) return im_fail("GPU probe not ready");
    if (intelgpu_is_lp()) return im_fail("Gen9 LP modeset is not enabled yet");
    int active_t = -1, active_p = -1, ntrans = 0, npipes = 0;
    for (int t = 0; t < 3; t++) {
        uint32_t v = im_rd(REG_TRANS_CONF(t));
        if (v == 0xFFFFFFFFu) return im_fail("transcoder %d register unreadable", t);
        if (v & TRANS_ENABLE) { ntrans++; if (active_t < 0) active_t = t; }
    }
    if (ntrans != 1 || active_t < 0) return im_fail("expected one active transcoder, found %d", ntrans);
    for (int p = 0; p < 3; p++) {
        uint32_t v = im_rd(REG_PIPE_PIPESRC(p));
        if (v == 0xFFFFFFFFu) return im_fail("pipe %d register unreadable", p);
        if (v) { npipes++; if (active_p < 0) active_p = p; }
    }
    if (npipes != 1 || active_p < 0) return im_fail("expected one active pipe, found %d", npipes);
    uint32_t tctl = im_rd(REG_TRANS_DDI_CTL(active_t));
    if (tctl == 0xFFFFFFFFu) return im_fail("trans DDI control unreadable");
    int port = (int)((tctl >> 24) & 0xFu);
    if (port < 0 || port > 5) return im_fail("transcoder uses unsupported DDI %d", port);
    ms_mode_t cur;
    if (!im_read_timing(active_p, &cur)) return im_fail("pipe timing is not a valid mode");
    IM.pipe = active_p; IM.trans = active_t; IM.port = port; IM.cur_mode = cur;
    ms_display_init(&IM.disp, 1, 1, 0);
    IM.conn = ms_connector_add(&IM.disp, port == 0 ? "eDP" : "DP", port == 0 ? MS_CONN_EDP : MS_CONN_DP);
    if (IM.conn < 0) return im_fail("cannot add connector");
    IM.disp.connectors[IM.conn].connected = true;
    if (ms_connector_add_mode(&IM.disp, IM.conn, &cur) < 0) return im_fail("cannot add current mode");
    static const uint16_t std[][2] = { { 1024, 768 }, { 1280, 720 }, { 1920, 1080 } };
    for (size_t i = 0; i < ARRAY_LEN(std); i++) {
        ms_mode_t sm;
        if (ms_mode_std(std[i][0], std[i][1], 60, &sm)) ms_connector_add_mode(&IM.disp, IM.conn, &sm);
    }
    IM.probed = true; IM.active = false; IM.failed = false;
    im_status("modeset: pipe %c trans %c DDI %c %s, current %s (pclk %u kHz); atomic core ready",
              'A' + IM.pipe, 'A' + IM.trans, 'A' + IM.port, ms_connector_name(IM.disp.connectors[IM.conn].type),
              cur.name, cur.pixel_clock_khz);
    return true;
}

/* Read-only physical-validation diagnostics: reads the active topology,
 * timing, display/guard/clock registers and reports the clock plan. It never
 * writes a display or clock register and never claims physical validation. */
bool intelgpu_modeset_validate(void) {
    if (!intelgpu_modeset_probe()) {
        im_status("validate: rejected: %s; read-only, physical validation not performed",
                  IM.why[0] ? IM.why : "probe failed");
        return false;
    }
    int p = IM.pipe, t = IM.trans, port = IM.port;
    const ms_mode_t *m = &IM.cur_mode;
    uint32_t transconf = im_rd(REG_TRANS_CONF(t));
    uint32_t transddi = im_rd(REG_TRANS_DDI_CTL(t));
    uint32_t transddi2 = im_rd(REG_TRANS_DDI_CTL2(t));
    uint32_t ddibuf = im_rd(REG_DDI_BUF_CTL(port));
    uint32_t cdclk_ctl = im_rd(REG_CDCLK_CTL);
    uint32_t dbuf = im_rd(REG_DBUF_CTL);
    uint32_t pw1 = im_rd(REG_PW_CTL1);
    uint32_t pw2 = im_rd(REG_PW_CTL2);
    uint32_t ht = im_rd(REG_PIPE_HTOTAL(p));
    uint32_t hb = im_rd(REG_PIPE_HBLANK(p));
    uint32_t hs = im_rd(REG_PIPE_HSYNC(p));
    uint32_t vt = im_rd(REG_PIPE_VTOTAL(p));
    uint32_t vb = im_rd(REG_PIPE_VBLANK(p));
    uint32_t vs = im_rd(REG_PIPE_VSYNC(p));
    uint32_t ps = im_rd(REG_PIPE_PIPESRC(p));
    uint32_t pm = im_rd(REG_PIPE_PIPEMISC(p));
    uint32_t dctl = im_rd(REG_DSP_CTL(p));
    uint32_t dstride = im_rd(REG_DSP_STRIDE(p));
    uint32_t dsize = im_rd(REG_DSP_SIZE(p));
    uint32_t dsurf = im_rd(REG_DSP_SURF(p));
    uint32_t dlive = im_rd(REG_DSP_LIVE(p));
    uint32_t wml = im_rd(REG_SKL_WM_LINETIME(p));
    uint32_t wmt = im_rd(REG_SKL_WM_TRANS(p));
    uint32_t wmp = im_rd(REG_SKL_WM_PIPE(p));
    uint32_t wmpl = im_rd(REG_SKL_WM_PLANE(p, 0));
    uint32_t dpll1 = im_rd(REG_DPLL_CTRL1);
    uint32_t dpll2 = im_rd(REG_DPLL_CTRL2);
    uint32_t fbc = im_rd(REG_DSP_FBC_CTL(p));
    uint32_t psr = im_rd(REG_DSP_PSR_CTL(p));
    bool pw1_ok = (pw1 & PW_STATE_ENABLED) == PW_STATE_ENABLED;
    bool pw2_ok = !p || (pw2 & PW_STATE_ENABLED) == PW_STATE_ENABLED;
    bool dbuf_ok = (dbuf & 0x40000000u) != 0;
    bool fbc_ok = !(fbc & 0x80000000u);
    bool psr_ok = !(psr & 0x80000000u);
    bool guards_ok = pw1_ok && pw2_ok && dbuf_ok && fbc_ok && psr_ok;
    uint32_t cdclk = 0, sel = 0, c1 = 0, c2 = 0; int pll = 0;
    bool clock_ok = im_choose_cdclk(m->pixel_clock_khz, &cdclk, &sel) &&
                    im_pll_calc(m->pixel_clock_khz, cdclk, &pll, &c1, &c2);
    const char *conn = ms_connector_name(IM.disp.connectors[IM.conn].type);
    const char *result = (guards_ok && clock_ok) ? "read-only checks consistent"
                                                 : "read-only checks need attention";
    klog("intelgpu: validate: pipe=%c trans=%c DDI=%c %s mode=%s pclk=%u kHz; TRANS_CONF=%08x TRANS_DDI_CTL=%08x TRANS_DDI_CTL2=%08x DDI_BUF_CTL=%08x CDCLK_CTL=%08x DBUF_CTL=%08x PW1=%08x PW2=%08x",
         'A' + p, 'A' + t, 'A' + port, conn, m->name, m->pixel_clock_khz,
         transconf, transddi, transddi2, ddibuf, cdclk_ctl, dbuf, pw1, pw2);
    klog("intelgpu: validate: timing HTOTAL=%08x HBLANK=%08x HSYNC=%08x VTOTAL=%08x VBLANK=%08x VSYNC=%08x PIPESRC=%08x PIPEMISC=%08x; DSP CTL=%08x STRIDE=%08x SIZE=%08x SURF=%08x LIVE=%08x; WM LINE=%08x TRANS=%08x PIPE=%08x PLANE=%08x",
         ht, hb, hs, vt, vb, vs, ps, pm, dctl, dstride, dsize, dsurf, dlive,
         wml, wmt, wmp, wmpl);
    klog("intelgpu: validate: guards PW1=%s PW2=%s DBUF=%s FBC=%s PSR=%s; DPLL_CTRL1=%08x DPLL_CTRL2=%08x; clock pclk=%u cdclk=%u sel=%u pll=%d cfg1=%08x cfg2=%08x calc=%s; %s; physical validation not performed",
         pw1_ok ? "on" : "OFF", pw2_ok ? "on" : "OFF", dbuf_ok ? "on" : "OFF",
         fbc_ok ? "off" : "ON", psr_ok ? "off" : "ON", dpll1, dpll2,
         m->pixel_clock_khz, cdclk, sel, pll, c1, c2,
         clock_ok ? "consistent" : "failed", result);
    im_status("validate: pipe %c trans %c DDI %c %s, mode %s (pclk %u kHz), CDCLK %u kHz sel %u, DPLL%d cfg1=%08x cfg2=%08x; guards %s; clock %s; read-only, physical validation not performed",
              'A' + p, 'A' + t, 'A' + port, conn, m->name, m->pixel_clock_khz,
              cdclk, sel, pll, c1, c2, guards_ok ? "ok" : "check",
              clock_ok ? "plan ok" : "calc failed");
    return guards_ok && clock_ok;
}

bool intelgpu_modeset_apply(uint32_t width, uint32_t height) {
    if (!IM.probed && !intelgpu_modeset_probe()) return false;
    if (IM.failed) { IM.failed = false; IM.why[0] = 0; }
    const ms_mode_t *target = &IM.cur_mode;
    if (width && height) {
        target = NULL;
        ms_connector_t *cn = &IM.disp.connectors[IM.conn];
        for (int i = 0; i < cn->nmodes; i++)
            if (cn->modes[i].hdisplay == width && cn->modes[i].vdisplay == height) { target = &cn->modes[i]; break; }
        if (!target) return im_fail("mode %ux%u is not in the connector list", width, height);
    }
    if (target->hdisplay != fb_info.width || target->vdisplay != fb_info.height)
        return im_fail("mode %s differs from the firmware framebuffer; resize handoff not wired yet", target->name);
    uint32_t pitch = (uint32_t)target->hdisplay * 4u;
    uint64_t bytes64 = (uint64_t)pitch * target->vdisplay;
    if (!bytes64 || bytes64 > 0x7FFF0000ull) return im_fail("framebuffer size is unsupported");
    intelgpu_gtt_obj_t obj;
    if (!intelgpu_gtt_alloc(&obj, (uint32_t)bytes64, 256u * 1024u))
        return im_fail("GTT framebuffer allocation failed (%u bytes)", (uint32_t)bytes64);
    if (!fb_info.addr) { intelgpu_gtt_free(&obj); return im_fail("no source framebuffer"); }
    memcpy(obj.backing, (const void *)(uintptr_t)fb_info.addr, (size_t)bytes64);
    __sync_synchronize();
    intelgpu_gtt_obj_t old_obj = IM.fb;
    bool had_old = IM.owns_fb;
    IM.fb = obj; IM.fb_ggtt = obj.ggtt_va; IM.fb_bytes = obj.bytes; IM.owns_fb = true;
    char err[96] = "unknown error";
    ms_commit_t c; ms_plan_t plan;
    bool ok = ms_atomic_begin(&c, &IM.disp) &&
              ms_atomic_set_mode(&c, 0, IM.conn, target, obj.ggtt_va, MS_FMT_XRGB8888, err, sizeof err) &&
              ms_atomic_commit(&c, &IM.disp, &im_ops, &plan, err, sizeof err);
    if (!ok) {
        IM.fb = old_obj; IM.fb_ggtt = had_old ? old_obj.ggtt_va : 0;
        IM.fb_bytes = had_old ? old_obj.bytes : 0; IM.owns_fb = had_old;
        intelgpu_gtt_free(&obj);
        IM.failed = true;
        im_status("modeset: commit failed on pipe %c/trans %c/DDI %c mode %s (pclk %u kHz): %s; firmware scanout restored",
                  'A' + IM.pipe, 'A' + IM.trans, 'A' + IM.port, target->name,
                  target->pixel_clock_khz, err);
        return false;
    }
    if (had_old) intelgpu_gtt_free(&old_obj);
    IM.active = true; IM.failed = false;
    IM.cur_mode = *target;
    fb_info.addr = (uintptr_t)obj.backing;
    fb_info.physical = obj.phys;
    fb_info.width = target->hdisplay; fb_info.height = target->vdisplay;
    fb_info.pitch = pitch; fb_info.bpp = 32;
    fb_info.red_pos = 16; fb_info.red_bits = 8;
    fb_info.green_pos = 8; fb_info.green_bits = 8;
    fb_info.blue_pos = 0; fb_info.blue_bits = 8;
    fb_info.write_combining = false;
    gfx_refresh_framebuffer();
    im_status("modeset: %s on pipe %c/trans %c/DDI %c, pclk %u kHz, CDCLK %u kHz, DPLL%d, framebuffer %08x; active",
              target->name, 'A' + IM.pipe, 'A' + IM.trans, 'A' + IM.port,
              target->pixel_clock_khz, IM.cdclk_khz, IM.pll, obj.ggtt_va);
    return true;
}
bool intelgpu_modeset_active(void) { return IM.active; }
const char *intelgpu_modeset_status(void) { return IM.status[0] ? IM.status : "modeset: not probed"; }
void intelgpu_modeset_diagnostics(char *out, size_t cap) {
    if (!out || !cap) return;
    snprintf(out, cap, "Intel modeset: %s\nIntel modeset state: pipe=%d trans=%d port=%d active=%d fb=%08x saved=%d\n",
             intelgpu_modeset_status(), IM.pipe, IM.trans, IM.port, IM.active ? 1 : 0, IM.fb_ggtt, IM.nsaved);
}
