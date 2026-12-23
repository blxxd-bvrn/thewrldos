/* AMD GCN DCE display/modeset stage (DCE 6/8/10/11), built on the generic
 * modeset core (src/kernel/modeset.c).
 *
 * The register offsets below are an abstraction for the DCE generations we
 * support. They are intentionally grouped in one table and have NOT been
 * verified on physical hardware: actual DCE register bases, strides and bit
 * positions may differ and must be validated against hardware before any
 * physical display handoff is claimed. Host tests exercise the sequencing with
 * mocked MMIO only. DCE 12 and unknown versions are rejected. */
#include "kernel.h"
#include "modeset.h"
#include "amdgpu_internal.h"

/* Relative CRTC register offsets from the per-CRTC base. */
enum {
    DCE_CRTC_H_TOTAL = 0x00,       /* horizontal total (stored total - 1) */
    DCE_CRTC_H_BLANK = 0x04,       /* low16 blank start - 1, high16 blank end - 1 */
    DCE_CRTC_H_SYNC  = 0x08,       /* low16 sync start - 1, high16 sync end - 1 */
    DCE_CRTC_V_TOTAL = 0x0C,       /* vertical total (stored total - 1) */
    DCE_CRTC_V_BLANK = 0x10,       /* low16 blank start - 1, high16 blank end - 1 */
    DCE_CRTC_V_SYNC  = 0x14,       /* low16 sync start - 1, high16 sync end - 1 */
    DCE_CRTC_CONTROL = 0x20,       /* master enable bit */
    DCE_CRTC_STATUS  = 0x24,       /* active/enable status bit */
    DCE_CRTC_BLANK   = 0x28,       /* blank control bit */
    DCE_CRTC_SYNC_POL = 0x2C,      /* bit0 hsync pos, bit1 vsync pos */
};

/* Relative primary graphics plane register offsets from the plane base. */
enum {
    DCE_GRPH_CONTROL = 0x00,       /* enable + format field */
    DCE_GRPH_PITCH   = 0x04,       /* line pitch in bytes */
    DCE_GRPH_SURF_LO = 0x08,       /* primary surface address low 32 bits */
    DCE_GRPH_SURF_HI = 0x0C,       /* primary surface address high 32 bits */
    DCE_GRPH_OFFSET  = 0x10,       /* panning offset */
    DCE_GRPH_X_START = 0x14,       /* viewport start x */
    DCE_GRPH_Y_START = 0x18,       /* viewport start y */
    DCE_GRPH_X_END   = 0x1C,       /* viewport end x (inclusive) */
    DCE_GRPH_Y_END   = 0x20,       /* viewport end y (inclusive) */
    DCE_GRPH_UPDATE  = 0x24,       /* bit0 pending, bit1 clear/latch request */
};

/* Guard registers (per-generation base; physical meaning needs hardware
 * validation): read-only presence/readability guards for the display block. */
enum {
    DCE_GUARD_CLK_CNTL  = 0x00,
    DCE_GUARD_PIPE_CNTL = 0x04,
};

#define DCE_CRTC_MASTER_EN        (1u << 0)
#define DCE_CRTC_STATUS_ACTIVE    (1u << 0)
#define DCE_CRTC_BLANK_EN         (1u << 0)
#define DCE_GRPH_ENABLE           (1u << 0)
#define DCE_GRPH_FMT_MASK         (3u << 1)
#define DCE_GRPH_FMT_XRGB8888     (0u << 1)
#define DCE_GRPH_FMT_XBGR8888     (1u << 1)
#define DCE_GRPH_UPDATE_PENDING   (1u << 0)
#define DCE_GRPH_UPDATE_CLEAR     (1u << 1)

typedef struct {
    const char *name;
    uint32_t crtc_base, crtc_stride;
    uint32_t grph_base, grph_stride;
    uint32_t guard_base;
} dce_regs_t;

/* Physical register values need hardware validation; see file header. */
static const dce_regs_t DCE_REGS[] = {
    /* DCE 6 (Southern Islands) */
    { "DCE6",  0x6E00u, 0x100u, 0x6800u, 0x100u, 0x0600u },
    /* DCE 8 (Sea Islands) */
    { "DCE8",  0x6C00u, 0x400u, 0x6800u, 0x400u, 0x0640u },
    /* DCE 10 (Volcanic Islands) */
    { "DCE10", 0x5E00u, 0x400u, 0x7E00u, 0x400u, 0x0400u },
    /* DCE 11 (Arctic Islands / Polaris) */
    { "DCE11", 0x5E00u, 0x400u, 0x7E00u, 0x400u, 0x0440u },
};

static const dce_regs_t *dce_regs_for(int ver) {
    switch (ver) {
    case 6:  return &DCE_REGS[0];
    case 8:  return &DCE_REGS[1];
    case 10: return &DCE_REGS[2];
    case 11: return &DCE_REGS[3];
    default: return NULL;
    }
}

typedef struct { uint32_t off, value; } dce_regsave_t;
#define DCE_MAX_SAVED 32
typedef struct {
    bool probed, active, failed;
    int ver;
    const dce_regs_t *regs;
    int crtc, plane;
    ms_display_t disp;
    int conn;
    ms_mode_t cur_mode;
    uint32_t surf_lo, surf_hi, pitch, format;
    uint32_t crtc_control, crtc_status, crtc_blank;
    uint32_t guard_clk, guard_pipe;
    dce_regsave_t saved[DCE_MAX_SAVED];
    int nsaved;
    char status[384];
    char why[96];
} dce_state_t;
static dce_state_t DCE;

static uint32_t dce_rd(uint32_t off) { return amdgpu_mmio_read(off); }
static void dce_wr(uint32_t off, uint32_t val) { amdgpu_mmio_write(off, val); }
static uint32_t dce_crtc_reg(int i, uint32_t rel) {
    return DCE.regs->crtc_base + (uint32_t)i * DCE.regs->crtc_stride + rel;
}
static uint32_t dce_grph_reg(int i, uint32_t rel) {
    return DCE.regs->grph_base + (uint32_t)i * DCE.regs->grph_stride + rel;
}
static void dce_set_status(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(DCE.status, sizeof DCE.status, fmt, ap);
    va_end(ap);
}
static void dce_save(uint32_t off) {
    for (int i = 0; i < DCE.nsaved; i++) if (DCE.saved[i].off == off) return;
    if (DCE.nsaved < DCE_MAX_SAVED) {
        DCE.saved[DCE.nsaved].off = off;
        DCE.saved[DCE.nsaved].value = dce_rd(off);
        DCE.nsaved++;
    }
}
static void dce_restore(void) {
    for (int i = DCE.nsaved - 1; i >= 0; i--)
        dce_wr(DCE.saved[i].off, DCE.saved[i].value);
    DCE.nsaved = 0;
}
static bool dce_wait_mask(uint32_t off, uint32_t mask, uint32_t want, uint32_t timeout_ms) {
    uint32_t start = timer_ticks(), polls = 0;
    for (;;) {
        uint32_t v = dce_rd(off);
        if (v == 0xFFFFFFFFu) return false;
        if ((v & mask) == want) return true;
        if ((uint32_t)(timer_ticks() - start) >= timeout_ms || ++polls >= 2000000u) return false;
        __asm__ volatile("pause" ::: "memory");
    }
}

static bool dce_read_timing(int crtc, ms_mode_t *m) {
    uint32_t ht = dce_rd(dce_crtc_reg(crtc, DCE_CRTC_H_TOTAL));
    uint32_t hb = dce_rd(dce_crtc_reg(crtc, DCE_CRTC_H_BLANK));
    uint32_t hs = dce_rd(dce_crtc_reg(crtc, DCE_CRTC_H_SYNC));
    uint32_t vt = dce_rd(dce_crtc_reg(crtc, DCE_CRTC_V_TOTAL));
    uint32_t vb = dce_rd(dce_crtc_reg(crtc, DCE_CRTC_V_BLANK));
    uint32_t vs = dce_rd(dce_crtc_reg(crtc, DCE_CRTC_V_SYNC));
    uint32_t sp = dce_rd(dce_crtc_reg(crtc, DCE_CRTC_SYNC_POL));
    if (ht == 0xFFFFFFFFu || hb == 0xFFFFFFFFu || hs == 0xFFFFFFFFu ||
        vt == 0xFFFFFFFFu || vb == 0xFFFFFFFFu || vs == 0xFFFFFFFFu || sp == 0xFFFFFFFFu)
        return false;
    memset(m, 0, sizeof *m);
    m->htotal = (uint16_t)((ht & 0xFFFFu) + 1u);
    m->hdisplay = (uint16_t)((hb & 0xFFFFu) + 1u);
    uint32_t hb_end = ((hb >> 16) & 0xFFFFu) + 1u;
    m->hsync_start = (uint16_t)((hs & 0xFFFFu) + 1u);
    m->hsync_end = (uint16_t)(((hs >> 16) & 0xFFFFu) + 1u);
    m->vtotal = (uint16_t)((vt & 0xFFFFu) + 1u);
    m->vdisplay = (uint16_t)((vb & 0xFFFFu) + 1u);
    uint32_t vb_end = ((vb >> 16) & 0xFFFFu) + 1u;
    m->vsync_start = (uint16_t)((vs & 0xFFFFu) + 1u);
    m->vsync_end = (uint16_t)(((vs >> 16) & 0xFFFFu) + 1u);
    if (!m->hdisplay || !m->vdisplay || hb_end != m->htotal || vb_end != m->vtotal)
        return false;
    m->hsync_pos = (sp & 1u) != 0;
    m->vsync_pos = (sp & 2u) != 0;
    ms_mode_t std;
    if (ms_mode_std(m->hdisplay, m->vdisplay, 60, &std) &&
        std.htotal == m->htotal && std.vtotal == m->vtotal) {
        m->pixel_clock_khz = std.pixel_clock_khz;
    } else {
        uint64_t pclk = ((uint64_t)m->htotal * m->vtotal * 60u + 500u) / 1000u;
        if (!pclk || pclk > 2000000u) return false;
        m->pixel_clock_khz = (uint32_t)pclk;
    }
    ms_mode_name(m);
    return ms_mode_valid(m, NULL, 0);
}

static bool dce_validate_fail(const char *fmt, ...) {
    char why[128];
    va_list ap; va_start(ap, fmt);
    vsnprintf(why, sizeof why, fmt, ap);
    va_end(ap);
    DCE.probed = false;
    DCE.failed = true;
    DCE.active = false;
    dce_set_status("validate: rejected: %s; read-only, physical validation not performed", why);
    klog("amdgpu: validate: rejected: %s; read-only, physical validation not performed", why);
    return false;
}

/* Read-only snapshot/plan report. Never writes MMIO. */
bool amdgpu_dce_validate(void) {
    if (!amdgpu_available())
        return dce_validate_fail("GPU not available");
    int ver = amdgpu_dce_version();
    const dce_regs_t *regs = dce_regs_for(ver);
    if (!regs)
        return dce_validate_fail("unsupported DCE version %d", ver);
    DCE.regs = regs;
    DCE.ver = ver;
    DCE.failed = false;
    DCE.why[0] = 0;

    uint32_t guard_clk = dce_rd(regs->guard_base + DCE_GUARD_CLK_CNTL);
    uint32_t guard_pipe = dce_rd(regs->guard_base + DCE_GUARD_PIPE_CNTL);
    if (guard_clk == 0xFFFFFFFFu || guard_pipe == 0xFFFFFFFFu)
        return dce_validate_fail("DCE guard registers unreadable");

    int active_crtc = -1, nactive_crtc = 0;
    uint32_t crtc_ctl_arr[4] = {0}, crtc_st_arr[4] = {0};
    for (int i = 0; i < 4; i++) {
        uint32_t ctl = dce_rd(dce_crtc_reg(i, DCE_CRTC_CONTROL));
        uint32_t st = dce_rd(dce_crtc_reg(i, DCE_CRTC_STATUS));
        uint32_t bk = dce_rd(dce_crtc_reg(i, DCE_CRTC_BLANK));
        if (ctl == 0xFFFFFFFFu || st == 0xFFFFFFFFu || bk == 0xFFFFFFFFu)
            return dce_validate_fail("CRTC %d registers unreadable", i);
        crtc_ctl_arr[i] = ctl; crtc_st_arr[i] = st;
        if (ctl & DCE_CRTC_MASTER_EN) { nactive_crtc++; if (active_crtc < 0) active_crtc = i; }
    }
    if (nactive_crtc != 1 || active_crtc < 0)
        return dce_validate_fail("expected one active CRTC, found %d", nactive_crtc);

    ms_mode_t cur;
    if (!dce_read_timing(active_crtc, &cur))
        return dce_validate_fail("CRTC %d timing is not a valid mode", active_crtc);

    int active_plane = -1, nactive_plane = 0;
    uint32_t pctl_arr[4] = {0}, pitch_arr[4] = {0}, slo_arr[4] = {0}, shi_arr[4] = {0};
    for (int i = 0; i < 4; i++) {
        uint32_t ctl = dce_rd(dce_grph_reg(i, DCE_GRPH_CONTROL));
        uint32_t pitch = dce_rd(dce_grph_reg(i, DCE_GRPH_PITCH));
        uint32_t slo = dce_rd(dce_grph_reg(i, DCE_GRPH_SURF_LO));
        uint32_t shi = dce_rd(dce_grph_reg(i, DCE_GRPH_SURF_HI));
        uint32_t off = dce_rd(dce_grph_reg(i, DCE_GRPH_OFFSET));
        uint32_t xs = dce_rd(dce_grph_reg(i, DCE_GRPH_X_START));
        uint32_t ys = dce_rd(dce_grph_reg(i, DCE_GRPH_Y_START));
        uint32_t xe = dce_rd(dce_grph_reg(i, DCE_GRPH_X_END));
        uint32_t ye = dce_rd(dce_grph_reg(i, DCE_GRPH_Y_END));
        uint32_t upd = dce_rd(dce_grph_reg(i, DCE_GRPH_UPDATE));
        if (ctl == 0xFFFFFFFFu || pitch == 0xFFFFFFFFu || slo == 0xFFFFFFFFu ||
            shi == 0xFFFFFFFFu || off == 0xFFFFFFFFu || xs == 0xFFFFFFFFu ||
            ys == 0xFFFFFFFFu || xe == 0xFFFFFFFFu || ye == 0xFFFFFFFFu || upd == 0xFFFFFFFFu)
            return dce_validate_fail("primary plane %d registers unreadable", i);
        pctl_arr[i] = ctl; pitch_arr[i] = pitch; slo_arr[i] = slo; shi_arr[i] = shi;
        if (ctl & DCE_GRPH_ENABLE) { nactive_plane++; if (active_plane < 0) active_plane = i; }
    }
    if (nactive_plane != 1 || active_plane < 0)
        return dce_validate_fail("expected one active primary plane, found %d", nactive_plane);
    if (active_plane != active_crtc)
        return dce_validate_fail("active plane %d does not match active CRTC %d",
                                 active_plane, active_crtc);

    uint8_t fmt;
    uint32_t fmtbits = pctl_arr[active_plane] & DCE_GRPH_FMT_MASK;
    if (fmtbits == DCE_GRPH_FMT_XRGB8888) fmt = MS_FMT_XRGB8888;
    else if (fmtbits == DCE_GRPH_FMT_XBGR8888) fmt = MS_FMT_XBGR8888;
    else return dce_validate_fail("unsupported primary plane pixel format %u", fmtbits >> 1);

    uint32_t surf = slo_arr[active_plane] & ~0xFFu;
    if (!surf) return dce_validate_fail("primary surface address is zero");
    uint32_t pitch = pitch_arr[active_plane];
    if (pitch < (uint32_t)cur.hdisplay * 4u)
        return dce_validate_fail("plane pitch %u smaller than mode", pitch);

    ms_display_t d;
    ms_display_init(&d, 1, 1, 0);
    int conn = ms_connector_add(&d, "DCE panel", ver >= 10 ? MS_CONN_EDP : MS_CONN_DP);
    if (conn < 0) return dce_validate_fail("cannot add connector");
    d.connectors[conn].connected = true;
    if (ms_connector_add_mode(&d, conn, &cur) < 0)
        return dce_validate_fail("cannot register current mode on connector");
    ms_crtc_t *cr = &d.crtcs[0];
    cr->enabled = true; cr->connector = conn; cr->mode = cur;
    cr->fb = surf; cr->fb_width = cur.hdisplay; cr->fb_height = cur.vdisplay;
    cr->fb_pitch = pitch; cr->format = fmt;
    ms_plane_t *pl = &d.planes[0];
    pl->enabled = true; pl->crtc = 0; pl->fb = surf;
    pl->src_x = 0; pl->src_y = 0; pl->src_w = cur.hdisplay; pl->src_h = cur.vdisplay;
    pl->dst_x = 0; pl->dst_y = 0; pl->dst_w = cur.hdisplay; pl->dst_h = cur.vdisplay;
    pl->format = fmt;

    char err[96] = "";
    ms_commit_t c;
    ms_plan_t plan;
    if (!ms_atomic_begin(&c, &d) ||
        !ms_atomic_validate(&c, &plan, err, sizeof err))
        return dce_validate_fail("generic atomic validation failed: %s",
                                 err[0] ? err : "invalid state");

    DCE.disp = d;
    DCE.conn = conn;
    DCE.crtc = active_crtc;
    DCE.plane = active_plane;
    DCE.cur_mode = cur;
    DCE.surf_lo = slo_arr[active_plane];
    DCE.surf_hi = shi_arr[active_plane];
    DCE.pitch = pitch;
    DCE.format = fmt;
    DCE.crtc_control = crtc_ctl_arr[active_crtc];
    DCE.crtc_status = crtc_st_arr[active_crtc];
    DCE.crtc_blank = dce_rd(dce_crtc_reg(active_crtc, DCE_CRTC_BLANK));
    DCE.guard_clk = guard_clk;
    DCE.guard_pipe = guard_pipe;
    DCE.probed = true;
    DCE.failed = false;
    DCE.why[0] = 0;

    const char *connname = ms_connector_name(d.connectors[conn].type);
    klog("amdgpu: validate: %s CRTC%d/plane%d %s mode=%s pclk=%u kHz surface=%08x%08x pitch=%u fmt=%s",
         regs->name, active_crtc, active_plane, connname, cur.name,
         cur.pixel_clock_khz, DCE.surf_hi, DCE.surf_lo, pitch,
         fmt == MS_FMT_XRGB8888 ? "XRGB8888" : "XBGR8888");
    klog("amdgpu: validate: timing HTOTAL=%08x HBLANK=%08x HSYNC=%08x VTOTAL=%08x VBLANK=%08x VSYNC=%08x SYNC_POL=%08x",
         dce_rd(dce_crtc_reg(active_crtc, DCE_CRTC_H_TOTAL)),
         dce_rd(dce_crtc_reg(active_crtc, DCE_CRTC_H_BLANK)),
         dce_rd(dce_crtc_reg(active_crtc, DCE_CRTC_H_SYNC)),
         dce_rd(dce_crtc_reg(active_crtc, DCE_CRTC_V_TOTAL)),
         dce_rd(dce_crtc_reg(active_crtc, DCE_CRTC_V_BLANK)),
         dce_rd(dce_crtc_reg(active_crtc, DCE_CRTC_V_SYNC)),
         dce_rd(dce_crtc_reg(active_crtc, DCE_CRTC_SYNC_POL)));
    klog("amdgpu: validate: CRTC_CONTROL=%08x CRTC_STATUS=%08x CRTC_BLANK=%08x plane CONTROL=%08x PITCH=%08x SURF=%08x/%08x UPDATE=%08x guards CLK=%08x PIPE=%08x",
         DCE.crtc_control, DCE.crtc_status, DCE.crtc_blank,
         pctl_arr[active_plane], pitch, slo_arr[active_plane], shi_arr[active_plane],
         dce_rd(dce_grph_reg(active_plane, DCE_GRPH_UPDATE)), guard_clk, guard_pipe);
    dce_set_status("validate: %s CRTC%d plane%d %s mode %s (pclk %u kHz), surface %08x%08x pitch %u; generic plan ok (any=%d); read-only, physical validation not performed",
                   regs->name, active_crtc, active_plane, connname, cur.name,
                   cur.pixel_clock_khz, DCE.surf_hi, surf, pitch, plan.any ? 1 : 0);
    klog("amdgpu: validate: status: generic atomic plan ok; %s; read-only, physical validation not performed",
         plan.any ? "changes pending" : "no changes");
    return true;
}

void gfx_refresh_framebuffer(void);

static uint8_t dce_fb_format(void) {
    if (fb_info.bpp != 32) return 0;
    if (fb_info.red_pos == 16 && fb_info.red_bits == 8 &&
        fb_info.green_pos == 8 && fb_info.green_bits == 8 &&
        fb_info.blue_pos == 0 && fb_info.blue_bits == 8) return MS_FMT_XRGB8888;
    if (fb_info.red_pos == 0 && fb_info.red_bits == 8 &&
        fb_info.green_pos == 8 && fb_info.green_bits == 8 &&
        fb_info.blue_pos == 16 && fb_info.blue_bits == 8) return MS_FMT_XBGR8888;
    return 0;
}

static bool dce_check(void *ctx, const ms_display_t *old_s, const ms_display_t *next,
                      const ms_plan_t *plan, char *err, size_t cap) {
    (void)ctx; (void)old_s; (void)plan;
    if (!next || next->ncrtcs < 1 || next->nplanes < 1) {
        snprintf(err, cap, "display topology has no CRTC/plane"); return false;
    }
    const ms_crtc_t *cr = &next->crtcs[0];
    if (!cr->enabled || cr->connector != DCE.conn) {
        snprintf(err, cap, "modeset requires CRTC 0 on the probed connector"); return false;
    }
    if (!DCE.probed || DCE.failed || !dce_regs_for(DCE.ver)) {
        snprintf(err, cap, "DCE state not probed"); return false;
    }
    const ms_mode_t *m = &cr->mode;
    if (fb_info.width != m->hdisplay || fb_info.height != m->vdisplay ||
        fb_info.pitch != (uint32_t)m->hdisplay * 4u) {
        snprintf(err, cap, "fb_info %ux%u pitch %u does not match mode %s (%ux%u pitch %u)",
                 fb_info.width, fb_info.height, fb_info.pitch, m->name,
                 m->hdisplay, m->vdisplay, (uint32_t)m->hdisplay * 4u);
        return false;
    }
    uint8_t fbf = dce_fb_format();
    if (!fbf || fbf != cr->format) {
        snprintf(err, cap, "fb_info format (rgb %u/%u/%u) does not match plane format %u",
                 fb_info.red_pos, fb_info.green_pos, fb_info.blue_pos, cr->format);
        return false;
    }
    if (cr->fb != (DCE.surf_lo & ~0xFFu) || !cr->fb) {
        snprintf(err, cap, "primary surface base %08x is not the existing surface %08x",
                 cr->fb, DCE.surf_lo & ~0xFFu);
        return false;
    }
    return true;
}

static bool dce_commit(void *ctx, const ms_display_t *old_s, const ms_display_t *next,
                       const ms_plan_t *plan, char *err, size_t cap) {
    (void)ctx; (void)old_s; (void)plan;
    const ms_crtc_t *cr = &next->crtcs[0];
    const ms_mode_t *m = &cr->mode;
    int ci = DCE.crtc, pi = DCE.plane;
    uint32_t r_crtc_ctl = dce_crtc_reg(ci, DCE_CRTC_CONTROL);
    uint32_t r_crtc_st  = dce_crtc_reg(ci, DCE_CRTC_STATUS);
    uint32_t r_crtc_bk  = dce_crtc_reg(ci, DCE_CRTC_BLANK);
    uint32_t r_htot     = dce_crtc_reg(ci, DCE_CRTC_H_TOTAL);
    uint32_t r_hblk     = dce_crtc_reg(ci, DCE_CRTC_H_BLANK);
    uint32_t r_hsync    = dce_crtc_reg(ci, DCE_CRTC_H_SYNC);
    uint32_t r_vtot     = dce_crtc_reg(ci, DCE_CRTC_V_TOTAL);
    uint32_t r_vblk     = dce_crtc_reg(ci, DCE_CRTC_V_BLANK);
    uint32_t r_vsync    = dce_crtc_reg(ci, DCE_CRTC_V_SYNC);
    uint32_t r_spol     = dce_crtc_reg(ci, DCE_CRTC_SYNC_POL);
    uint32_t r_pctl     = dce_grph_reg(pi, DCE_GRPH_CONTROL);
    uint32_t r_ppitch   = dce_grph_reg(pi, DCE_GRPH_PITCH);
    uint32_t r_pslo     = dce_grph_reg(pi, DCE_GRPH_SURF_LO);
    uint32_t r_pshi     = dce_grph_reg(pi, DCE_GRPH_SURF_HI);
    uint32_t r_poff     = dce_grph_reg(pi, DCE_GRPH_OFFSET);
    uint32_t r_pxs      = dce_grph_reg(pi, DCE_GRPH_X_START);
    uint32_t r_pys      = dce_grph_reg(pi, DCE_GRPH_Y_START);
    uint32_t r_pxe      = dce_grph_reg(pi, DCE_GRPH_X_END);
    uint32_t r_pye      = dce_grph_reg(pi, DCE_GRPH_Y_END);
    uint32_t r_pupd     = dce_grph_reg(pi, DCE_GRPH_UPDATE);

    DCE.nsaved = 0;
    uint32_t crtc_ctl_old = dce_rd(r_crtc_ctl);
    uint32_t crtc_bk_old = dce_rd(r_crtc_bk);
    uint32_t spol_old = dce_rd(r_spol);
    uint32_t pctl_old = dce_rd(r_pctl);
    dce_save(r_crtc_ctl); dce_save(r_crtc_bk); dce_save(r_spol);
    dce_save(r_htot); dce_save(r_hblk); dce_save(r_hsync);
    dce_save(r_vtot); dce_save(r_vblk); dce_save(r_vsync);
    dce_save(r_pctl); dce_save(r_ppitch); dce_save(r_pslo); dce_save(r_pshi);
    dce_save(r_poff); dce_save(r_pxs); dce_save(r_pys); dce_save(r_pxe);
    dce_save(r_pye); dce_save(r_pupd);

    /* Safe disable order: primary plane, blank, CRTC master enable. */
    dce_wr(r_pctl, pctl_old & ~DCE_GRPH_ENABLE);
    dce_wr(r_crtc_bk, crtc_bk_old | DCE_CRTC_BLANK_EN);
    dce_wr(r_crtc_ctl, crtc_ctl_old & ~DCE_CRTC_MASTER_EN);
    if (!dce_wait_mask(r_crtc_st, DCE_CRTC_STATUS_ACTIVE, 0, 50)) {
        uint32_t st = dce_rd(r_crtc_st);
        dce_restore();
        snprintf(err, cap, "CRTC%d did not disable (CRTC_STATUS=%08x)", ci, st);
        return false;
    }

    uint32_t htot = (uint32_t)m->htotal - 1u;
    uint32_t hdisp = (uint32_t)m->hdisplay - 1u;
    uint32_t hs0 = (uint32_t)m->hsync_start - 1u;
    uint32_t hs1 = (uint32_t)m->hsync_end - 1u;
    uint32_t vtot = (uint32_t)m->vtotal - 1u;
    uint32_t vdisp = (uint32_t)m->vdisplay - 1u;
    uint32_t vs0 = (uint32_t)m->vsync_start - 1u;
    uint32_t vs1 = (uint32_t)m->vsync_end - 1u;
    dce_wr(r_htot, htot & 0xFFFFu);
    dce_wr(r_hblk, (hdisp & 0xFFFFu) | ((htot & 0xFFFFu) << 16));
    dce_wr(r_hsync, (hs0 & 0xFFFFu) | ((hs1 & 0xFFFFu) << 16));
    dce_wr(r_vtot, vtot & 0xFFFFu);
    dce_wr(r_vblk, (vdisp & 0xFFFFu) | ((vtot & 0xFFFFu) << 16));
    dce_wr(r_vsync, (vs0 & 0xFFFFu) | ((vs1 & 0xFFFFu) << 16));
    uint32_t spol = spol_old & ~3u;
    if (m->hsync_pos) spol |= 1u;
    if (m->vsync_pos) spol |= 2u;
    dce_wr(r_spol, spol);

    uint32_t pctl = pctl_old & ~(DCE_GRPH_ENABLE | DCE_GRPH_FMT_MASK);
    pctl |= cr->format == MS_FMT_XBGR8888 ? DCE_GRPH_FMT_XBGR8888 : DCE_GRPH_FMT_XRGB8888;
    dce_wr(r_ppitch, cr->fb_pitch);
    dce_wr(r_pslo, cr->fb);
    dce_wr(r_pshi, DCE.surf_hi);
    dce_wr(r_poff, 0);
    dce_wr(r_pxs, 0);
    dce_wr(r_pys, 0);
    dce_wr(r_pxe, (uint32_t)m->hdisplay - 1u);
    dce_wr(r_pye, (uint32_t)m->vdisplay - 1u);
    dce_wr(r_pctl, pctl);

    /* Enable CRTC first, then the primary plane, then latch the update. */
    dce_wr(r_crtc_bk, crtc_bk_old & ~DCE_CRTC_BLANK_EN);
    dce_wr(r_crtc_ctl, crtc_ctl_old | DCE_CRTC_MASTER_EN);
    if (!dce_wait_mask(r_crtc_st, DCE_CRTC_STATUS_ACTIVE, DCE_CRTC_STATUS_ACTIVE, 50)) {
        uint32_t st = dce_rd(r_crtc_st);
        dce_restore();
        snprintf(err, cap, "CRTC%d did not enable (CRTC_STATUS=%08x)", ci, st);
        return false;
    }
    dce_wr(r_pctl, pctl | DCE_GRPH_ENABLE);
    dce_wr(r_pupd, DCE_GRPH_UPDATE_CLEAR);
    if (!dce_wait_mask(r_pupd, DCE_GRPH_UPDATE_PENDING, 0, 100)) {
        uint32_t upd = dce_rd(r_pupd);
        dce_restore();
        snprintf(err, cap, "plane%d did not latch surface (GRPH_UPDATE=%08x)", pi, upd);
        return false;
    }
    uint32_t rb_crtc = dce_rd(r_crtc_ctl), rb_pctl = dce_rd(r_pctl);
    uint32_t rb_pitch = dce_rd(r_ppitch), rb_surf = dce_rd(r_pslo);
    if (!(rb_crtc & DCE_CRTC_MASTER_EN) || !(rb_pctl & DCE_GRPH_ENABLE) ||
        rb_pitch != cr->fb_pitch || rb_surf != cr->fb) {
        dce_restore();
        snprintf(err, cap, "register readback mismatch (CRTC_CONTROL=%08x plane=%08x pitch=%08x surf=%08x)",
                 rb_crtc, rb_pctl, rb_pitch, rb_surf);
        return false;
    }
    return true;
}

static void dce_rollback(void *ctx, const ms_display_t *old_s) {
    (void)ctx; (void)old_s;
    if (DCE.nsaved) dce_restore();
}
static ms_ops_t dce_ops = { NULL, dce_check, dce_commit, dce_rollback };

bool amdgpu_dce_apply(void) {
    if (!DCE.probed || DCE.failed) {
        if (!amdgpu_dce_validate()) return false;
    }
    char err[128] = "unknown error";
    ms_commit_t c;
    ms_plan_t plan;
    uint32_t surf = DCE.disp.crtcs[0].fb;
    bool ok = ms_atomic_begin(&c, &DCE.disp) &&
              ms_atomic_set_mode(&c, 0, DCE.conn, &DCE.cur_mode, surf,
                                 DCE.format, err, sizeof err) &&
              ms_atomic_commit(&c, &DCE.disp, &dce_ops, &plan, err, sizeof err);
    if (!ok) {
        DCE.failed = true;
        dce_set_status("apply: commit failed on %s CRTC%d/plane%d mode %s: %s; snapshot restored",
                       DCE.regs ? DCE.regs->name : "DCE", DCE.crtc, DCE.plane,
                       DCE.cur_mode.name, err);
        klog("amdgpu: apply: failed on %s CRTC%d/plane%d mode %s (pclk %u kHz): %s; snapshot restored",
             DCE.regs ? DCE.regs->name : "DCE", DCE.crtc, DCE.plane,
             DCE.cur_mode.name, DCE.cur_mode.pixel_clock_khz, err);
        return false;
    }
    DCE.active = true;
    DCE.failed = false;
    DCE.why[0] = 0;
    gfx_refresh_framebuffer();
    uint32_t st = dce_rd(dce_crtc_reg(DCE.crtc, DCE_CRTC_STATUS));
    dce_set_status("apply: %s CRTC%d/plane%d mode %s (pclk %u kHz, %ux%u total %ux%u) CRTC_STATUS=%08x; active",
                   DCE.regs->name, DCE.crtc, DCE.plane, DCE.cur_mode.name,
                   DCE.cur_mode.pixel_clock_khz, DCE.cur_mode.hdisplay, DCE.cur_mode.vdisplay,
                   DCE.cur_mode.htotal, DCE.cur_mode.vtotal, st);
    klog("amdgpu: apply: %s CRTC%d/plane%d mode %s pclk %u kHz htotal %u vtotal %u surface %08x pitch %u; CRTC_STATUS=%08x; active",
         DCE.regs->name, DCE.crtc, DCE.plane, DCE.cur_mode.name,
         DCE.cur_mode.pixel_clock_khz, DCE.cur_mode.htotal, DCE.cur_mode.vtotal,
         surf, DCE.disp.crtcs[0].fb_pitch, st);
    return true;
}

bool amdgpu_dce_active(void) { return DCE.active; }

const char *amdgpu_dce_status(void) {
    return DCE.status[0] ? DCE.status : "amdgpu: dce: not validated";
}

void amdgpu_dce_diagnostics(char *out, size_t cap) {
    if (!out || !cap) return;
    snprintf(out, cap,
             "AMD DCE: %s\n"
             "AMD DCE state: version=%d crtc=%d plane=%d active=%d probed=%d surface=%08x/%08x pitch=%u format=%u saved=%d\n",
             amdgpu_dce_status(), DCE.ver, DCE.crtc, DCE.plane,
             DCE.active ? 1 : 0, DCE.probed ? 1 : 0,
             DCE.surf_hi, DCE.surf_lo, DCE.pitch, DCE.format, DCE.nsaved);
}
