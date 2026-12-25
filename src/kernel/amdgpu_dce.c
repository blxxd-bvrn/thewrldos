/* AMD GCN DCE display/modeset stage (DCE 6/8/10/11 = GCN1..GCN4, minus the
 * probe-only DCE12/Vega IDs in amdgpu.c).
 *
 * Register offsets, bit fields and programming sequence follow the public
 * AMD DCE6/DCE8/DCE10/DCE11 register headers and Linux amdgpu/display code
 * (dce_v*_0.c, dce110_timing_generator.c, dce_mem_input.c).  The modeset is
 * deliberately narrow and opt-in: it validates the single active CRTC/primary
 * plane firmware left running, then re-commits that same mode and surface with
 * snapshot/rollback.  Full PLL/DDI/link training, connector/DDC handling and
 * arbitrary resolution changes remain unimplemented.  DCE12 and unknown
 * versions are rejected.  Host tests exercise the sequencing with mocked MMIO
 * only; physical validation pending. */
#include "kernel.h"
#include "modeset.h"
#include "amdgpu_internal.h"

/* Register bases for CRTC0 / DCP0.  A per-CRTC offset selects CRTC/DCP N and
 * applies to the CRTC, DCP (primary graphics plane) and LB desktop registers
 * because the DCE layout aligns all three register groups per pipe. */
enum {
    DCE_CRTC_H_TOTAL              = 0x1B80,
    DCE_CRTC_H_BLANK_START_END    = 0x1B81,
    DCE_CRTC_H_SYNC_A             = 0x1B82,
    DCE_CRTC_H_SYNC_A_CNTL        = 0x1B83,
    DCE_CRTC_V_TOTAL              = 0x1B87,
    DCE_CRTC_V_TOTAL_MIN          = 0x1B88,
    DCE_CRTC_V_TOTAL_MAX          = 0x1B89,
    DCE_CRTC_V_BLANK_START_END    = 0x1B8D,
    DCE_CRTC_V_SYNC_A             = 0x1B8E,
    DCE_CRTC_V_SYNC_A_CNTL        = 0x1B8F,
    DCE_CRTC_CONTROL              = 0x1B9C,
    DCE_CRTC_BLANK_CONTROL        = 0x1B9D,
    DCE_CRTC_STATUS               = 0x1BA3,
    DCE_CRTC_STATUS_FRAME_COUNT   = 0x1BA6,
    DCE_CRTC_STATUS_HV_COUNT      = 0x1BA8,
    DCE_CRTC_UPDATE_LOCK          = 0x1BB5,
    DCE_MASTER_UPDATE_MODE        = 0x1BBE,
    DCE_VIEWPORT_START            = 0x1B5C,
    DCE_VIEWPORT_SIZE             = 0x1B5D,

    DCE_GRPH_ENABLE               = 0x1A00,
    DCE_GRPH_CONTROL              = 0x1A01,
    DCE_GRPH_LUT_10BIT_BYPASS     = 0x1A02,
    DCE_GRPH_SWAP_CNTL            = 0x1A03,
    DCE_GRPH_PRIMARY_SURFACE_ADDR = 0x1A04,
    DCE_GRPH_SECONDARY_SURFACE_ADDR = 0x1A05,
    DCE_GRPH_PITCH                = 0x1A06,
    DCE_GRPH_PRIMARY_SURFACE_ADDR_HI = 0x1A07,
    DCE_GRPH_SECONDARY_SURFACE_ADDR_HI = 0x1A08,
    DCE_GRPH_SURFACE_OFFSET_X     = 0x1A09,
    DCE_GRPH_SURFACE_OFFSET_Y     = 0x1A0A,
    DCE_GRPH_X_START              = 0x1A0B,
    DCE_GRPH_Y_START              = 0x1A0C,
    DCE_GRPH_X_END                = 0x1A0D,
    DCE_GRPH_Y_END                = 0x1A0E,
    DCE_GRPH_UPDATE               = 0x1A11,
    DCE_GRPH_FLIP_CONTROL         = 0x1A12,
    DCE_GRPH_SURFACE_INUSE        = 0x1A13,
    DCE_GRPH_SURFACE_HIGH_INUSE   = 0x1A18,

    DCE_DESKTOP_HEIGHT_6          = 0x1AC1,
    DCE_DESKTOP_HEIGHT            = 0x1AC3,
};

#define DCE_NUM_PIPES             6
#define DCE_MAX_SAVED             48

#define DCE_CRTC_MASTER_EN        (1u << 0)
#define DCE_CRTC_BLANK_DATA_EN    (1u << 8)
#define DCE_CRTC_UPDATE_LOCK_BIT  (1u << 0)
#define DCE_GRPH_ENABLE_BIT       (1u << 0)
#define DCE_GRPH_DEPTH_32BPP      (2u << 0)
#define DCE_GRPH_FMT_ARGB8888     (0u << 8)
#define DCE_GRPH_SWAP_XBGR        ((2u << 4) | (2u << 8)) /* RED<-B, BLUE<-R */
#define DCE_GRPH_SWAP_MASK        (0x30u | 0xC0u | 0x300u | 0xC00u)
#define DCE_GRPH_UPDATE_PENDING   (1u << 2)
#define DCE_GRPH_UPDATE_LOCK      (1u << 16)
#define DCE_SURF_ADDR_MASK        0xFFFFFF00u

/* Per-generation pipe offsets (relative to CRTC0/DCP0). */
static const uint32_t DCE_PIPE_OFFSETS_6_8[DCE_NUM_PIPES] = {
    0x0000u, 0x0300u, 0x2600u, 0x2900u, 0x2C00u, 0x2F00u
};
static const uint32_t DCE_PIPE_OFFSETS_10_11[DCE_NUM_PIPES] = {
    0x0000u, 0x0200u, 0x0400u, 0x2600u, 0x2800u, 0x2A00u
};

typedef struct {
    const char *name;
    const uint32_t *pipe_offsets;
    uint32_t timing_mask;          /* 13-bit DCE6/8, 14-bit DCE10/11 */
    uint32_t desktop_height_base;  /* 0x1AC1 on DCE6, 0x1AC3 later */
} dce_regs_t;

static const dce_regs_t DCE_REGS[] = {
    { "DCE6",  DCE_PIPE_OFFSETS_6_8,   0x1FFFu, DCE_DESKTOP_HEIGHT_6 },
    { "DCE8",  DCE_PIPE_OFFSETS_6_8,   0x1FFFu, DCE_DESKTOP_HEIGHT   },
    { "DCE10", DCE_PIPE_OFFSETS_10_11, 0x3FFFu, DCE_DESKTOP_HEIGHT   },
    { "DCE11", DCE_PIPE_OFFSETS_10_11, 0x3FFFu, DCE_DESKTOP_HEIGHT   },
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
typedef struct {
    bool probed, active, failed;
    int ver;
    const dce_regs_t *regs;
    int crtc, plane;
    ms_display_t disp;
    int conn;
    ms_mode_t cur_mode;
    uint64_t surf_addr;
    uint32_t surf_lo, surf_hi, pitch, format;
    uint32_t crtc_control, crtc_status, crtc_blank;
    dce_regsave_t saved[DCE_MAX_SAVED];
    int nsaved;
    char status[384];
    char why[96];
} dce_state_t;
static dce_state_t DCE;

/* DCE register constants above are AMD "mm" dword indices; BAR5 MMIO uses
 * byte offsets, so every access multiplies by four. */
static uint32_t dce_rd(uint32_t off) { return amdgpu_mmio_read(off * 4u); }
static void dce_wr(uint32_t off, uint32_t val) { amdgpu_mmio_write(off * 4u, val); }
static uint32_t dce_crtc_reg(int i, uint32_t base) {
    return base + DCE.regs->pipe_offsets[i];
}
static uint32_t dce_dcp_reg(int i, uint32_t base) {
    return base + DCE.regs->pipe_offsets[i];
}
static uint32_t dce_desktop_reg(int i) {
    return DCE.regs->desktop_height_base + DCE.regs->pipe_offsets[i];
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

/* Decode the active CRTC's timing registers using the real DCE layout:
 * H/V_TOTAL store total - 1; H/V_BLANK_START_END carry the wrap-around blank
 * counters; sync polarity is 0=positive/high, 1=negative/low. */
static bool dce_read_timing(int crtc, ms_mode_t *m) {
    uint32_t ht = dce_rd(dce_crtc_reg(crtc, DCE_CRTC_H_TOTAL));
    uint32_t hb = dce_rd(dce_crtc_reg(crtc, DCE_CRTC_H_BLANK_START_END));
    uint32_t hs = dce_rd(dce_crtc_reg(crtc, DCE_CRTC_H_SYNC_A));
    uint32_t hc = dce_rd(dce_crtc_reg(crtc, DCE_CRTC_H_SYNC_A_CNTL));
    uint32_t vt = dce_rd(dce_crtc_reg(crtc, DCE_CRTC_V_TOTAL));
    uint32_t vb = dce_rd(dce_crtc_reg(crtc, DCE_CRTC_V_BLANK_START_END));
    uint32_t vs = dce_rd(dce_crtc_reg(crtc, DCE_CRTC_V_SYNC_A));
    uint32_t vc = dce_rd(dce_crtc_reg(crtc, DCE_CRTC_V_SYNC_A_CNTL));
    if (ht == 0xFFFFFFFFu || hb == 0xFFFFFFFFu || hs == 0xFFFFFFFFu ||
        hc == 0xFFFFFFFFu || vt == 0xFFFFFFFFu || vb == 0xFFFFFFFFu ||
        vs == 0xFFFFFFFFu || vc == 0xFFFFFFFFu)
        return false;

    uint32_t mask = DCE.regs->timing_mask;
    uint32_t htotal = (ht & mask) + 1u;
    uint32_t vtotal = (vt & mask) + 1u;
    uint32_t hblank_start = hb & mask;
    uint32_t hblank_end = (hb >> 16) & mask;
    uint32_t vblank_start = vb & mask;
    uint32_t vblank_end = (vb >> 16) & mask;
    if (!htotal || !vtotal) return false;
    if (hblank_start <= hblank_end || hblank_start > htotal) return false;
    if (vblank_start <= vblank_end || vblank_start > vtotal) return false;
    uint32_t hdisplay = hblank_start - hblank_end;
    uint32_t vdisplay = vblank_start - vblank_end;
    /* CRTC_H/V_SYNC_A carry the pulse relative to the start of the wrapped
     * blank region (start=0, end=sync width on hardware programmed by the
     * firmware/BIOS); derive hsync_start/vsync_start from blanking. */
    uint32_t hsync_width = (hs >> 16) & mask;
    uint32_t vsync_width = (vs >> 16) & mask;
    if (!hdisplay || !vdisplay || !hsync_width || !vsync_width) return false;
    uint32_t hsync_start = htotal - hblank_end;
    uint32_t vsync_start = vtotal - vblank_end;
    uint32_t hsync_end = hsync_start + hsync_width;
    uint32_t vsync_end = vsync_start + vsync_width;
    if (hsync_end <= hsync_start || hsync_end > htotal ||
        vsync_end <= vsync_start || vsync_end > vtotal ||
        hsync_start < hdisplay || vsync_start < vdisplay)
        return false;

    memset(m, 0, sizeof *m);
    m->htotal = (uint16_t)htotal;
    m->hdisplay = (uint16_t)hdisplay;
    m->hsync_start = (uint16_t)hsync_start;
    m->hsync_end = (uint16_t)hsync_end;
    m->vtotal = (uint16_t)vtotal;
    m->vdisplay = (uint16_t)vdisplay;
    m->vsync_start = (uint16_t)vsync_start;
    m->vsync_end = (uint16_t)vsync_end;
    m->hsync_pos = (hc & 1u) == 0u;
    m->vsync_pos = (vc & 1u) == 0u;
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

/* Decode a DCE primary-plane format control/swap pair. */
static bool dce_decode_plane_format(uint32_t ctl, uint32_t swap, uint8_t *fmt) {
    uint32_t depth = ctl & 3u;
    uint32_t form = (ctl >> 8) & 7u;
    if (depth != 2u || form != 0u) return false;       /* 32bpp ARGB8888 */
    if (swap & 3u) return false;                        /* big-endian swap */
    uint32_t cross = swap & DCE_GRPH_SWAP_MASK;
    if (cross == 0u) { *fmt = MS_FMT_XRGB8888; return true; }
    if (cross == DCE_GRPH_SWAP_XBGR) { *fmt = MS_FMT_XBGR8888; return true; }
    return false;
}

/* Read-only scanout geometry helper used by the VRAM allocator to reserve the
 * active firmware framebuffer.  Does not write MMIO and works even before the
 * full DCE stage has been validated. */
bool amdgpu_dce_scanout_info(uint64_t *addr, uint32_t *pitch_px,
                             uint32_t *width, uint32_t *height) {
    if (!amdgpu_available()) return false;
    int ver = amdgpu_dce_version();
    const dce_regs_t *regs = dce_regs_for(ver);
    if (!regs) return false;
    const dce_regs_t *old_regs = DCE.regs;
    DCE.regs = regs;
    bool found = false;
    for (int i = 0; i < DCE_NUM_PIPES && !found; i++) {
        uint32_t ctl = dce_rd(dce_crtc_reg(i, DCE_CRTC_CONTROL));
        uint32_t en = dce_rd(dce_dcp_reg(i, DCE_GRPH_ENABLE));
        uint32_t gctl = dce_rd(dce_dcp_reg(i, DCE_GRPH_CONTROL));
        uint32_t swap = dce_rd(dce_dcp_reg(i, DCE_GRPH_SWAP_CNTL));
        uint32_t lo = dce_rd(dce_dcp_reg(i, DCE_GRPH_PRIMARY_SURFACE_ADDR));
        uint32_t hi = dce_rd(dce_dcp_reg(i, DCE_GRPH_PRIMARY_SURFACE_ADDR_HI));
        uint32_t pitch = dce_rd(dce_dcp_reg(i, DCE_GRPH_PITCH));
        uint32_t xend = dce_rd(dce_dcp_reg(i, DCE_GRPH_X_END));
        uint32_t yend = dce_rd(dce_dcp_reg(i, DCE_GRPH_Y_END));
        if (ctl == 0xFFFFFFFFu || en == 0xFFFFFFFFu || gctl == 0xFFFFFFFFu ||
            swap == 0xFFFFFFFFu || lo == 0xFFFFFFFFu || hi == 0xFFFFFFFFu ||
            pitch == 0xFFFFFFFFu || xend == 0xFFFFFFFFu || yend == 0xFFFFFFFFu)
            break;
        uint8_t fmt;
        if (!(ctl & DCE_CRTC_MASTER_EN) || !(en & DCE_GRPH_ENABLE_BIT) ||
            !dce_decode_plane_format(gctl, swap, &fmt))
            continue;
        uint64_t surf = ((uint64_t)hi << 32) | (lo & DCE_SURF_ADDR_MASK);
        if (!surf) continue;
        if (addr) *addr = surf;
        if (pitch_px) *pitch_px = pitch & 0x7FFFu;
        if (width) *width = xend & 0x3FFFu;
        if (height) *height = yend & 0x3FFFu;
        found = true;
    }
    DCE.regs = old_regs;
    return found;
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

    int active_crtc = -1, nactive_crtc = 0;
    uint32_t crtc_ctl_arr[DCE_NUM_PIPES] = {0}, crtc_st_arr[DCE_NUM_PIPES] = {0};
    for (int i = 0; i < DCE_NUM_PIPES; i++) {
        uint32_t ctl = dce_rd(dce_crtc_reg(i, DCE_CRTC_CONTROL));
        uint32_t st = dce_rd(dce_crtc_reg(i, DCE_CRTC_STATUS));
        uint32_t hv = dce_rd(dce_crtc_reg(i, DCE_CRTC_STATUS_HV_COUNT));
        if (ctl == 0xFFFFFFFFu || st == 0xFFFFFFFFu || hv == 0xFFFFFFFFu)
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
    uint32_t pctl_arr[DCE_NUM_PIPES] = {0}, pitch_arr[DCE_NUM_PIPES] = {0};
    uint32_t slo_arr[DCE_NUM_PIPES] = {0}, shi_arr[DCE_NUM_PIPES] = {0};
    uint32_t swap_arr[DCE_NUM_PIPES] = {0};
    for (int i = 0; i < DCE_NUM_PIPES; i++) {
        uint32_t en = dce_rd(dce_dcp_reg(i, DCE_GRPH_ENABLE));
        uint32_t ctl = dce_rd(dce_dcp_reg(i, DCE_GRPH_CONTROL));
        uint32_t swap = dce_rd(dce_dcp_reg(i, DCE_GRPH_SWAP_CNTL));
        uint32_t pitch = dce_rd(dce_dcp_reg(i, DCE_GRPH_PITCH));
        uint32_t slo = dce_rd(dce_dcp_reg(i, DCE_GRPH_PRIMARY_SURFACE_ADDR));
        uint32_t shi = dce_rd(dce_dcp_reg(i, DCE_GRPH_PRIMARY_SURFACE_ADDR_HI));
        uint32_t ox = dce_rd(dce_dcp_reg(i, DCE_GRPH_SURFACE_OFFSET_X));
        uint32_t oy = dce_rd(dce_dcp_reg(i, DCE_GRPH_SURFACE_OFFSET_Y));
        uint32_t xs = dce_rd(dce_dcp_reg(i, DCE_GRPH_X_START));
        uint32_t ys = dce_rd(dce_dcp_reg(i, DCE_GRPH_Y_START));
        uint32_t xe = dce_rd(dce_dcp_reg(i, DCE_GRPH_X_END));
        uint32_t ye = dce_rd(dce_dcp_reg(i, DCE_GRPH_Y_END));
        uint32_t upd = dce_rd(dce_dcp_reg(i, DCE_GRPH_UPDATE));
        if (en == 0xFFFFFFFFu || ctl == 0xFFFFFFFFu || swap == 0xFFFFFFFFu ||
            pitch == 0xFFFFFFFFu || slo == 0xFFFFFFFFu || shi == 0xFFFFFFFFu ||
            ox == 0xFFFFFFFFu || oy == 0xFFFFFFFFu || xs == 0xFFFFFFFFu ||
            ys == 0xFFFFFFFFu || xe == 0xFFFFFFFFu || ye == 0xFFFFFFFFu ||
            upd == 0xFFFFFFFFu)
            return dce_validate_fail("primary plane %d registers unreadable", i);
        pctl_arr[i] = ctl; pitch_arr[i] = pitch; slo_arr[i] = slo; shi_arr[i] = shi;
        swap_arr[i] = swap;
        if (en & DCE_GRPH_ENABLE_BIT) { nactive_plane++; if (active_plane < 0) active_plane = i; }
    }
    if (nactive_plane != 1 || active_plane < 0)
        return dce_validate_fail("expected one active primary plane, found %d", nactive_plane);
    if (active_plane != active_crtc)
        return dce_validate_fail("active plane %d does not match active CRTC %d",
                                 active_plane, active_crtc);

    uint8_t fmt;
    if (!dce_decode_plane_format(pctl_arr[active_plane], swap_arr[active_plane], &fmt))
        return dce_validate_fail("unsupported primary plane format/swap %08x/%08x",
                                 pctl_arr[active_plane], swap_arr[active_plane]);

    uint64_t surf = ((uint64_t)shi_arr[active_plane] << 32) |
                    (slo_arr[active_plane] & DCE_SURF_ADDR_MASK);
    if (!surf) return dce_validate_fail("primary surface address is zero");
    uint32_t pitch_px = pitch_arr[active_plane] & 0x7FFFu;
    if (pitch_px < cur.hdisplay)
        return dce_validate_fail("plane pitch %u pixels smaller than mode %u",
                                 pitch_px, cur.hdisplay);

    uint32_t ox = dce_rd(dce_dcp_reg(active_plane, DCE_GRPH_SURFACE_OFFSET_X));
    uint32_t oy = dce_rd(dce_dcp_reg(active_plane, DCE_GRPH_SURFACE_OFFSET_Y));
    uint32_t xs = dce_rd(dce_dcp_reg(active_plane, DCE_GRPH_X_START));
    uint32_t ys = dce_rd(dce_dcp_reg(active_plane, DCE_GRPH_Y_START));
    uint32_t xe = dce_rd(dce_dcp_reg(active_plane, DCE_GRPH_X_END));
    uint32_t ye = dce_rd(dce_dcp_reg(active_plane, DCE_GRPH_Y_END));
    if (ox || oy || xs || ys || xe != cur.hdisplay || ye != cur.vdisplay)
        return dce_validate_fail("primary plane panning/scaling not supported (%u,%u %u..%u %u..%u)",
                                 ox, oy, xs, xe, ys, ye);

    ms_display_t d;
    ms_display_init(&d, 1, 1, 0);
    int conn = ms_connector_add(&d, "DCE panel", ver >= 10 ? MS_CONN_EDP : MS_CONN_DP);
    if (conn < 0) return dce_validate_fail("cannot add connector");
    d.connectors[conn].connected = true;
    if (ms_connector_add_mode(&d, conn, &cur) < 0)
        return dce_validate_fail("cannot register current mode on connector");
    ms_crtc_t *cr = &d.crtcs[0];
    cr->enabled = true; cr->connector = conn; cr->mode = cur;
    cr->fb = (uint32_t)surf; cr->fb_width = cur.hdisplay; cr->fb_height = cur.vdisplay;
    cr->fb_pitch = pitch_px * 4u; cr->format = fmt;
    ms_plane_t *pl = &d.planes[0];
    pl->enabled = true; pl->crtc = 0; pl->fb = (uint32_t)surf;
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
    DCE.surf_addr = surf;
    DCE.surf_lo = slo_arr[active_plane];
    DCE.surf_hi = shi_arr[active_plane];
    DCE.pitch = pitch_px * 4u;
    DCE.format = fmt;
    DCE.crtc_control = crtc_ctl_arr[active_crtc];
    DCE.crtc_status = crtc_st_arr[active_crtc];
    DCE.crtc_blank = dce_rd(dce_crtc_reg(active_crtc, DCE_CRTC_BLANK_CONTROL));
    DCE.probed = true;
    DCE.failed = false;
    DCE.why[0] = 0;

    const char *connname = ms_connector_name(d.connectors[conn].type);
    klog("amdgpu: validate: %s CRTC%d/plane%d %s mode=%s pclk=%u kHz surface=%08x%08x pitch=%u px fmt=%s",
         regs->name, active_crtc, active_plane, connname, cur.name,
         cur.pixel_clock_khz, (uint32_t)(surf >> 32), (uint32_t)surf, pitch_px,
         fmt == MS_FMT_XRGB8888 ? "XRGB8888" : "XBGR8888");
    klog("amdgpu: validate: timing H_TOTAL=%08x H_BLANK=%08x H_SYNC_A=%08x H_CNTL=%08x V_TOTAL=%08x V_BLANK=%08x V_SYNC_A=%08x V_CNTL=%08x",
         dce_rd(dce_crtc_reg(active_crtc, DCE_CRTC_H_TOTAL)),
         dce_rd(dce_crtc_reg(active_crtc, DCE_CRTC_H_BLANK_START_END)),
         dce_rd(dce_crtc_reg(active_crtc, DCE_CRTC_H_SYNC_A)),
         dce_rd(dce_crtc_reg(active_crtc, DCE_CRTC_H_SYNC_A_CNTL)),
         dce_rd(dce_crtc_reg(active_crtc, DCE_CRTC_V_TOTAL)),
         dce_rd(dce_crtc_reg(active_crtc, DCE_CRTC_V_BLANK_START_END)),
         dce_rd(dce_crtc_reg(active_crtc, DCE_CRTC_V_SYNC_A)),
         dce_rd(dce_crtc_reg(active_crtc, DCE_CRTC_V_SYNC_A_CNTL)));
    klog("amdgpu: validate: CRTC_CONTROL=%08x CRTC_STATUS=%08x CRTC_BLANK=%08x plane ENABLE=%08x CONTROL=%08x SWAP=%08x PITCH=%08x SURF=%08x/%08x UPDATE=%08x",
         DCE.crtc_control, DCE.crtc_status, DCE.crtc_blank,
         dce_rd(dce_dcp_reg(active_plane, DCE_GRPH_ENABLE)),
         pctl_arr[active_plane], swap_arr[active_plane], pitch_px,
         slo_arr[active_plane], shi_arr[active_plane],
         dce_rd(dce_dcp_reg(active_plane, DCE_GRPH_UPDATE)));
    dce_set_status("validate: %s CRTC%d plane%d %s mode %s (pclk %u kHz), surface %08x%08x pitch %u px; generic plan ok (any=%d); read-only, physical validation not performed",
                   regs->name, active_crtc, active_plane, connname, cur.name,
                   cur.pixel_clock_khz, DCE.surf_hi, (uint32_t)surf, pitch_px, plan.any ? 1 : 0);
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
    if (cr->fb != (uint32_t)(DCE.surf_addr & DCE_SURF_ADDR_MASK) || !cr->fb) {
        snprintf(err, cap, "primary surface base %08x is not the existing surface %08x",
                 cr->fb, (uint32_t)(DCE.surf_addr & DCE_SURF_ADDR_MASK));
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
    uint32_t mask = DCE.regs->timing_mask;

    uint32_t r_crtc_ctl = dce_crtc_reg(ci, DCE_CRTC_CONTROL);
    uint32_t r_crtc_bk  = dce_crtc_reg(ci, DCE_CRTC_BLANK_CONTROL);
    uint32_t r_htot     = dce_crtc_reg(ci, DCE_CRTC_H_TOTAL);
    uint32_t r_hblk     = dce_crtc_reg(ci, DCE_CRTC_H_BLANK_START_END);
    uint32_t r_hsync    = dce_crtc_reg(ci, DCE_CRTC_H_SYNC_A);
    uint32_t r_hpol     = dce_crtc_reg(ci, DCE_CRTC_H_SYNC_A_CNTL);
    uint32_t r_vtot     = dce_crtc_reg(ci, DCE_CRTC_V_TOTAL);
    uint32_t r_vmin     = dce_crtc_reg(ci, DCE_CRTC_V_TOTAL_MIN);
    uint32_t r_vmax     = dce_crtc_reg(ci, DCE_CRTC_V_TOTAL_MAX);
    uint32_t r_vblk     = dce_crtc_reg(ci, DCE_CRTC_V_BLANK_START_END);
    uint32_t r_vsync    = dce_crtc_reg(ci, DCE_CRTC_V_SYNC_A);
    uint32_t r_vpol     = dce_crtc_reg(ci, DCE_CRTC_V_SYNC_A_CNTL);
    uint32_t r_updlock  = dce_crtc_reg(ci, DCE_CRTC_UPDATE_LOCK);
    uint32_t r_updmode  = dce_crtc_reg(ci, DCE_MASTER_UPDATE_MODE);
    uint32_t r_vpstart  = dce_crtc_reg(ci, DCE_VIEWPORT_START);
    uint32_t r_vpsize   = dce_crtc_reg(ci, DCE_VIEWPORT_SIZE);
    uint32_t r_desktop  = dce_desktop_reg(pi);

    uint32_t r_pen      = dce_dcp_reg(pi, DCE_GRPH_ENABLE);
    uint32_t r_pctl     = dce_dcp_reg(pi, DCE_GRPH_CONTROL);
    uint32_t r_pswap    = dce_dcp_reg(pi, DCE_GRPH_SWAP_CNTL);
    uint32_t r_plut     = dce_dcp_reg(pi, DCE_GRPH_LUT_10BIT_BYPASS);
    uint32_t r_pflip    = dce_dcp_reg(pi, DCE_GRPH_FLIP_CONTROL);
    uint32_t r_pslo     = dce_dcp_reg(pi, DCE_GRPH_PRIMARY_SURFACE_ADDR);
    uint32_t r_pshi     = dce_dcp_reg(pi, DCE_GRPH_PRIMARY_SURFACE_ADDR_HI);
    uint32_t r_psslo    = dce_dcp_reg(pi, DCE_GRPH_SECONDARY_SURFACE_ADDR);
    uint32_t r_psshi    = dce_dcp_reg(pi, DCE_GRPH_SECONDARY_SURFACE_ADDR_HI);
    uint32_t r_ppitch   = dce_dcp_reg(pi, DCE_GRPH_PITCH);
    uint32_t r_pox      = dce_dcp_reg(pi, DCE_GRPH_SURFACE_OFFSET_X);
    uint32_t r_poy      = dce_dcp_reg(pi, DCE_GRPH_SURFACE_OFFSET_Y);
    uint32_t r_pxs      = dce_dcp_reg(pi, DCE_GRPH_X_START);
    uint32_t r_pys      = dce_dcp_reg(pi, DCE_GRPH_Y_START);
    uint32_t r_pxe      = dce_dcp_reg(pi, DCE_GRPH_X_END);
    uint32_t r_pye      = dce_dcp_reg(pi, DCE_GRPH_Y_END);
    uint32_t r_pupd     = dce_dcp_reg(pi, DCE_GRPH_UPDATE);

    DCE.nsaved = 0;
    uint32_t crtc_ctl_old = dce_rd(r_crtc_ctl);
    uint32_t crtc_bk_old = dce_rd(r_crtc_bk);
    uint32_t hpol_old = dce_rd(r_hpol);
    uint32_t vpol_old = dce_rd(r_vpol);
    uint32_t pctl_old = dce_rd(r_pctl);
    uint32_t pupd_old = dce_rd(r_pupd);
    dce_save(r_crtc_ctl); dce_save(r_crtc_bk); dce_save(r_htot); dce_save(r_hblk);
    dce_save(r_hsync); dce_save(r_hpol); dce_save(r_vtot); dce_save(r_vmin);
    dce_save(r_vmax); dce_save(r_vblk); dce_save(r_vsync); dce_save(r_vpol);
    dce_save(r_updlock); dce_save(r_updmode); dce_save(r_vpstart); dce_save(r_vpsize);
    dce_save(r_desktop);
    dce_save(r_pen); dce_save(r_pctl); dce_save(r_pswap); dce_save(r_plut);
    dce_save(r_pflip); dce_save(r_pslo); dce_save(r_pshi); dce_save(r_psslo);
    dce_save(r_psshi); dce_save(r_ppitch); dce_save(r_pox); dce_save(r_poy);
    dce_save(r_pxs); dce_save(r_pys); dce_save(r_pxe); dce_save(r_pye);
    dce_save(r_pupd);

    /* Safe disable order: primary plane, blank, CRTC master enable. */
    dce_wr(r_pen, 0);
    dce_wr(r_crtc_bk, crtc_bk_old | DCE_CRTC_BLANK_DATA_EN);
    dce_wr(r_crtc_ctl, crtc_ctl_old & ~DCE_CRTC_MASTER_EN);
    if (!dce_wait_mask(r_crtc_ctl, DCE_CRTC_MASTER_EN, 0, 50)) {
        uint32_t ctl = dce_rd(r_crtc_ctl);
        dce_restore();
        snprintf(err, cap, "CRTC%d did not disable (CRTC_CONTROL=%08x)", ci, ctl);
        return false;
    }

    /* Program real DCE blank/total/sync fields exactly as Linux does for
     * direct register modeset (dce110_timing_generator_program_blanking). */
    uint32_t htot = (uint32_t)m->htotal - 1u;
    uint32_t vtot = (uint32_t)m->vtotal - 1u;
    uint32_t hsync_width = (uint32_t)(m->hsync_end - m->hsync_start);
    uint32_t vsync_width = (uint32_t)(m->vsync_end - m->vsync_start);
    uint32_t hblank_end = (uint32_t)m->htotal - m->hsync_start;
    uint32_t hblank_start = hblank_end + (uint32_t)m->hdisplay;
    uint32_t vblank_end = (uint32_t)m->vtotal - m->vsync_start;
    uint32_t vblank_start = vblank_end + (uint32_t)m->vdisplay;

    dce_wr(r_updlock, DCE_CRTC_UPDATE_LOCK_BIT);
    dce_wr(r_htot, htot & mask);
    dce_wr(r_vtot, vtot & mask);
    dce_wr(r_vmax, vtot & mask);
    dce_wr(r_vmin, vtot & mask);
    dce_wr(r_hblk, (hblank_start & mask) | ((hblank_end & mask) << 16));
    dce_wr(r_vblk, (vblank_start & mask) | ((vblank_end & mask) << 16));
    dce_wr(r_hsync, (hsync_width & mask) << 16);
    dce_wr(r_vsync, (vsync_width & mask) << 16);
    dce_wr(r_hpol, (hpol_old & ~1u) | (m->hsync_pos ? 0u : 1u));
    dce_wr(r_vpol, (vpol_old & ~1u) | (m->vsync_pos ? 0u : 1u));
    dce_wr(r_updmode, 0);
    dce_wr(r_updlock, 0);

    /* Plane: pitch is in pixels, GRPH_X/Y_END are width/height, and a swap
     * control crossbar selects XBGR rather than a format-index bit. */
    uint32_t pitch_px = cr->fb_pitch / 4u;
    uint32_t fb_lo = (uint32_t)(DCE.surf_addr & DCE_SURF_ADDR_MASK);
    uint32_t fb_hi = (uint32_t)(DCE.surf_addr >> 32);
    uint32_t pctl = DCE_GRPH_DEPTH_32BPP | DCE_GRPH_FMT_ARGB8888;
    dce_wr(r_pupd, (pupd_old & ~DCE_GRPH_UPDATE_PENDING) | DCE_GRPH_UPDATE_LOCK);
    dce_wr(r_pflip, 0);
    dce_wr(r_psshi, fb_hi);
    dce_wr(r_psslo, fb_lo);
    dce_wr(r_pshi, fb_hi);
    dce_wr(r_pslo, fb_lo);
    dce_wr(r_pctl, pctl);
    dce_wr(r_pswap, cr->format == MS_FMT_XBGR8888 ? DCE_GRPH_SWAP_XBGR : 0);
    dce_wr(r_plut, 0);
    dce_wr(r_pox, 0);
    dce_wr(r_poy, 0);
    dce_wr(r_pxs, 0);
    dce_wr(r_pys, 0);
    dce_wr(r_pxe, (uint32_t)m->hdisplay);
    dce_wr(r_pye, (uint32_t)m->vdisplay);
    dce_wr(r_ppitch, pitch_px);
    dce_wr(r_desktop, (uint32_t)m->vdisplay);
    dce_wr(r_vpstart, 0);
    dce_wr(r_vpsize, ((uint32_t)m->hdisplay << 16) | (uint32_t)m->vdisplay);
    dce_wr(r_pupd, pupd_old & ~(DCE_GRPH_UPDATE_PENDING | DCE_GRPH_UPDATE_LOCK));

    /* Enable CRTC first, then the primary plane; clear blank data enable. */
    dce_wr(r_crtc_bk, crtc_bk_old & ~DCE_CRTC_BLANK_DATA_EN);
    dce_wr(r_crtc_ctl, crtc_ctl_old | DCE_CRTC_MASTER_EN);
    if (!dce_wait_mask(r_crtc_ctl, DCE_CRTC_MASTER_EN, DCE_CRTC_MASTER_EN, 50)) {
        uint32_t ctl = dce_rd(r_crtc_ctl);
        dce_restore();
        snprintf(err, cap, "CRTC%d did not enable (CRTC_CONTROL=%08x)", ci, ctl);
        return false;
    }
    dce_wr(r_pen, 1);
    if (!dce_wait_mask(r_pupd, DCE_GRPH_UPDATE_PENDING, 0, 100)) {
        uint32_t upd = dce_rd(r_pupd);
        dce_restore();
        snprintf(err, cap, "plane%d surface update did not latch (GRPH_UPDATE=%08x)", pi, upd);
        return false;
    }
    uint32_t rb_crtc = dce_rd(r_crtc_ctl), rb_pen = dce_rd(r_pen);
    uint32_t rb_pitch = dce_rd(r_ppitch), rb_surf = dce_rd(r_pslo);
    uint32_t rb_ctl = dce_rd(r_pctl);
    if (!(rb_crtc & DCE_CRTC_MASTER_EN) || !(rb_pen & DCE_GRPH_ENABLE_BIT) ||
        rb_pitch != pitch_px || rb_surf != fb_lo || rb_ctl != pctl) {
        dce_restore();
        snprintf(err, cap, "register readback mismatch (CRTC_CONTROL=%08x plane_enable=%08x control=%08x pitch=%08x surf=%08x)",
                 rb_crtc, rb_pen, rb_ctl, rb_pitch, rb_surf);
        return false;
    }
    (void)pctl_old;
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
    uint32_t hv = dce_rd(dce_crtc_reg(DCE.crtc, DCE_CRTC_STATUS_HV_COUNT));
    dce_set_status("apply: %s CRTC%d/plane%d mode %s (pclk %u kHz, %ux%u total %ux%u) CRTC_STATUS=%08x HV=%08x; active",
                   DCE.regs->name, DCE.crtc, DCE.plane, DCE.cur_mode.name,
                   DCE.cur_mode.pixel_clock_khz, DCE.cur_mode.hdisplay, DCE.cur_mode.vdisplay,
                   DCE.cur_mode.htotal, DCE.cur_mode.vtotal, st, hv);
    klog("amdgpu: apply: %s CRTC%d/plane%d mode %s pclk %u kHz htotal %u vtotal %u surface %08x pitch %u px; CRTC_STATUS=%08x; active",
         DCE.regs->name, DCE.crtc, DCE.plane, DCE.cur_mode.name,
         DCE.cur_mode.pixel_clock_khz, DCE.cur_mode.htotal, DCE.cur_mode.vtotal,
         surf, DCE.disp.crtcs[0].fb_pitch / 4u, st);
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
             "AMD DCE state: version=%d crtc=%d plane=%d active=%d probed=%d surface=%08x/%08x pitch=%u px format=%u saved=%d\n",
             amdgpu_dce_status(), DCE.ver, DCE.crtc, DCE.plane,
             DCE.active ? 1 : 0, DCE.probed ? 1 : 0,
             DCE.surf_hi, (uint32_t)(DCE.surf_addr & DCE_SURF_ADDR_MASK),
             DCE.pitch, DCE.format, DCE.nsaved);
}
