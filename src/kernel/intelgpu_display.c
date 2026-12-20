/* Intel Gen9 display stage: read-only topology probe and an opt-in,
 * same-mode, linear primary-plane base flip.
 *
 * It never reprograms CDCLK, PLLs, DDIs, transcoders, watermarks, power
 * wells, FBC/PSR or plane control/geometry. Only PLANE_SURF (last) is written
 * after a complete, zero-PTE-checked WRLD-owned GGTT framebuffer is prefilled
 * with the current image; completion is confirmed by PLANE_SURFLIVE with a
 * bounded wait, and failure writes the old base back (rollback) without
 * disabling the plane. Full runtime modeset stays future work. */
#include "kernel.h"
#include "intelgpu_internal.h"

void gfx_refresh_framebuffer(void);

#define DSP_TRANSCONF(pipe)       (0x70008u + (uint32_t)(pipe) * 0x1000u)
#define DSP_PLANE_CTL(pipe, pl)   (0x70180u + (uint32_t)(pipe) * 0x1000u + (uint32_t)(pl) * 0x100u)
#define DSP_PLANE_STRIDE(pipe, pl)(0x70188u + (uint32_t)(pipe) * 0x1000u + (uint32_t)(pl) * 0x100u)
#define DSP_PLANE_POS(pipe, pl)   (0x7018Cu + (uint32_t)(pipe) * 0x1000u + (uint32_t)(pl) * 0x100u)
#define DSP_PLANE_SIZE(pipe, pl)  (0x70190u + (uint32_t)(pipe) * 0x1000u + (uint32_t)(pl) * 0x100u)
#define DSP_PLANE_SURF(pipe, pl)  (0x7019Cu + (uint32_t)(pipe) * 0x1000u + (uint32_t)(pl) * 0x100u)
#define DSP_PLANE_OFFSET(pipe, pl)(0x701A4u + (uint32_t)(pipe) * 0x1000u + (uint32_t)(pl) * 0x100u)
#define DSP_PLANE_LIVE(pipe, pl)  (0x701ACu + (uint32_t)(pipe) * 0x1000u + (uint32_t)(pl) * 0x100u)
#define DSP_PIPESRC(pipe)         (0x6001Cu + (uint32_t)(pipe) * 0x1000u)
#define DSP_PWR_WELL1             0x45400u
#define DSP_PWR_WELL2             0x45404u
#define DSP_DBUF_CTL              0x45008u
#define DSP_FBC_CTL(pipe)         (0x43208u + (uint32_t)(pipe) * 0x40u)
#define DSP_PSR_CTL(pipe)         (0x60800u + (uint32_t)(pipe) * 0x1000u)
#define DSP_PSR_EDP               0x6F800u
#define PLANE_SURF_MASK           0xFFFFF000u
#define DISPLAY_FLIP_TIMEOUT_MS   200u
#define DISPLAY_MAX_POLLS         4000000u

typedef struct {
    bool probed, flip_capable, flipped;
    int pipe, plane;
    uint32_t ctl, stride_field, size, surf, surflive, pos, offset, pixsrc;
    uint32_t width, height, pitch;
    uint32_t pwr_well1, pwr_well2, dbuf, fbc, psr;
    uint32_t ggtt_va;
    intelgpu_gtt_obj_t fb;
    char why[128];
    char status[224];
} display_state_t;

static display_state_t D;

static void disp_status(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(D.status, sizeof D.status, fmt, ap);
    va_end(ap);
}
static bool disp_fail(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    vsnprintf(D.why, sizeof D.why, fmt, ap);
    va_end(ap);
    D.flip_capable = false;
    disp_status("display: %s", D.why);
    return false;
}

static bool disp_wait_live(int pipe, uint32_t base, uint32_t *last, uint32_t *polls_out, uint32_t *ms_out) {
    uint32_t start = timer_ticks(), polls = 0, v = 0;
    for (;;) {
        v = intelgpu_mmio_read(DSP_PLANE_LIVE(pipe, 0));
        polls++;
        if (v == 0xFFFFFFFFu) break;
        if ((v & PLANE_SURF_MASK) == base) {
            *last = v; *polls_out = polls; *ms_out = (uint32_t)(timer_ticks() - start);
            return true;
        }
        if ((uint32_t)(timer_ticks() - start) >= DISPLAY_FLIP_TIMEOUT_MS || polls >= DISPLAY_MAX_POLLS) break;
        __asm__ volatile("pause" ::: "memory");
    }
    *last = v; *polls_out = polls; *ms_out = (uint32_t)(timer_ticks() - start);
    return false;
}

bool intelgpu_display_probe(void) {
    memset(&D, 0, sizeof D);
    D.pipe = -1;
    if (!intelgpu_available()) return disp_fail("GPU probe not ready");
    if (intelgpu_is_lp()) return disp_fail("Gen9 LP display path is not enabled (big-core Gen9 only)");

    int active_pipes = 0, active_planes = 0, target_pipe = -1, target_plane = -1;
    for (int pipe = 0; pipe < 3; pipe++) {
        uint32_t tc = intelgpu_mmio_read(DSP_TRANSCONF(pipe));
        if (tc == 0xFFFFFFFFu) return disp_fail("pipe %c transcoder register unreadable (all ones)", 'A' + pipe);
        bool pipe_on = (tc & 0x80000000u) != 0;
        if (pipe_on) active_pipes++;
        for (int pl = 0; pl < 3; pl++) {
            uint32_t ctl = intelgpu_mmio_read(DSP_PLANE_CTL(pipe, pl));
            if (ctl == 0xFFFFFFFFu) return disp_fail("pipe %c plane %d control unreadable", 'A' + pipe, pl + 1);
            if (ctl & 0x80000000u) {
                active_planes++;
                if (pl == 0 && target_pipe < 0) { target_pipe = pipe; target_plane = pl; }
            }
        }
    }
    if (active_pipes != 1) return disp_fail("expected exactly one active pipe, found %d", active_pipes);
    if (active_planes != 1 || target_pipe < 0 || target_plane != 0)
        return disp_fail("expected exactly one active primary plane, found %d planes", active_planes);
    D.pipe = target_pipe; D.plane = target_plane;

    D.ctl = intelgpu_mmio_read(DSP_PLANE_CTL(D.pipe, D.plane));
    D.stride_field = intelgpu_mmio_read(DSP_PLANE_STRIDE(D.pipe, D.plane));
    D.pos = intelgpu_mmio_read(DSP_PLANE_POS(D.pipe, D.plane));
    D.size = intelgpu_mmio_read(DSP_PLANE_SIZE(D.pipe, D.plane));
    D.surf = intelgpu_mmio_read(DSP_PLANE_SURF(D.pipe, D.plane));
    D.offset = intelgpu_mmio_read(DSP_PLANE_OFFSET(D.pipe, D.plane));
    D.surflive = intelgpu_mmio_read(DSP_PLANE_LIVE(D.pipe, D.plane));
    D.pixsrc = intelgpu_mmio_read(DSP_PIPESRC(D.pipe));
    if (D.stride_field == 0xFFFFFFFFu || D.pos == 0xFFFFFFFFu || D.size == 0xFFFFFFFFu ||
        D.surf == 0xFFFFFFFFu || D.offset == 0xFFFFFFFFu || D.surflive == 0xFFFFFFFFu || D.pixsrc == 0xFFFFFFFFu)
        return disp_fail("primary plane registers unreadable (all ones)");

    uint32_t fmt = (D.ctl >> 24) & 0xFu;
    uint32_t tiling = (D.ctl >> 10) & 7u;
    uint32_t rot = D.ctl & 3u;
    bool order_rgbx = (D.ctl & (1u << 20)) != 0;
    if (fmt != 4u || (D.ctl & (1u << 15))) return disp_fail("unsupported plane format/compression (format %u)", fmt);
    if (tiling != 0) return disp_fail("plane is tiled (%u); only linear scanout is supported", tiling);
    if (rot != 0) return disp_fail("plane is rotated (%u)", rot);
    if (D.ctl & (1u << 9)) return disp_fail("async flip already armed on the plane");
    if (D.offset != 0 || D.pos != 0) return disp_fail("plane offset/position is non-zero (panning not supported)");
    uint32_t base = D.surf & PLANE_SURF_MASK, live = D.surflive & PLANE_SURF_MASK;
    if (!base || base != live) return disp_fail("plane base %08x differs from live base %08x", base, live);

    D.width = (D.size & 0xFFFFu) + 1u;
    D.height = ((D.size >> 16) & 0xFFFFu) + 1u;
    D.pitch = (D.stride_field & 0xFFFu) * 64u;
    if (!D.width || !D.height || !D.pitch || D.pitch < D.width * 4u || D.width > 16384u || D.height > 16384u)
        return disp_fail("implausible plane geometry %ux%u pitch %u", D.width, D.height, D.pitch);
    uint32_t src_w = (D.pixsrc & 0xFFFFu) + 1u, src_h = ((D.pixsrc >> 16) & 0xFFFFu) + 1u;
    if (src_w != D.width || src_h != D.height)
        return disp_fail("plane size %ux%u differs from pipe source %ux%u (scaling not supported)",
                         D.width, D.height, src_w, src_h);

    if (fb_info.bpp != 32 || fb_info.width != D.width || fb_info.height != D.height ||
        fb_info.pitch != D.pitch || !fb_info.addr) return disp_fail("firmware framebuffer geometry/masks do not match plane");
    bool rgb_masks = fb_info.red_pos == 16 && fb_info.green_pos == 8 && fb_info.blue_pos == 0;
    bool bgr_masks = fb_info.red_pos == 0 && fb_info.green_pos == 8 && fb_info.blue_pos == 16;
    if (!((!order_rgbx && rgb_masks) || (order_rgbx && bgr_masks)))
        return disp_fail("plane channel order does not match firmware framebuffer masks");
    if (fb_info.red_bits != 8 || fb_info.green_bits != 8 || fb_info.blue_bits != 8)
        return disp_fail("firmware framebuffer is not 8:8:8 RGB");

    /* Power-well/DBUF live-state guards: read only, never request/toggle. */
    D.pwr_well1 = intelgpu_mmio_read(DSP_PWR_WELL1) | intelgpu_mmio_read(DSP_PWR_WELL2);
    D.dbuf = intelgpu_mmio_read(DSP_DBUF_CTL);
    if (D.pwr_well1 == 0xFFFFFFFFu || D.dbuf == 0xFFFFFFFFu) return disp_fail("display power registers unreadable");
    if ((D.pwr_well1 & 0x30000000u) != 0x30000000u) return disp_fail("PW1 is not enabled");
    if (D.pipe != 0 && (D.pwr_well1 & 0xC0000000u) != 0xC0000000u) return disp_fail("PW2 is not enabled for pipe %c", 'A' + D.pipe);
    if ((D.dbuf & 0x40000000u) == 0) return disp_fail("DBUF power state is off");

    D.fbc = intelgpu_mmio_read(DSP_FBC_CTL(D.pipe));
    D.psr = intelgpu_mmio_read(DSP_PSR_CTL(D.pipe));
    uint32_t psr_edp = intelgpu_mmio_read(DSP_PSR_EDP);
    if (D.fbc == 0xFFFFFFFFu || D.psr == 0xFFFFFFFFu || psr_edp == 0xFFFFFFFFu)
        return disp_fail("FBC/PSR state unreadable");
    if (D.fbc & 0x80000000u) return disp_fail("FBC is enabled");
    if ((D.psr & 0x80000000u) || (psr_edp & 0x80000000u)) return disp_fail("PSR is enabled");

    D.probed = true; D.flip_capable = true;
    disp_status("display: pipe %c primary linear %ux%u pitch %u (%s), %s; flip-capable (guards passed)",
                'A' + D.pipe, D.width, D.height, D.pitch, order_rgbx ? "XBGR8888" : "XRGB8888",
                order_rgbx ? "BGR masks" : "RGB masks");
    return true;
}

bool intelgpu_display_flip(void) {
    if (D.flipped) { disp_status("display: already scanning a WRLD GGTT framebuffer"); return true; }
    if (!D.probed && !intelgpu_display_probe()) return false;
    if (!D.flip_capable) return false;
    if (!intelgpu_gtt_selftest_passed()) return disp_fail("GTT self-test has not passed");

    uint64_t bytes64 = (uint64_t)D.pitch * D.height;
    if (!bytes64 || bytes64 > 0x7FFF0000ull) return disp_fail("framebuffer size %llu is unsupported", (unsigned long long)bytes64);
    intelgpu_gtt_obj_t obj;
    if (!intelgpu_gtt_alloc(&obj, (uint32_t)bytes64, 256u * 1024u))
        return disp_fail("GTT framebuffer allocation failed (%u bytes)", (uint32_t)bytes64);
    const uint8_t *src = (const uint8_t *)(uintptr_t)fb_info.addr;
    memcpy(obj.backing, src, (size_t)bytes64);
    __sync_synchronize();

    uint32_t old_surf = intelgpu_mmio_read(DSP_PLANE_SURF(D.pipe, 0));
    uint32_t old_base = old_surf & PLANE_SURF_MASK;
    uint32_t decrypt = old_surf & 4u;
    uint32_t new_surf = obj.ggtt_va | decrypt;
    intelgpu_mmio_write(DSP_PLANE_SURF(D.pipe, 0), new_surf);   /* single atomic plane update */
    (void)intelgpu_mmio_read(DSP_PLANE_SURF(D.pipe, 0));        /* posting read */
    uint32_t last = 0, polls = 0, ms = 0;
    bool ok = disp_wait_live(D.pipe, obj.ggtt_va, &last, &polls, &ms);
    if (!ok) {
        disp_status("display: flip wait failed (SURFLIVE=%08x after %u ms/%u polls); rolling back",
                    last, ms, polls);
        intelgpu_mmio_write(DSP_PLANE_SURF(D.pipe, 0), old_surf);
        (void)intelgpu_mmio_read(DSP_PLANE_SURF(D.pipe, 0));
        uint32_t rlast = 0, rpolls = 0, rms = 0;
        bool rolled = disp_wait_live(D.pipe, old_base, &rlast, &rpolls, &rms);
        if (rolled) {
            intelgpu_gtt_free(&obj);
            snprintf(D.status + strlen(D.status), sizeof D.status - strlen(D.status),
                     "; rolled back to firmware base (SURFLIVE=%08x after %u ms)", rlast, rms);
        } else {
            /* Never free memory that could still be referenced by a pending latch. */
            snprintf(D.status + strlen(D.status), sizeof D.status - strlen(D.status),
                     "; rollback not confirmed (SURFLIVE=%08x); buffers kept", rlast);
        }
        return false;
    }

    D.fb = obj; D.ggtt_va = obj.ggtt_va; D.flipped = true;
    D.surf = new_surf; D.surflive = new_surf;
    fb_info.addr = (uintptr_t)obj.backing;
    fb_info.physical = obj.phys;
    fb_info.write_combining = false;
    gfx_refresh_framebuffer();
    disp_status("display: flipped pipe %c primary to WRLD GGTT framebuffer %08x (%u bytes, %u ms)",
                'A' + D.pipe, D.ggtt_va, D.fb.bytes, ms);
    return true;
}

bool intelgpu_display_flip_active(void) { return D.flipped; }
const char *intelgpu_display_status(void) { return D.status[0] ? D.status : "display: not probed"; }

void intelgpu_display_diagnostics(char *out, size_t cap) {
    if (!out || !cap) return;
    if (!D.probed && !D.status[0]) { snprintf(out, cap, "Intel display: not probed\n"); return; }
    snprintf(out, cap,
        "Intel display: %s\n"
        "Intel display state: pipe %d plane %d ctl=%08x surf=%08x live=%08x pwr=%08x dbuf=%08x fbc=%08x psr=%08x\n",
        D.status, D.pipe, D.plane, D.ctl, D.surf, D.surflive, D.pwr_well1, D.dbuf, D.fbc, D.psr);
}
