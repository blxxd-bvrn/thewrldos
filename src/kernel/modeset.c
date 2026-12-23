/* Generic display modeset core: EDID, standard timings, connector/CRTC/plane
 * state and atomic validation/commit planning. Hardware access lives in the
 * driver's ms_ops_t callbacks. */
#include "modeset.h"

static void ms_copy(char *d, size_t cap, const char *s) {
    size_t i = 0;
    if (!d || !cap) return;
    if (s) for (; s[i] && i + 1 < cap; i++) d[i] = s[i];
    d[i] = 0;
}
static bool ms_err(char *err, size_t cap, const char *msg) {
    if (err && cap) ms_copy(err, cap, msg);
    return false;
}
static void ms_failf(char *err, size_t cap, const char *msg, unsigned a, unsigned b) {
    if (!err || !cap) return;
    char tmp[96];
    snprintf(tmp, sizeof tmp, msg, a, b);
    ms_copy(err, cap, tmp);
}

typedef struct {
    uint16_t w, h, refresh;
    uint32_t pclk;
    uint16_t hs, he, ht, vs, ve, vt;
    bool hp, vp;
} ms_std_t;
static const ms_std_t ms_std[] = {
    { 640, 480, 60, 25175, 656, 752, 800, 490, 492, 525, false, false },
    { 800, 600, 60, 40000, 840, 968, 1056, 601, 605, 628, true, true },
    { 1024, 768, 60, 65000, 1048, 1184, 1344, 771, 777, 806, false, false },
    { 1280, 720, 60, 74250, 1390, 1430, 1650, 725, 730, 750, true, true },
    { 1280, 800, 60, 83500, 1352, 1480, 1680, 803, 809, 831, false, false },
    { 1280, 1024, 60, 108000, 1328, 1440, 1688, 1025, 1028, 1066, true, true },
    { 1366, 768, 60, 85500, 1436, 1579, 1792, 771, 774, 798, true, true },
    { 1440, 900, 60, 106500, 1520, 1672, 1904, 903, 909, 934, false, false },
    { 1600, 900, 60, 108000, 1624, 1704, 1800, 903, 909, 1000, true, true },
    { 1680, 1050, 60, 146250, 1784, 1960, 2240, 1053, 1059, 1089, false, true },
    { 1920, 1080, 60, 148500, 2008, 2052, 2200, 1084, 1089, 1125, true, true },
    { 1920, 1200, 60, 154000, 1968, 2000, 2080, 1203, 1209, 1235, false, false },
    { 2560, 1440, 60, 241500, 2608, 2640, 2720, 1443, 1449, 1481, true, true },
    { 3840, 2160, 60, 594000, 4016, 4104, 4400, 2168, 2178, 2250, true, true },
};

const char *ms_connector_name(int type) {
    switch (type) {
    case MS_CONN_EDP: return "eDP";
    case MS_CONN_LVDS: return "LVDS";
    case MS_CONN_DP: return "DP";
    case MS_CONN_HDMI: return "HDMI";
    case MS_CONN_VGA: return "VGA";
    default: return "unknown";
    }
}
bool ms_mode_std(uint32_t w, uint32_t h, uint32_t refresh, ms_mode_t *out) {
    if (!out) return false;
    for (size_t i = 0; i < ARRAY_LEN(ms_std); i++) {
        const ms_std_t *s = &ms_std[i];
        if (s->w != w || s->h != h) continue;
        if (refresh && s->refresh != refresh) continue;
        memset(out, 0, sizeof *out);
        out->pixel_clock_khz = s->pclk;
        out->hdisplay = s->w; out->hsync_start = s->hs; out->hsync_end = s->he; out->htotal = s->ht;
        out->vdisplay = s->h; out->vsync_start = s->vs; out->vsync_end = s->ve; out->vtotal = s->vt;
        out->hsync_pos = s->hp; out->vsync_pos = s->vp;
        ms_mode_name(out);
        return true;
    }
    return false;
}
uint32_t ms_mode_refresh_mhz(const ms_mode_t *m) {
    if (!m || !m->htotal || !m->vtotal) return 0;
    uint64_t total = (uint64_t)m->htotal * m->vtotal;
    return (uint32_t)(((uint64_t)m->pixel_clock_khz * 1000000ull) / total);
}
bool ms_mode_equal(const ms_mode_t *a, const ms_mode_t *b) {
    if (!a || !b) return false;
    return a->pixel_clock_khz == b->pixel_clock_khz &&
           a->hdisplay == b->hdisplay && a->hsync_start == b->hsync_start &&
           a->hsync_end == b->hsync_end && a->htotal == b->htotal &&
           a->vdisplay == b->vdisplay && a->vsync_start == b->vsync_start &&
           a->vsync_end == b->vsync_end && a->vtotal == b->vtotal &&
           a->hsync_pos == b->hsync_pos && a->vsync_pos == b->vsync_pos &&
           a->interlaced == b->interlaced;
}
void ms_mode_name(ms_mode_t *m) {
    if (!m) return;
    uint32_t hz = (ms_mode_refresh_mhz(m) + 500) / 1000;
    snprintf(m->name, sizeof m->name, "%ux%u@%u", m->hdisplay, m->vdisplay, hz);
}
bool ms_mode_valid(const ms_mode_t *m, char *err, size_t cap) {
    if (!m) return ms_err(err, cap, "no mode");
    if (!m->pixel_clock_khz || m->pixel_clock_khz > 2000000u) return ms_err(err, cap, "pixel clock out of range");
    if (!m->hdisplay || !m->vdisplay) return ms_err(err, cap, "zero display size");
    if (m->htotal < m->hdisplay || m->vtotal < m->vdisplay) return ms_err(err, cap, "total smaller than display");
    if (m->hsync_start < m->hdisplay || m->hsync_end <= m->hsync_start || m->hsync_end > m->htotal)
        return ms_err(err, cap, "invalid horizontal sync");
    if (m->vsync_start < m->vdisplay || m->vsync_end <= m->vsync_start || m->vsync_end > m->vtotal)
        return ms_err(err, cap, "invalid vertical sync");
    if ((uint64_t)m->htotal * m->vtotal > 100000000ull) return ms_err(err, cap, "mode totals too large");
    return true;
}

static int ms_mode_append(ms_mode_t *modes, int n, int max, const ms_mode_t *m, bool preferred) {
    for (int i = 0; i < n; i++) if (ms_mode_equal(&modes[i], m)) {
        if (preferred) modes[i].preferred = true;
        return i;
    }
    if (n >= max) return -1;
    modes[n] = *m;
    if (!modes[n].name[0]) ms_mode_name(&modes[n]);
    modes[n].preferred = preferred;
    return n;
}
static int ms_std_append(ms_mode_t *modes, int n, int max, uint32_t w, uint32_t h, uint32_t hz) {
    ms_mode_t m;
    if (!ms_mode_std(w, h, hz, &m)) return -1;
    return ms_mode_append(modes, n, max, &m, false);
}
static bool ms_dtd_parse(const uint8_t *d, ms_mode_t *out) {
    uint32_t pclk = ((uint32_t)d[0] | ((uint32_t)d[1] << 8)) * 10u;
    if (!pclk) return false;
    memset(out, 0, sizeof *out);
    out->pixel_clock_khz = pclk;
    uint32_t ha = d[2] | ((uint32_t)(d[4] & 0xF0) << 4);
    uint32_t hb = d[3] | ((uint32_t)(d[4] & 0x0F) << 8);
    uint32_t va = d[5] | ((uint32_t)(d[7] & 0xF0) << 4);
    uint32_t vb = d[6] | ((uint32_t)(d[7] & 0x0F) << 8);
    uint32_t hso = d[8] | ((uint32_t)(d[11] & 0xC0) << 2);
    uint32_t hsw = d[9] | ((uint32_t)(d[11] & 0x30) << 4);
    uint32_t vso = ((uint32_t)(d[10] >> 4)) | ((uint32_t)(d[11] & 0x0C) << 2);
    uint32_t vsw = (d[10] & 0x0F) | ((uint32_t)(d[11] & 0x03) << 4);
    if (!ha || !va || !hb || !vb || ha + hb > 0xFFFFu || va + vb > 0xFFFFu) return false;
    out->hdisplay = (uint16_t)ha; out->htotal = (uint16_t)(ha + hb);
    out->hsync_start = (uint16_t)(ha + hso); out->hsync_end = (uint16_t)(ha + hso + hsw);
    out->vdisplay = (uint16_t)va; out->vtotal = (uint16_t)(va + vb);
    out->vsync_start = (uint16_t)(va + vso); out->vsync_end = (uint16_t)(va + vso + vsw);
    out->interlaced = (d[17] & 0x80) != 0;
    out->hsync_pos = (d[17] & 0x02) != 0;
    out->vsync_pos = (d[17] & 0x04) != 0;
    ms_mode_name(out);
    char why[48];
    return ms_mode_valid(out, why, sizeof why);
}
static void ms_edid_text(const uint8_t *d, char *out, size_t cap) {
    size_t n = 0;
    for (int i = 0; i < 13 && n + 1 < cap; i++) {
        if (d[i] == 0x0A) break;
        if (d[i] >= 32 && d[i] < 127) out[n++] = (char)d[i];
    }
    while (n && out[n - 1] == ' ') n--;
    out[n] = 0;
}
bool ms_edid_parse(const uint8_t *data, size_t len, ms_edid_info_t *info,
                   ms_mode_t *modes, int max_modes, int *nmodes, int *preferred,
                   char *err, size_t cap) {
    if (!data || len < MS_EDID_BYTES) return ms_err(err, cap, "EDID shorter than 128 bytes");
    static const uint8_t hdr[8] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    if (memcmp(data, hdr, 8)) return ms_err(err, cap, "bad EDID header");
    uint8_t sum = 0;
    for (int i = 0; i < MS_EDID_BYTES; i++) sum = (uint8_t)(sum + data[i]);
    if (sum) return ms_err(err, cap, "bad EDID checksum");
    if (data[18] != 1) return ms_err(err, cap, "unsupported EDID version");
    if (info) {
        memset(info, 0, sizeof *info);
        uint16_t m = (uint16_t)((data[8] << 8) | data[9]);
        info->manufacturer[0] = (char)(((m >> 10) & 31) + 'A' - 1);
        info->manufacturer[1] = (char)(((m >> 5) & 31) + 'A' - 1);
        info->manufacturer[2] = (char)((m & 31) + 'A' - 1);
        info->manufacturer[3] = 0;
        info->product = (uint16_t)(data[10] | ((uint16_t)data[11] << 8));
        info->serial = (uint32_t)data[12] | ((uint32_t)data[13] << 8) |
                       ((uint32_t)data[14] << 16) | ((uint32_t)data[15] << 24);
        info->version = data[18]; info->revision = data[19];
        info->digital = (data[20] & 0x80) != 0;
        info->width_cm = data[21]; info->height_cm = data[22];
        info->extension_count = data[126];
    }
    if (nmodes) *nmodes = 0;
    if (preferred) *preferred = -1;
    if (!modes || max_modes <= 0) return true;
    int n = 0, pref = -1;
    /* Established timings (bytes 35..37). */
    static const struct { uint8_t byte, bit; uint16_t w, h, hz; } est[] = {
        { 35, 7, 720, 400, 70 }, { 35, 6, 720, 400, 88 },
        { 35, 5, 640, 480, 60 }, { 35, 4, 640, 480, 67 }, { 35, 3, 640, 480, 72 }, { 35, 2, 640, 480, 75 },
        { 35, 1, 800, 600, 56 }, { 35, 0, 800, 600, 60 },
        { 36, 7, 800, 600, 72 }, { 36, 6, 800, 600, 75 }, { 36, 3, 1024, 768, 60 },
        { 36, 2, 1024, 768, 70 }, { 36, 1, 1024, 768, 75 }, { 36, 0, 1280, 1024, 75 },
    };
    for (size_t i = 0; i < ARRAY_LEN(est); i++)
        if (data[est[i].byte] & (1u << est[i].bit)) {
            int k = ms_std_append(modes, n, max_modes, est[i].w, est[i].h, est[i].hz);
            if (k >= 0) n = k + 1;
        }
    /* Standard timings (bytes 38..53). */
    for (int i = 0; i < 8; i++) {
        uint8_t b0 = data[38 + i * 2], b1 = data[39 + i * 2];
        if (b0 == 0x01 && b1 == 0x01) continue;
        uint32_t w = ((uint32_t)b0 + 31) * 8, h;
        switch ((b1 >> 6) & 3) {
        case 0: h = w * 10 / 16; break;
        case 1: h = w * 3 / 4; break;
        case 2: h = w * 4 / 5; break;
        default: h = w * 9 / 16; break;
        }
        int k = ms_std_append(modes, n, max_modes, w, h, (b1 & 0x3F) + 60);
        if (k >= 0) n = k + 1;
    }
    /* Four 18-byte descriptors at 54..125. */
    for (int i = 0; i < 4; i++) {
        const uint8_t *d = data + 54 + i * 18;
        if (d[0] || d[1]) {
            ms_mode_t m;
            if (ms_dtd_parse(d, &m)) {
                bool is_pref = pref < 0;
                int k = ms_mode_append(modes, n, max_modes, &m, is_pref);
                if (k >= 0) { n = k + 1; if (is_pref) pref = k; }
            }
            continue;
        }
        if (d[3] == 0xFC && info) ms_edid_text(d + 5, info->monitor_name, sizeof info->monitor_name);
        else if (d[3] == 0xFD && info) info->max_pixel_clock_khz = (uint32_t)d[9] * 10000u;
    }
    if (nmodes) *nmodes = n;
    if (preferred) *preferred = pref;
    if (pref >= 0) modes[pref].preferred = true;
    return true;
}

void ms_display_init(ms_display_t *d, int ncrtcs, int nplanes, int nconnectors) {
    (void)nconnectors;
    if (!d) return;
    memset(d, 0, sizeof *d);
    d->ncrtcs = CLAMP(ncrtcs, 0, MS_MAX_CRTCS);
    d->nplanes = CLAMP(nplanes, 0, MS_MAX_PLANES);
    d->nconnectors = 0;
}
int ms_connector_add(ms_display_t *d, const char *name, int type) {
    if (!d || d->nconnectors >= MS_MAX_CONNECTORS) return -1;
    ms_connector_t *c = &d->connectors[d->nconnectors];
    memset(c, 0, sizeof *c);
    ms_copy(c->name, sizeof c->name, name ? name : ms_connector_name(type));
    c->type = type;
    c->preferred = -1;
    return d->nconnectors++;
}
bool ms_connector_set_edid(ms_display_t *d, int idx, const uint8_t *data, size_t len,
                           char *err, size_t cap) {
    if (!d || idx < 0 || idx >= d->nconnectors) return ms_err(err, cap, "bad connector index");
    ms_edid_info_t info;
    ms_mode_t modes[MS_MAX_MODES];
    int n = 0, pref = -1;
    if (!ms_edid_parse(data, len, &info, modes, MS_MAX_MODES, &n, &pref, err, cap)) return false;
    ms_connector_t *c = &d->connectors[idx];
    c->info = info;
    c->has_edid = true;
    c->connected = true;
    c->nmodes = CLAMP(n, 0, MS_MAX_MODES);
    for (int i = 0; i < c->nmodes; i++) c->modes[i] = modes[i];
    c->preferred = pref >= 0 && pref < c->nmodes ? pref : (c->nmodes ? 0 : -1);
    if (c->preferred >= 0) c->modes[c->preferred].preferred = true;
    return true;
}
int ms_connector_add_mode(ms_display_t *d, int idx, const ms_mode_t *mode) {
    if (!d || idx < 0 || idx >= d->nconnectors || !mode) return -1;
    char why[48];
    if (!ms_mode_valid(mode, why, sizeof why)) return -1;
    ms_connector_t *c = &d->connectors[idx];
    int k = ms_mode_append(c->modes, c->nmodes, MS_MAX_MODES, mode, false);
    if (k < 0) return -1;
    if (k == c->nmodes) c->nmodes++;
    if (c->preferred < 0) c->preferred = k;
    return k;
}
static bool ms_crtc_equal(const ms_crtc_t *a, const ms_crtc_t *b) {
    if (a->enabled != b->enabled || a->connector != b->connector || a->fb != b->fb ||
        a->fb_width != b->fb_width || a->fb_height != b->fb_height || a->fb_pitch != b->fb_pitch ||
        a->format != b->format) return false;
    return a->enabled ? ms_mode_equal(&a->mode, &b->mode) : true;
}
static bool ms_plane_equal(const ms_plane_t *a, const ms_plane_t *b) {
    return a->enabled == b->enabled && a->crtc == b->crtc && a->fb == b->fb &&
           a->src_x == b->src_x && a->src_y == b->src_y && a->src_w == b->src_w && a->src_h == b->src_h &&
           a->dst_x == b->dst_x && a->dst_y == b->dst_y && a->dst_w == b->dst_w && a->dst_h == b->dst_h &&
           a->format == b->format;
}
bool ms_atomic_begin(ms_commit_t *c, const ms_display_t *current) {
    if (!c || !current) return false;
    memset(c, 0, sizeof *c);
    c->current = current;
    c->next = *current;
    return true;
}
ms_crtc_t *ms_atomic_crtc(ms_commit_t *c, int idx) {
    if (!c || idx < 0 || idx >= c->next.ncrtcs) return NULL;
    c->crtc_dirty |= 1u << idx;
    return &c->next.crtcs[idx];
}
ms_plane_t *ms_atomic_plane(ms_commit_t *c, int idx) {
    if (!c || idx < 0 || idx >= c->next.nplanes) return NULL;
    c->plane_dirty |= 1u << idx;
    return &c->next.planes[idx];
}
ms_connector_t *ms_atomic_connector(ms_commit_t *c, int idx) {
    if (!c || idx < 0 || idx >= c->next.nconnectors) return NULL;
    c->conn_dirty |= 1u << idx;
    return &c->next.connectors[idx];
}
bool ms_atomic_set_mode(ms_commit_t *c, int crtc, int connector, const ms_mode_t *mode,
                        uint32_t fb, uint8_t format, char *err, size_t cap) {
    if (!c || !mode) return ms_err(err, cap, "invalid arguments");
    if (crtc < 0 || crtc >= c->next.ncrtcs) return ms_err(err, cap, "bad CRTC index");
    if (connector < 0 || connector >= c->next.nconnectors) return ms_err(err, cap, "bad connector index");
    char why[48];
    if (!ms_mode_valid(mode, why, sizeof why)) return ms_err(err, cap, why);
    if (format != MS_FMT_XRGB8888 && format != MS_FMT_XBGR8888) return ms_err(err, cap, "unsupported pixel format");
    ms_crtc_t *cr = ms_atomic_crtc(c, crtc);
    cr->enabled = true;
    cr->connector = connector;
    cr->mode = *mode;
    cr->fb = fb;
    cr->fb_width = mode->hdisplay;
    cr->fb_height = mode->vdisplay;
    cr->fb_pitch = (uint32_t)mode->hdisplay * 4u;
    cr->format = format;
    if (crtc < c->next.nplanes) {
        ms_plane_t *pl = ms_atomic_plane(c, crtc);
        memset(pl, 0, sizeof *pl);
        pl->enabled = true;
        pl->crtc = crtc;
        pl->fb = fb;
        pl->src_x = 0; pl->src_y = 0;
        pl->src_w = mode->hdisplay; pl->src_h = mode->vdisplay;
        pl->dst_x = 0; pl->dst_y = 0;
        pl->dst_w = mode->hdisplay; pl->dst_h = mode->vdisplay;
        pl->format = format;
    }
    return true;
}
bool ms_atomic_disable(ms_commit_t *c, int crtc) {
    if (!c || crtc < 0 || crtc >= c->next.ncrtcs) return false;
    ms_crtc_t *cr = ms_atomic_crtc(c, crtc);
    cr->enabled = false;
    cr->connector = -1;
    cr->fb = 0;
    if (crtc < c->next.nplanes) {
        ms_plane_t *pl = ms_atomic_plane(c, crtc);
        memset(pl, 0, sizeof *pl);
        pl->crtc = -1;
    }
    return true;
}

bool ms_atomic_validate(ms_commit_t *c, ms_plan_t *plan, char *err, size_t cap) {
    if (!c || !c->current) return ms_err(err, cap, "no atomic state");
    const ms_display_t *o = c->current, *n = &c->next;
    if (n->ncrtcs < 0 || n->ncrtcs > MS_MAX_CRTCS || n->nplanes < 0 || n->nplanes > MS_MAX_PLANES ||
        n->nconnectors < 0 || n->nconnectors > MS_MAX_CONNECTORS)
        return ms_err(err, cap, "display counts out of range");
    ms_plan_t p;
    memset(&p, 0, sizeof p);
    uint32_t used_conn = 0;
    for (int i = 0; i < n->ncrtcs; i++) {
        const ms_crtc_t *cr = &n->crtcs[i];
        if (!ms_crtc_equal(&o->crtcs[i], cr)) {
            p.crtcs_changed |= 1u << i;
            if (cr->enabled != o->crtcs[i].enabled || cr->connector != o->crtcs[i].connector ||
                (cr->enabled && !ms_mode_equal(&cr->mode, &o->crtcs[i].mode)))
                p.modeset_mask |= 1u << i;
        }
        if (!cr->enabled) continue;
        if (cr->connector < 0 || cr->connector >= n->nconnectors) return ms_err(err, cap, "CRTC has no connector");
        if (used_conn & (1u << cr->connector)) return ms_err(err, cap, "connector assigned to two CRTCs");
        used_conn |= 1u << cr->connector;
        const ms_connector_t *cn = &n->connectors[cr->connector];
        if (!cn->connected) return ms_err(err, cap, "CRTC uses a disconnected connector");
        char why[64];
        if (!ms_mode_valid(&cr->mode, why, sizeof why)) return ms_err(err, cap, why);
        bool supported = false;
        for (int k = 0; k < cn->nmodes; k++) if (ms_mode_equal(&cr->mode, &cn->modes[k])) { supported = true; break; }
        if (!supported) return ms_err(err, cap, "mode is not supported by the connector");
        if (!cr->fb) return ms_err(err, cap, "CRTC has no framebuffer");
        if (cr->format != MS_FMT_XRGB8888 && cr->format != MS_FMT_XBGR8888)
            return ms_err(err, cap, "unsupported CRTC pixel format");
        if (cr->fb_width < cr->mode.hdisplay || cr->fb_height < cr->mode.vdisplay ||
            cr->fb_pitch < cr->fb_width * 4u) return ms_err(err, cap, "framebuffer smaller than mode");
        if (i < n->nplanes) {
            const ms_plane_t *pl = &n->planes[i];
            if (!pl->enabled || pl->crtc != i || pl->fb != cr->fb || pl->format != cr->format ||
                pl->src_w != cr->mode.hdisplay || pl->src_h != cr->mode.vdisplay ||
                pl->dst_w != cr->mode.hdisplay || pl->dst_h != cr->mode.vdisplay ||
                pl->src_x || pl->src_y || pl->dst_x || pl->dst_y)
                return ms_err(err, cap, "primary plane does not match CRTC state");
        }
    }
    for (int i = 0; i < n->nplanes; i++) {
        const ms_plane_t *pl = &n->planes[i];
        if (!ms_plane_equal(&o->planes[i], pl)) p.planes_changed |= 1u << i;
        if (i < n->ncrtcs) {
            if (n->crtcs[i].enabled && !pl->enabled) return ms_err(err, cap, "primary plane disabled");
            if (!n->crtcs[i].enabled && pl->enabled) return ms_err(err, cap, "plane enabled on disabled CRTC");
            continue;
        }
        if (!pl->enabled) continue;
        if (pl->crtc < 0 || pl->crtc >= n->ncrtcs || !n->crtcs[pl->crtc].enabled)
            return ms_err(err, cap, "plane has no enabled CRTC");
        if (!pl->fb || !pl->src_w || !pl->src_h || !pl->dst_w || !pl->dst_h)
            return ms_err(err, cap, "plane geometry is empty");
        if (pl->format != MS_FMT_XRGB8888 && pl->format != MS_FMT_XBGR8888)
            return ms_err(err, cap, "unsupported plane pixel format");
    }
    if (p.modeset_mask && n->nplanes) {
        for (int i = 0; i < n->ncrtcs && i < n->nplanes; i++)
            if (p.modeset_mask & (1u << i)) p.planes_changed |= 1u << i;
    }
    for (int i = 0; i < n->nconnectors; i++)
        if (memcmp(&o->connectors[i], &n->connectors[i], sizeof n->connectors[i])) p.connectors_changed |= 1u << i;
    p.any = p.crtcs_changed || p.planes_changed || p.connectors_changed;
    if (plan) *plan = p;
    if (err && cap) err[0] = 0;
    return true;
}
bool ms_atomic_commit(ms_commit_t *c, ms_display_t *current, const ms_ops_t *ops,
                      ms_plan_t *plan_out, char *err, size_t cap) {
    if (!c || !current) return ms_err(err, cap, "no display state");
    ms_plan_t plan;
    if (!ms_atomic_validate(c, &plan, err, cap)) return false;
    const ms_display_t *old_s = c->current;
    if (ops && ops->check && !ops->check(ops->ctx, old_s, &c->next, &plan, err, cap)) return false;
    if (ops && ops->commit && !ops->commit(ops->ctx, old_s, &c->next, &plan, err, cap)) {
        if (ops->rollback) ops->rollback(ops->ctx, old_s);
        if (!err || !cap || !err[0]) ms_err(err, cap, "hardware commit failed");
        return false;
    }
    *current = c->next;
    if (plan_out) *plan_out = plan;
    if (err && cap) err[0] = 0;
    return true;
}
