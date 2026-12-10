/* WRLD Movie Maker: procedural video, effects, transitions and titles. */
#include "wmm.h"

#define WMM_MAX_PIXELS (16u * 1024u * 1024u)
#define WMM_Q12 4096

const char *const wmm_blend_names[WMM_BLEND_COUNT] = {
    "Normal", "Add", "Overlay", "Screen", "Negative", "Multiply", "Source Alpha"
};
const char *const wmm_fx_names[WMM_FX_COUNT] = {
    "Bloom", "Bleach Bypass", "Brightness / Contrast", "Color Correction",
    "Chromatic Aberration", "Invert", "Mirror", "Lens Flare", "Light Rays",
    "Levels", "Sepia", "CRT", "LCD", "VHS", "Film Grain", "Black & White",
    "Old Film", "Distortion", "Swirl", "Shake", "Deform", "Vignette",
    "Bump Map", "Chroma Key", "Cookie Cutter", "Sharpen",
    "Posterize", "Watercolor", "Gaussian Blur", "Pixelate",
    "Soft Glow", "Color Wash"
};
const char *const wmm_fx_p1_names[WMM_FX_COUNT] = {
    "Threshold", "Amount", "Brightness", "Brightness", "Offset", "Amount",
    "Direction", "Intensity", "Intensity", "Black Point", "Amount", "Intensity",
    "Intensity", "Tracking", "Amount", "Mix", "Amount", "Amplitude", "Amount",
    "Amplitude", "Amplitude", "Intensity", "Strength", "Tolerance", "Scale", "Amount",
    "Levels", "Strength", "Radius", "Block Size", "Intensity", "Mix"
};
const char *const wmm_fx_p2_names[WMM_FX_COUNT] = {
    "Radius", "Contrast", "Contrast", "Saturation", "Vertical Offset", "Use Color",
    "Split", "Source X", "Source X", "White Point", "Tint", "Scanlines",
    "Pixel Size", "Noise", "Size", "Threshold", "Grain", "Frequency", "Radius",
    "Frequency", "Frequency", "Radius", "Light X", "Softness", "Shape", "Radius",
    "Edge Ink", "Saturation", "Mix", "Bevel", "Radius", "Warmth"
};
const char *const wmm_fx_p3_names[WMM_FX_COUNT] = {
    "Strength", "Highlights", "Preserve Alpha", "Hue", "Radial Falloff", "Alpha",
    "Reverse", "Source Y", "Source Y", "Gamma", "Grain", "Curvature",
    "Gap", "Chroma Bleed", "Monochrome", "Dither", "Scratches", "Direction",
    "Direction", "Rotation", "Direction", "Softness", "Light Y", "Spill Suppression",
    "Softness", "Threshold", "Saturation", "Paper Grain", "Vertical", "Grid",
    "Warmth", "Contrast"
};
const char *const wmm_tr_names[WMM_TR_COUNT] = {
    "None", "Crossfade", "Dust", "Shatter", "Wipe", "Flash", "Dissolve",
    "Color Dissolve", "3D Blinds", "3D Cascades", "3D Fly", "Cascades", "Fly",
    "Shuffle", "Barn Door", "Clock Wipe", "Gradient Wipe", "Page Peel", "Portals",
    "Slides", "Spirals", "Splits", "Squeezes", "Star Wipe", "Venetian", "Zooms"
};
const char *const wmm_gen_names[WMM_GEN_COUNT] = {
    "Solid Color", "Gradient", "Noise", "Clouds", "SMPTE Test Card", "EBU Test Card",
    "Plasma", "Starfield", "Checkerboard"
};
const char *const wmm_tanim_names[WMM_TANIM_COUNT] = {
    "None", "Paint Drip", "Explode Outline", "Typewriter", "Fly In, Left",
    "Fly In, Right", "Fly In, Top", "Fly In, Bottom", "Stretch", "Ellipse Wipe",
    "Mirror Reflection", "Scroll Banner", "Scroll Reverse", "Layered Slide", "Credits: Scroll Up",
    "Fade, In and Out", "Newspaper", "Sports Scoreboard", "Subtitle Fade", "Zoom, In",
    "Zoom, Out", "Moving Titles, Layered", "Bounce", "Spin, In", "Scroll, Perspective"
};
const char *const wmm_tpl_names[WMM_TPL_COUNT] = {
    "Lower Third", "Cinematic Title", "XP Movie Maker Classic", "Retro Neon", "End Credits",
    "Documentary Caption", "Action Impact", "Subtitle Bar",
    "Front Page Newspaper", "Sports Scoreboard", "Space Crawl", "Breaking News Ticker",
    "Playful Bounce", "Camcorder Date Stamp"
};

void wmm_fx_defaults(int fx_kind, int32_t *p1, int32_t *p2, int32_t *p3, uint32_t *color)
{
    int32_t a = 500, b = 500, c = 500;
    uint32_t col = 0xFFFFFFFFu;
    switch (fx_kind) {
    case WMM_FX_BLOOM:           a = 580; b = 480; c = 720; col = 0xFFFFF4DCu; break;
    case WMM_FX_BLEACH:          a = 650; b = 420; c = 350; break;
    case WMM_FX_BRIGHT_CONTRAST: a = 120; b = 180; c = 0;   break;
    case WMM_FX_COLOR_CORR:      a = 40;  b = 200; c = 0;   break;
    case WMM_FX_CHROMATIC:       a = 180; b = 0;   c = 700; break;
    case WMM_FX_INVERT:          a = 1000; b = 1;  c = 0;   break;
    case WMM_FX_MIRROR:          a = 0;   b = 500; c = 0;   break;
    case WMM_FX_LENS_FLARE:      a = 720; b = 320; c = 280; col = 0xFFFFE8B8u; break;
    case WMM_FX_LIGHT_RAYS:      a = 720; b = 500; c = 120; break;
    case WMM_FX_LEVELS:          a = 40;  b = 940; c = 60;  break;
    case WMM_FX_SEPIA:           a = 850; b = 0;   c = 120; col = 0xFFFFDFB0u; break;
    case WMM_FX_CRT:             a = 650; b = 580; c = 420; break;
    case WMM_FX_LCD:             a = 750; b = 450; c = 420; break;
    case WMM_FX_VHS:             a = 520; b = 420; c = 650; break;
    case WMM_FX_GRAIN:           a = 280; b = 220; c = 0;   break;
    case WMM_FX_BW:              a = 1000; b = 0;  c = 0;   break;
    case WMM_FX_OLD_FILM:        a = 780; b = 450; c = 620; break;
    case WMM_FX_DISTORTION:      a = 240; b = 320; c = 500; break;
    case WMM_FX_SWIRL:           a = 420; b = 650; c = 500; break;
    case WMM_FX_SHAKE:           a = 300; b = 450; c = 500; break;
    case WMM_FX_DEFORM:          a = 280; b = 320; c = 0;   break;
    case WMM_FX_VIGNETTE:        a = 680; b = 420; c = 550; col = 0xFF000000u; break;
    case WMM_FX_BUMP_MAP:        a = 600; b = 450; c = 450; break;
    case WMM_FX_CHROMA_KEY:      a = 260; b = 220; c = 500; col = 0xFF00C030u; break;
    case WMM_FX_COOKIE:          a = 620; b = 0;   c = 280; col = 0xFF081428u; break;
    case WMM_FX_SHARPEN:         a = 650; b = 280; c = 80;  break;
    case WMM_FX_POSTERIZE:       a = 620; b = 280; c = 150; break;
    case WMM_FX_WATERCOLOR:      a = 680; b = 260; c = 240; break;
    case WMM_FX_BLUR:            a = 420; b = 1000; c = 1000; break;
    case WMM_FX_PIXELATE:        a = 450; b = 320; c = 180; break;
    case WMM_FX_GLOW_DREAM:      a = 620; b = 550; c = 350; col = 0xFFFFECD2u; break;
    case WMM_FX_DUOTONE:         a = 620; b = 150; c = 140; col = 0xFF2878E0u; break;
    default: break;
    }
    if (p1) *p1 = a;
    if (p2) *p2 = b;
    if (p3) *p3 = c;
    if (color) *color = col;
}

void wmm_fx_init_tables(void) { }

static int wmm_clamp(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}
static int32_t wmm_clamp32(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}
static int wmm_abs(int v) { return v < 0 ? -v : v; }
static int wmm_imin(int a, int b) { return a < b ? a : b; }
static int wmm_imax(int a, int b) { return a > b ? a : b; }

static bool wmm_frame_size(int w, int h, size_t *out)
{
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384 ||
        (size_t)w > WMM_MAX_PIXELS / (size_t)h) return false;
    if (out) *out = (size_t)w * (size_t)h;
    return true;
}

static uint32_t wmm_rgba(int r, int g, int b, int a)
{
    return ((uint32_t)wmm_clamp(a, 0, 255) << 24) |
           ((uint32_t)wmm_clamp(r, 0, 255) << 16) |
           ((uint32_t)wmm_clamp(g, 0, 255) << 8) |
           (uint32_t)wmm_clamp(b, 0, 255);
}
static uint32_t wmm_mix(uint32_t a, uint32_t b, int t)
{
    t = wmm_clamp(t, 0, 255);
    return wmm_rgba((int)C_R(a) + ((int)C_R(b) - (int)C_R(a)) * t / 255,
                    (int)C_G(a) + ((int)C_G(b) - (int)C_G(a)) * t / 255,
                    (int)C_B(a) + ((int)C_B(b) - (int)C_B(a)) * t / 255,
                    (int)C_A(a) + ((int)C_A(b) - (int)C_A(a)) * t / 255);
}
static uint32_t wmm_mix_q12(uint32_t a, uint32_t b, int t)
{
    t = wmm_clamp(t, 0, WMM_Q12);
    return wmm_rgba((int)C_R(a) + ((int)C_R(b) - (int)C_R(a)) * t / WMM_Q12,
                    (int)C_G(a) + ((int)C_G(b) - (int)C_G(a)) * t / WMM_Q12,
                    (int)C_B(a) + ((int)C_B(b) - (int)C_B(a)) * t / WMM_Q12,
                    (int)C_A(a) + ((int)C_A(b) - (int)C_A(a)) * t / WMM_Q12);
}
static int wmm_luma(uint32_t c)
{
    return ((int)C_R(c) * 77 + (int)C_G(c) * 150 + (int)C_B(c) * 29) >> 8;
}
static uint32_t wmm_hash(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x;
}
static uint32_t wmm_hash3(int x, int y, uint32_t z)
{
    return wmm_hash((uint32_t)x * 0x9E3779B1u ^ (uint32_t)y * 0x85EBCA77u ^ z);
}
static uint32_t wmm_isqrt(uint32_t v)
{
    uint32_t r = 0, bit = 1u << 30;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return r;
}
static int wmm_floor_div(int v, int d)
{
    if (v >= 0) return v / d;
    return -(int)((-(int64_t)v + d - 1) / d);
}
static int32_t wmm_lerp32(int32_t a, int32_t b, int64_t t, int64_t span)
{
    if (span <= 0) return b;
    int64_t v = (int64_t)a + ((int64_t)b - a) * t / span;
    if (v > 2147483647LL) return 2147483647;
    if (v < (-2147483647LL - 1)) return (-2147483647 - 1);
    return (int32_t)v;
}

bool wmm_scratch_ensure(wmm_scratch_t *sc, int w, int h)
{
    size_t n;
    if (!sc || !wmm_frame_size(w, h, &n)) return false;
    if (sc->w == w && sc->h == h && sc->buf_a && sc->buf_b && sc->buf_c) return true;
    uint32_t *a = (uint32_t *)kmalloc(n * sizeof *a);
    uint32_t *b = (uint32_t *)kmalloc(n * sizeof *b);
    uint32_t *c = (uint32_t *)kmalloc(n * sizeof *c);
    if (!a || !b || !c) {
        if (a) kfree(a);
        if (b) kfree(b);
        if (c) kfree(c);
        return false;
    }
    if (sc->buf_a) kfree(sc->buf_a);
    if (sc->buf_b) kfree(sc->buf_b);
    if (sc->buf_c) kfree(sc->buf_c);
    sc->buf_a = a; sc->buf_b = b; sc->buf_c = c;
    sc->w = w; sc->h = h;
    return true;
}
void wmm_scratch_free(wmm_scratch_t *sc)
{
    if (!sc) return;
    if (sc->buf_a) kfree(sc->buf_a);
    if (sc->buf_b) kfree(sc->buf_b);
    if (sc->buf_c) kfree(sc->buf_c);
    sc->buf_a = sc->buf_b = sc->buf_c = NULL;
    sc->w = sc->h = 0;
}

/* Quarter-wave sine in whole degrees, Q15, interpolated to tenths. */
static int wmm_sin_deg(int deg)
{
    static const int16_t s[91] = {
        0,572,1144,1715,2286,2856,3425,3993,4560,5126,5690,6252,6813,7371,7927,8481,
        9032,9580,10126,10668,11207,11743,12275,12803,13328,13848,14365,14876,15383,15886,
        16384,16877,17364,17847,18324,18795,19260,19720,20173,20621,21063,21498,21926,22347,
        22762,23170,23571,23965,24351,24730,25101,25465,25822,26170,26510,26842,27166,27481,
        27788,28087,28378,28659,28932,29196,29451,29697,29935,30163,30382,30592,30792,30982,
        31164,31335,31498,31651,31794,31928,32051,32166,32270,32365,32449,32524,32588,32643,
        32688,32723,32748,32763,32767
    };
    deg %= 360; if (deg < 0) deg += 360;
    if (deg <= 90) return s[deg];
    if (deg <= 180) return s[180 - deg];
    if (deg <= 270) return -s[deg - 180];
    return -s[360 - deg];
}
static int wmm_sin10(int angle)
{
    angle %= 3600; if (angle < 0) angle += 3600;
    int d = angle / 10, f = angle % 10;
    return wmm_sin_deg(d) + (wmm_sin_deg(d + 1) - wmm_sin_deg(d)) * f / 10;
}
static int wmm_cos10(int angle) { return wmm_sin10((int)(((int64_t)angle + 900) % 3600)); }

static uint32_t wmm_sample(const uint32_t *src, int w, int h, int x, int y, bool clamp_edge)
{
    if (clamp_edge) {
        x = wmm_clamp(x, 0, w - 1); y = wmm_clamp(y, 0, h - 1);
    } else if (x < 0 || y < 0 || x >= w || y >= h) return 0;
    return src[(size_t)y * w + x];
}
static uint32_t wmm_sample_q16(const uint32_t *src, int w, int h, int64_t x, int64_t y)
{
    int64_t ix = x >> 16, iy = y >> 16;
    int fx = (int)(x - (ix << 16)), fy = (int)(y - (iy << 16));
    if (ix < -1 || iy < -1 || ix > w || iy > h) return 0;
    uint32_t c00 = wmm_sample(src, w, h, (int)ix, (int)iy, false);
    uint32_t c10 = wmm_sample(src, w, h, (int)ix + 1, (int)iy, false);
    uint32_t c01 = wmm_sample(src, w, h, (int)ix, (int)iy + 1, false);
    uint32_t c11 = wmm_sample(src, w, h, (int)ix + 1, (int)iy + 1, false);
    uint32_t top = wmm_rgba(((int)C_R(c00) * (65536 - fx) + (int)C_R(c10) * fx) >> 16,
                            ((int)C_G(c00) * (65536 - fx) + (int)C_G(c10) * fx) >> 16,
                            ((int)C_B(c00) * (65536 - fx) + (int)C_B(c10) * fx) >> 16,
                            ((int)C_A(c00) * (65536 - fx) + (int)C_A(c10) * fx) >> 16);
    uint32_t bot = wmm_rgba(((int)C_R(c01) * (65536 - fx) + (int)C_R(c11) * fx) >> 16,
                            ((int)C_G(c01) * (65536 - fx) + (int)C_G(c11) * fx) >> 16,
                            ((int)C_B(c01) * (65536 - fx) + (int)C_B(c11) * fx) >> 16,
                            ((int)C_A(c01) * (65536 - fx) + (int)C_A(c11) * fx) >> 16);
    return wmm_rgba(((int)C_R(top) * (65536 - fy) + (int)C_R(bot) * fy) >> 16,
                    ((int)C_G(top) * (65536 - fy) + (int)C_G(bot) * fy) >> 16,
                    ((int)C_B(top) * (65536 - fy) + (int)C_B(bot) * fy) >> 16,
                    ((int)C_A(top) * (65536 - fy) + (int)C_A(bot) * fy) >> 16);
}

void wmm_pancrop_eval(const wmm_clip_t *c, int32_t local_ms,
                      int32_t *x, int32_t *y, int32_t *zoom, int32_t *rot_deg)
{
    int32_t ox = 0, oy = 0, oz = 1000, orot = 0;
    if (c && c->pc_kfs && c->npc_kfs > 0) {
        int n = c->npc_kfs;
        int before = -1, after = -1;
        for (int i = 0; i < n; i++) {
            int32_t tm = c->pc_kfs[i].time_ms;
            if (tm <= local_ms && (before < 0 || tm > c->pc_kfs[before].time_ms)) before = i;
            if (tm >= local_ms && (after < 0 || tm < c->pc_kfs[after].time_ms)) after = i;
        }
        if (before < 0) before = after;
        if (after < 0) after = before;
        if (before >= 0 && after >= 0) {
            const wmm_pc_kf_t *a = &c->pc_kfs[before], *b = &c->pc_kfs[after];
            int64_t span = (int64_t)b->time_ms - a->time_ms;
            int64_t t = span > 0 ? (int64_t)local_ms - a->time_ms : 0;
            ox = span > 0 ? wmm_lerp32(a->x, b->x, t, span) : a->x;
            oy = span > 0 ? wmm_lerp32(a->y, b->y, t, span) : a->y;
            oz = span > 0 ? wmm_lerp32(a->zoom, b->zoom, t, span) : a->zoom;
            orot = span > 0 ? wmm_lerp32(a->rot_deg, b->rot_deg, t, span) : a->rot_deg;
        }
    }
    if (x) *x = wmm_clamp32(ox, -1000000, 1000000);
    if (y) *y = wmm_clamp32(oy, -1000000, 1000000);
    if (zoom) *zoom = wmm_clamp32(oz, 10, 16000);
    if (rot_deg) *rot_deg = wmm_clamp32(orot, -36000, 36000);
}

void wmm_pancrop_apply(uint32_t *dst, const uint32_t *src, int w, int h,
                       int32_t pan_x, int32_t pan_y, int32_t zoom, int32_t rot_deg)
{
    size_t n;
    if (!dst || !src || !wmm_frame_size(w, h, &n)) return;
    zoom = wmm_clamp32(zoom, 10, 16000);
    pan_x = wmm_clamp32(pan_x, -1000000, 1000000);
    pan_y = wmm_clamp32(pan_y, -1000000, 1000000);
    if (!pan_x && !pan_y && zoom == 1000 && !(rot_deg % 3600)) {
        if (dst != src) memcpy(dst, src, n * sizeof *dst);
        return;
    }
    if (dst == src) return; /* The no-allocation API requires distinct transformed buffers. */
    int sn = wmm_sin10(rot_deg), cs = wmm_cos10(rot_deg);
    int64_t cx = (int64_t)(w - 1) * 32768, cy = (int64_t)(h - 1) * 32768;
    int64_t px = (int64_t)pan_x * w * 65536 / 1000;
    int64_t py = (int64_t)pan_y * h * 65536 / 1000;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int64_t dx = (int64_t)x * 65536 - cx - px;
            int64_t dy = (int64_t)y * 65536 - cy - py;
            int64_t rx = (dx * cs + dy * sn) / 32767;
            int64_t ry = (-dx * sn + dy * cs) / 32767;
            int64_t sx = cx + rx * 1000 / zoom;
            int64_t sy = cy + ry * 1000 / zoom;
            dst[(size_t)y * w + x] = wmm_sample_q16(src, w, h, sx, sy);
        }
    }
}

void wmm_fx_eval(const wmm_fx_inst_t *fx, int32_t local_ms,
                 int32_t *p1, int32_t *p2, int32_t *p3)
{
    int32_t a = 0, b = 0, c = 0;
    if (fx) {
        a = fx->p1; b = fx->p2; c = fx->p3;
        if (fx->kfs && fx->nkfs > 0) {
            int before = -1, after = -1;
            for (int i = 0; i < fx->nkfs; i++) {
                int32_t tm = fx->kfs[i].time_ms;
                if (tm <= local_ms && (before < 0 || tm > fx->kfs[before].time_ms)) before = i;
                if (tm >= local_ms && (after < 0 || tm < fx->kfs[after].time_ms)) after = i;
            }
            if (before < 0) before = after;
            if (after < 0) after = before;
            if (before >= 0 && after >= 0) {
                const wmm_fx_kf_t *ka = &fx->kfs[before], *kb = &fx->kfs[after];
                int64_t span = (int64_t)kb->time_ms - ka->time_ms;
                int64_t t = span > 0 ? (int64_t)local_ms - ka->time_ms : 0;
                if (span > 0) {
                    a = wmm_lerp32(ka->p1, kb->p1, t, span);
                    b = wmm_lerp32(ka->p2, kb->p2, t, span);
                    c = wmm_lerp32(ka->p3, kb->p3, t, span);
                } else { a = ka->p1; b = ka->p2; c = ka->p3; }
            }
        }
    }
    if (p1) *p1 = a;
    if (p2) *p2 = b;
    if (p3) *p3 = c;
}

static int wmm_value_noise(int xq, int yq, uint32_t seed)
{
    int x0 = wmm_floor_div(xq, 256), y0 = wmm_floor_div(yq, 256);
    int fx = xq - x0 * 256, fy = yq - y0 * 256;
    int sx = fx * fx * (768 - 2 * fx) >> 16;
    int sy = fy * fy * (768 - 2 * fy) >> 16;
    int a = wmm_hash3(x0, y0, seed) & 255;
    int b = wmm_hash3(x0 + 1, y0, seed) & 255;
    int c = wmm_hash3(x0, y0 + 1, seed) & 255;
    int d = wmm_hash3(x0 + 1, y0 + 1, seed) & 255;
    int top = a + (b - a) * sx / 256;
    int bot = c + (d - c) * sx / 256;
    return top + (bot - top) * sy / 256;
}

void wmm_gen_render(uint32_t *dst, int w, int h, int kind, uint32_t col1, uint32_t col2,
                    int32_t time_ms, int32_t speed)
{
    size_t n;
    if (!dst || !wmm_frame_size(w, h, &n)) return;
    speed = wmm_clamp32(speed, 0, 1000);
    int32_t tm = (int32_t)((int64_t)time_ms * speed / 1000);
    if (kind == WMM_GEN_SOLID) {
        for (size_t i = 0; i < n; i++) dst[i] = col1;
        return;
    }
    static const uint32_t smpte[7] = {
        0xFFC0C0C0u,0xFFC0C000u,0xFF00C0C0u,0xFF00C000u,0xFFC000C0u,0xFFC00000u,0xFF0000C0u
    };
    static const uint32_t ebu[8] = {
        0xFFFFFFFFu,0xFFFFFF00u,0xFF00FFFFu,0xFF00FF00u,0xFFFF00FFu,0xFFFF0000u,0xFF0000FFu,0xFF000000u
    };
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            size_t i = (size_t)y * w + x;
            uint32_t c = col1;
            switch (kind) {
            case WMM_GEN_GRADIENT:
                c = wmm_mix(col1, col2, h > 1 ? y * 255 / (h - 1) : 0);
                break;
            case WMM_GEN_NOISE:
                c = wmm_mix(col1, col2, wmm_hash3(x, y, (uint32_t)(tm / 33)) & 255);
                break;
            case WMM_GEN_CLOUDS: {
                int scale = wmm_imax(16, wmm_imin(w, h) / 3);
                int xq = x * 256 * 64 / scale + tm / 9;
                int yq = y * 256 * 64 / scale - tm / 13;
                int v = wmm_value_noise(xq / 4, yq / 4, 17) * 16;
                v += wmm_value_noise(xq / 2, yq / 2, 29) * 8;
                v += wmm_value_noise(xq, yq, 43) * 4;
                v += wmm_value_noise(xq * 2, yq * 2, 61) * 2;
                c = wmm_mix(col1, col2, v / 30);
                break;
            }
            case WMM_GEN_TESTCARD_SMPTE:
                if (y < h * 2 / 3) c = smpte[wmm_imin(6, x * 7 / w)];
                else if (y < h * 3 / 4) {
                    static const uint32_t mid[7] = {0xFF0000C0u,0xFF131313u,0xFFC000C0u,0xFF131313u,0xFF00C0C0u,0xFF131313u,0xFFC0C0C0u};
                    c = mid[wmm_imin(6, x * 7 / w)];
                } else {
                    int q = x * 4 / w;
                    if (q == 0) c = x * 16 < w ? 0xFF00214Cu : 0xFFFFFFFFu;
                    else if (q == 1) c = 0xFF131313u;
                    else if (q == 2) c = 0xFF100010u;
                    else c = (wmm_hash(x / wmm_imax(1, w / 40)) & 1) ? 0xFF080808u : 0xFF181818u;
                }
                break;
            case WMM_GEN_TESTCARD_EBU:
                if (y < h * 3 / 4) c = ebu[wmm_imin(7, x * 8 / w)];
                else if (y < h * 7 / 8) c = (x < w / 2) ? 0xFF000000u : 0xFFFFFFFFu;
                else c = (x < w / 3) ? 0xFF000000u : x < 2 * w / 3 ? 0xFF808080u : 0xFFFFFFFFu;
                break;
            case WMM_GEN_PLASMA: {
                int v = wmm_sin10(x * 3600 / wmm_imax(1, w) + tm / 4);
                v += wmm_sin10(y * 3600 / wmm_imax(1, h) - tm / 5);
                v += wmm_sin10((x + y) * 1800 / wmm_imax(1, w + h) + tm / 7);
                c = wmm_mix(col1, col2, wmm_clamp((v + 98301) * 255 / 196602, 0, 255));
                break;
            }
            case WMM_GEN_STARFIELD: {
                c = wmm_mix(col1, 0, 180);
                for (int l = 0; l < 3; l++) {
                    int cell = 19 + l * 17;
                    int xx = x + (int)(tm * (l + 1) / (18 + l * 8));
                    int gx = wmm_floor_div(xx, cell), gy = wmm_floor_div(y, cell);
                    uint32_t r = wmm_hash3(gx, gy, 0x51EDu + l);
                    int sx = gx * cell + (int)(r % (uint32_t)cell);
                    int sy = gy * cell + (int)((r >> 8) % (uint32_t)cell);
                    int dx = xx - sx, dy = y - sy;
                    int rad = (r & 0x8000u) ? 1 : 0;
                    if (wmm_abs(dx) <= rad && wmm_abs(dy) <= rad)
                        c = wmm_mix(c, col2, 120 + (int)((r >> 16) & 135));
                }
                break;
            }
            case WMM_GEN_CHECKER: {
                int cell = wmm_imax(2, wmm_imin(w, h) / 8);
                int xx = x + tm / 30;
                c = ((wmm_floor_div(xx, cell) + wmm_floor_div(y, cell)) & 1) ? col2 : col1;
                break;
            }
            default: break;
            }
            dst[i] = c;
        }
    }
}

static uint32_t wmm_over(uint32_t d, uint32_t s, int opacity)
{
    int sa = (int)C_A(s) * wmm_clamp(opacity, 0, 255) / 255;
    if (!sa) return d;
    int da = C_A(d), oa = sa + da * (255 - sa) / 255;
    if (!oa) return 0;
    int back = da * (255 - sa) / 255;
    int r = ((int)C_R(s) * sa + (int)C_R(d) * back) / oa;
    int g = ((int)C_G(s) * sa + (int)C_G(d) * back) / oa;
    int b = ((int)C_B(s) * sa + (int)C_B(d) * back) / oa;
    return wmm_rgba(r, g, b, oa);
}
static uint32_t wmm_hue(uint32_t c, int deg)
{
    if (!deg) return c;
    int r = C_R(c), g = C_G(c), b = C_B(c);
    int mx = wmm_imax(r, wmm_imax(g, b)), mn = wmm_imin(r, wmm_imin(g, b));
    int d = mx - mn, h = 0;
    if (!d) return c;
    if (mx == r) h = 60 * (g - b) / d;
    else if (mx == g) h = 120 + 60 * (b - r) / d;
    else h = 240 + 60 * (r - g) / d;
    h = (h + deg) % 360; if (h < 0) h += 360;
    int s = mx ? d * 255 / mx : 0, v = mx;
    int region = h / 60, rem = (h % 60) * 255 / 60;
    int p = v * (255 - s) / 255;
    int q = v * (255 - s * rem / 255) / 255;
    int t = v * (255 - s * (255 - rem) / 255) / 255;
    switch (region) {
    case 0: r = v; g = t; b = p; break;
    case 1: r = q; g = v; b = p; break;
    case 2: r = p; g = v; b = t; break;
    case 3: r = p; g = q; b = v; break;
    case 4: r = t; g = p; b = v; break;
    default: r = v; g = p; b = q; break;
    }
    return wmm_rgba(r, g, b, C_A(c));
}
static uint32_t wmm_sepia(uint32_t c, int amount, uint32_t tint)
{
    int y = wmm_luma(c);
    uint32_t s = wmm_rgba(y * 110 / 100, y * 91 / 100, y * 65 / 100, C_A(c));
    if (C_A(tint) && (tint & 0xFFFFFFu)) {
        s = wmm_rgba((int)C_R(s) * C_R(tint) / 255,
                     (int)C_G(s) * C_G(tint) / 255,
                     (int)C_B(s) * C_B(tint) / 255, C_A(c));
    }
    return wmm_mix(c, s, amount * 255 / 1000);
}

static int wmm_smoothstep(int t)
{
    t = wmm_clamp(t, 0, 255);
    return t * t * (765 - 2 * t) / (255 * 255);
}

static void wmm_fx_bloom_separable(uint32_t *buf, uint32_t *tmp, int w, int h,
                                   int32_t p1, int32_t p2, int32_t p3, uint32_t tint)
{
    int threshold = wmm_clamp32(p1, 0, 1000) * 245 / 1000;
    int rad = 2 + wmm_clamp32(p2, 0, 1000) * 8 / 1000;
    int strength = wmm_clamp32(p3, 0, 2000);
    int tr = (tint & 0xFFFFFFu) ? (int)C_R(tint) : 255;
    int tg = (tint & 0xFFFFFFu) ? (int)C_G(tint) : 255;
    int tb = (tint & 0xFFFFFFu) ? (int)C_B(tint) : 255;
    int knee = 36;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int sr = 0, sg = 0, sb = 0, sw = 0;
            for (int xx = -rad; xx <= rad; xx++) {
                int wt = rad + 1 - wmm_abs(xx);
                uint32_t q = wmm_sample(buf, w, h, x + xx, y, true);
                int lum = wmm_luma(q);
                int br = lum - (threshold - knee);
                if (br > 0) {
                    int f = br < knee * 2 ? (br * br) / (4 * knee) : (lum - threshold);
                    f = wmm_clamp(f * 255 / wmm_imax(1, 255 - threshold), 0, 255);
                    sr += (int)C_R(q) * f * wt;
                    sg += (int)C_G(q) * f * wt;
                    sb += (int)C_B(q) * f * wt;
                }
                sw += wt;
            }
            int denom = wmm_imax(1, sw * 255);
            tmp[(size_t)y * w + x] = wmm_rgba(sr / denom, sg / denom, sb / denom, 255);
        }
    }
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int sr = 0, sg = 0, sb = 0, sw = 0;
            for (int yy = -rad; yy <= rad; yy++) {
                int wt = rad + 1 - wmm_abs(yy);
                uint32_t q = wmm_sample(tmp, w, h, x, y + yy, true);
                sr += (int)C_R(q) * wt;
                sg += (int)C_G(q) * wt;
                sb += (int)C_B(q) * wt;
                sw += wt;
            }
            size_t i = (size_t)y * w + x;
            uint32_t o = buf[i];
            int gr = (sr / sw) * tr / 255 * strength / 650;
            int gg = (sg / sw) * tg / 255 * strength / 650;
            int gb = (sb / sw) * tb / 255 * strength / 650;
            /* Screen-like soft additive lift to avoid harsh clipping */
            int r = (int)C_R(o) + gr * (255 - (int)C_R(o) / 3) / 255;
            int g = (int)C_G(o) + gg * (255 - (int)C_G(o) / 3) / 255;
            int b = (int)C_B(o) + gb * (255 - (int)C_B(o) / 3) / 255;
            buf[i] = wmm_rgba(r, g, b, C_A(o));
        }
    }
}

static void wmm_fx_blur_separable(uint32_t *buf, uint32_t *tmp, int w, int h,
                                  int32_t p1, int32_t p2, int32_t p3)
{
    int rx = 1 + wmm_clamp32(p1, 0, 1000) * 9 / 1000;
    int mix_amt = wmm_clamp32(p2, 0, 1000) * 255 / 1000;
    int ry = rx * wmm_clamp32(p3, 0, 1000) / 1000;
    if (!mix_amt) return;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int sr = 0, sg = 0, sb = 0, sa = 0, sw = 0;
            for (int xx = -rx; xx <= rx; xx++) {
                int wt = rx + 1 - wmm_abs(xx);
                uint32_t q = wmm_sample(buf, w, h, x + xx, y, true);
                sr += (int)C_R(q) * wt; sg += (int)C_G(q) * wt;
                sb += (int)C_B(q) * wt; sa += (int)C_A(q) * wt; sw += wt;
            }
            tmp[(size_t)y * w + x] = wmm_rgba(sr / sw, sg / sw, sb / sw, sa / sw);
        }
    }
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int sr = 0, sg = 0, sb = 0, sa = 0, sw = 0;
            for (int yy = -ry; yy <= ry; yy++) {
                int wt = ry + 1 - wmm_abs(yy);
                uint32_t q = wmm_sample(tmp, w, h, x, y + yy, true);
                sr += (int)C_R(q) * wt; sg += (int)C_G(q) * wt;
                sb += (int)C_B(q) * wt; sa += (int)C_A(q) * wt; sw += wt;
            }
            size_t i = (size_t)y * w + x;
            uint32_t bl = wmm_rgba(sr / sw, sg / sw, sb / sw, sa / sw);
            buf[i] = mix_amt >= 255 ? bl : wmm_mix(buf[i], bl, mix_amt);
        }
    }
}

static void wmm_fx_glow_dream(uint32_t *buf, uint32_t *tmp, int w, int h,
                              int32_t p1, int32_t p2, int32_t p3, uint32_t tint)
{
    int intensity = wmm_clamp32(p1, 0, 1000);
    int rad = 2 + wmm_clamp32(p2, 0, 1000) * 8 / 1000;
    int warmth = wmm_clamp32(p3, -1000, 1000);
    int tr = (tint & 0xFFFFFFu) ? (int)C_R(tint) : 255;
    int tg = (tint & 0xFFFFFFu) ? (int)C_G(tint) : 244;
    int tb = (tint & 0xFFFFFFu) ? (int)C_B(tint) : 225;
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int sr = 0, sg = 0, sb = 0, sw = 0;
            for (int xx = -rad; xx <= rad; xx++) {
                int wt = rad + 1 - wmm_abs(xx);
                uint32_t q = wmm_sample(buf, w, h, x + xx, y, true);
                sr += (int)C_R(q) * wt; sg += (int)C_G(q) * wt; sb += (int)C_B(q) * wt; sw += wt;
            }
            tmp[(size_t)y * w + x] = wmm_rgba(sr / sw, sg / sw, sb / sw, 255);
        }
    }
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int sr = 0, sg = 0, sb = 0, sw = 0;
            for (int yy = -rad; yy <= rad; yy++) {
                int wt = rad + 1 - wmm_abs(yy);
                uint32_t q = wmm_sample(tmp, w, h, x, y + yy, true);
                sr += (int)C_R(q) * wt; sg += (int)C_G(q) * wt; sb += (int)C_B(q) * wt; sw += wt;
            }
            size_t i = (size_t)y * w + x;
            uint32_t o = buf[i];
            int br = (sr / sw) * tr / 255 + warmth * 24 / 1000;
            int bg = (sg / sw) * tg / 255 + warmth * 8 / 1000;
            int bb = (sb / sw) * tb / 255 - warmth * 20 / 1000;
            br = wmm_clamp(br, 0, 255); bg = wmm_clamp(bg, 0, 255); bb = wmm_clamp(bb, 0, 255);
            int dr = C_R(o), dg = C_G(o), db = C_B(o);
            int nr = 255 - (255 - dr) * (255 - br) / 255;
            int ng = 255 - (255 - dg) * (255 - bg) / 255;
            int nb = 255 - (255 - db) * (255 - bb) / 255;
            buf[i] = wmm_mix(o, wmm_rgba(nr, ng, nb, C_A(o)), intensity * 210 / 1000);
        }
    }
}

void wmm_fx_apply(uint32_t *buf, uint32_t *tmp, int w, int h,
                  const wmm_fx_inst_t *fx, int32_t local_ms)
{
    size_t n;
    if (!buf || !fx || !fx->enabled || fx->kind < 0 || fx->kind >= WMM_FX_COUNT ||
        !wmm_frame_size(w, h, &n)) return;
    int32_t p1, p2, p3;
    wmm_fx_eval(fx, local_ms, &p1, &p2, &p3);
    int kind = fx->kind;
    if (kind == WMM_FX_BLOOM) {
        if (!tmp || tmp == buf) return;
        wmm_fx_bloom_separable(buf, tmp, w, h, p1, p2, p3, fx->color);
        return;
    }
    if (kind == WMM_FX_BLUR) {
        if (!tmp || tmp == buf) return;
        wmm_fx_blur_separable(buf, tmp, w, h, p1, p2, p3);
        return;
    }
    if (kind == WMM_FX_GLOW_DREAM) {
        if (!tmp || tmp == buf) return;
        wmm_fx_glow_dream(buf, tmp, w, h, p1, p2, p3, fx->color);
        return;
    }
    bool source = kind == WMM_FX_CHROMATIC || kind == WMM_FX_MIRROR ||
                  kind == WMM_FX_LIGHT_RAYS || kind == WMM_FX_CRT ||
                  kind == WMM_FX_LCD || kind == WMM_FX_VHS || kind == WMM_FX_DISTORTION ||
                  kind == WMM_FX_SWIRL || kind == WMM_FX_SHAKE || kind == WMM_FX_DEFORM ||
                  kind == WMM_FX_BUMP_MAP || kind == WMM_FX_SHARPEN ||
                  kind == WMM_FX_POSTERIZE || kind == WMM_FX_WATERCOLOR ||
                  kind == WMM_FX_PIXELATE;
    if (source) {
        if (!tmp || tmp == buf) return;
        memcpy(tmp, buf, n * sizeof *tmp);
    }
    uint8_t lvl_lut[256];
    if (kind == WMM_FX_LEVELS) {
        int lo = wmm_clamp32(p1, 0, 999) * 255 / 1000;
        int hi = wmm_clamp32(p2, 1, 1000) * 255 / 1000;
        if (hi <= lo) hi = wmm_imin(255, lo + 1);
        int gamma = wmm_clamp32(p3, -1000, 1000);
        for (int v = 0; v < 256; v++) {
            int u = wmm_clamp((v - lo) * 255 / wmm_imax(1, hi - lo), 0, 255);
            if (gamma > 0) {
                int bright_curve = (int)wmm_isqrt((uint32_t)u * 255u);
                u = u + (bright_curve - u) * gamma / 1000;
            } else if (gamma < 0) {
                int dark_curve = u * u / 255;
                u = u + (dark_curve - u) * (-gamma) / 1000;
            }
            lvl_lut[v] = (uint8_t)wmm_clamp(u, 0, 255);
        }
    }
    int amount = wmm_clamp32(p1, 0, 1000);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            size_t i = (size_t)y * w + x;
            uint32_t c = buf[i], o = source ? tmp[i] : c;
            int r = C_R(o), g = C_G(o), b = C_B(o), a = C_A(o);
            switch (kind) {
            case WMM_FX_BLEACH: {
                int yv = wmm_luma(o);
                int contrast = 115 + wmm_clamp32(p2, -1000, 1000) * 90 / 1000;
                int hi_lift = wmm_clamp32(p3, 0, 1000) * 32 / 1000;
                /* Overlay luma onto RGB for authentic silver-retention bleach bypass */
                int or_ = r < 128 ? 2 * r * yv / 255 : 255 - 2 * (255 - r) * (255 - yv) / 255;
                int og_ = g < 128 ? 2 * g * yv / 255 : 255 - 2 * (255 - g) * (255 - yv) / 255;
                int ob_ = b < 128 ? 2 * b * yv / 255 : 255 - 2 * (255 - b) * (255 - yv) / 255;
                or_ = yv + (or_ - yv) * 45 / 100;
                og_ = yv + (og_ - yv) * 45 / 100;
                ob_ = yv + (ob_ - yv) * 45 / 100;
                or_ = (or_ - 128) * contrast / 100 + 128 + (yv > 180 ? hi_lift : 0);
                og_ = (og_ - 128) * contrast / 100 + 128 + (yv > 180 ? hi_lift : 0);
                ob_ = (ob_ - 128) * contrast / 100 + 128 + (yv > 180 ? hi_lift : 0);
                c = wmm_mix(o, wmm_rgba(or_, og_, ob_, a), amount * 255 / 1000);
                break;
            }
            case WMM_FX_BRIGHT_CONTRAST: {
                int bright = wmm_clamp32(p1, -1000, 1000) * 128 / 1000;
                int contrast = wmm_clamp32(p2, -1000, 1000);
                contrast = 256 + contrast * 256 / 1000;
                r = (r - 128) * contrast / 256 + 128 + bright;
                g = (g - 128) * contrast / 256 + 128 + bright;
                b = (b - 128) * contrast / 256 + 128 + bright;
                c = wmm_rgba(r, g, b, a);
                break;
            }
            case WMM_FX_COLOR_CORR: {
                int bright = wmm_clamp32(p1, -1000, 1000) * 128 / 1000;
                int sat = 100 + wmm_clamp32(p2, -1000, 1000) / 10;
                int yv = wmm_luma(o);
                r = yv + (r - yv) * sat / 100 + bright;
                g = yv + (g - yv) * sat / 100 + bright;
                b = yv + (b - yv) * sat / 100 + bright;
                c = wmm_hue(wmm_rgba(r, g, b, a), wmm_clamp32(p3, -1000, 1000) * 180 / 1000);
                break;
            }
            case WMM_FX_CHROMATIC: {
                int base_off = wmm_clamp32(p1, -1000, 1000) * wmm_imax(w, h) / 6000;
                int voff = wmm_clamp32(p2, -1000, 1000) * h / 6000;
                int radial = wmm_clamp32(p3, 0, 1000);
                int dx = x - w / 2, dy = y - h / 2;
                int rx = base_off, ry = voff;
                if (radial > 0) {
                    int rdx = dx * base_off / wmm_imax(1, w / 2);
                    int rdy = dy * base_off / wmm_imax(1, h / 2);
                    rx = base_off + (rdx - base_off) * radial / 1000;
                    ry = voff + (rdy - voff) * radial / 1000;
                }
                uint32_t cr = wmm_sample(tmp, w, h, x + rx, y + ry, true);
                uint32_t cb = wmm_sample(tmp, w, h, x - rx, y - ry, true);
                c = wmm_rgba(C_R(cr), g, C_B(cb), a);
                break;
            }
            case WMM_FX_INVERT:
                if (p2) {
                    uint32_t q = wmm_rgba(255 - r, 255 - g, 255 - b, a);
                    c = wmm_mix(o, q, amount * 255 / 1000);
                } else c = wmm_mix(o, wmm_rgba(255 - r, 255 - g, 255 - b, a), 255);
                break;
            case WMM_FX_MIRROR: {
                bool vertical = p1 >= 500;
                bool rev = p3 >= 500;
                int split = wmm_clamp32(p2, 0, 1000);
                if (vertical) {
                    int sy = h - 1 - y;
                    if (split > 0 && split < 1000) {
                        int cut = split * h / 1000;
                        if (!rev) sy = y < cut ? y : wmm_clamp(2 * cut - 1 - y, 0, h - 1);
                        else      sy = y >= cut ? y : wmm_clamp(2 * cut - 1 - y, 0, h - 1);
                    }
                    c = wmm_sample(tmp, w, h, x, sy, true);
                } else {
                    int sx = w - 1 - x;
                    if (split > 0 && split < 1000) {
                        int cut = split * w / 1000;
                        if (!rev) sx = x < cut ? x : wmm_clamp(2 * cut - 1 - x, 0, w - 1);
                        else      sx = x >= cut ? x : wmm_clamp(2 * cut - 1 - x, 0, w - 1);
                    }
                    c = wmm_sample(tmp, w, h, sx, y, true);
                }
                break;
            }
            case WMM_FX_LENS_FLARE: {
                int cx = (p2 || p3) ? wmm_clamp32(p2, -500, 1500) * w / 1000 : w / 3;
                int cy = (p2 || p3) ? wmm_clamp32(p3, -500, 1500) * h / 1000 : h / 3;
                int rad = wmm_imax(6, wmm_imin(w, h) / 4);
                int64_t dx = x - cx, dy = y - cy;
                int64_t d2 = dx * dx + dy * dy;
                int d = (int)wmm_isqrt((uint32_t)wmm_imin(0x7FFFFFFF, (int)d2));
                /* Hot core + soft outer halo */
                int core = d < rad / 3 ? (rad / 3 - d) * 255 / wmm_imax(1, rad / 3) : 0;
                core = core * core / 255;
                int halo = d < rad * 2 ? (rad * 2 - d) * 180 / (rad * 2) : 0;
                halo = halo * halo / 255;
                /* Anamorphic horizontal streak */
                int ady = wmm_abs((int)dy), adx = wmm_abs((int)dx);
                int streak = 0;
                if (ady < rad / 5) {
                    int vy = (rad / 5 - ady) * 255 / wmm_imax(1, rad / 5);
                    int vx = wmm_clamp(255 - adx * 255 / wmm_imax(1, w * 2 / 3), 0, 255);
                    streak = vy * vy / 255 * vx / 255;
                }
                /* Subtle rainbow ring around source */
                int rd = wmm_abs(d - rad);
                int ring = rd < rad / 8 ? (rad / 8 - rd) * 75 / wmm_imax(1, rad / 8) : 0;
                /* 3 optical iris ghosts along the axis through frame center */
                int gr = 0, gg = 0, gb = 0;
                int vx0 = w / 2 - cx, vy0 = h / 2 - cy;
                static const int gpos[3] = { 65, 135, 195 };
                static const int grad[3] = { 18, 28, 14 };
                for (int gi = 0; gi < 3; gi++) {
                    int gx = cx + vx0 * gpos[gi] / 100;
                    int gy = cy + vy0 * gpos[gi] / 100;
                    int grd = wmm_imax(4, wmm_imin(w, h) * grad[gi] / 240);
                    int64_t gd2 = (int64_t)(x - gx) * (x - gx) + (int64_t)(y - gy) * (y - gy);
                    if (gd2 < (int64_t)grd * grd) {
                        int gd = (int)wmm_isqrt((uint32_t)gd2);
                        int gv = (grd - gd) * 65 / grd;
                        if (gi == 0) { gr += gv; gg += gv * 3 / 4; gb += gv / 2; }
                        else if (gi == 1) { gr += gv / 2; gg += gv; gb += gv * 5 / 4; }
                        else { gr += gv * 5 / 4; gg += gv / 2; gb += gv; }
                    }
                }
                uint32_t fc = (fx->color & 0xFFFFFFu) ? fx->color : 0xFFFFE8B8u;
                int base_v = (core + halo + ring) * amount / 1000;
                int st_v = streak * amount / 1000;
                int ar = (int)C_R(fc) * base_v / 255 + st_v * 160 / 255 + gr * amount / 1000;
                int ag = (int)C_G(fc) * base_v / 255 + st_v * 220 / 255 + gg * amount / 1000;
                int ab = (int)C_B(fc) * base_v / 255 + st_v * 255 / 255 + gb * amount / 1000;
                c = wmm_rgba(r + ar, g + ag, b + ab, a);
                break;
            }
            case WMM_FX_LIGHT_RAYS: {
                int cx = (p2 || p3) ? wmm_clamp32(p2, -500, 1500) * w / 1000 : w / 2;
                int cy = (p2 || p3) ? wmm_clamp32(p3, -500, 1500) * h / 1000 : h / 8;
                int sr = 0, sg = 0, sb = 0, wt = 256, wsum = 0;
                for (int k = 1; k <= 14; k++) {
                    uint32_t q = wmm_sample(tmp, w, h, x + (cx - x) * k / 18, y + (cy - y) * k / 18, true);
                    int lum = wmm_luma(q);
                    if (lum > 96) {
                        int br = (lum - 96) * 255 / 159;
                        sr += (int)C_R(q) * br * wt / 255;
                        sg += (int)C_G(q) * br * wt / 255;
                        sb += (int)C_B(q) * br * wt / 255;
                    }
                    wsum += wt;
                    wt = wt * 88 / 100;
                }
                int div = wmm_imax(1, wsum * 550);
                c = wmm_rgba(r + sr * amount / div, g + sg * amount / div, b + sb * amount / div, a);
                break;
            }
            case WMM_FX_LEVELS:
                c = wmm_rgba(lvl_lut[r], lvl_lut[g], lvl_lut[b], a);
                break;
            case WMM_FX_SEPIA:
                c = wmm_sepia(o, amount, p2 ? fx->color : 0);
                if (p3) {
                    int grain = (int)(wmm_hash3(x, y, (uint32_t)local_ms) & 31) - 15;
                    c = wmm_rgba(C_R(c) + grain * p3 / 1000, C_G(c) + grain * p3 / 1000,
                                 C_B(c) + grain * p3 / 1000, C_A(c));
                }
                break;
            case WMM_FX_CRT: {
                int curv = wmm_clamp32(p3, 0, 1000);
                int nx = (x - w / 2) * 256 / wmm_imax(1, w / 2);
                int ny = (y - h / 2) * 256 / wmm_imax(1, h / 2);
                int r2 = (nx * nx + ny * ny) >> 8; /* 0..512 */
                int warp = 256 + r2 * curv / 3200;
                int sx = w / 2 + (x - w / 2) * warp / 256;
                int sy = h / 2 + (y - h / 2) * warp / 256;
                if (sx < 0 || sy < 0 || sx >= w || sy >= h) {
                    c = wmm_rgba(6, 8, 12, a);
                    break;
                }
                uint32_t q = wmm_sample(tmp, w, h, sx, sy, true);
                r = C_R(q); g = C_G(q); b = C_B(q);
                /* Scanline darkness modulated by pixel brightness (brighter phosphors bloom wider) */
                int lum = wmm_luma(q);
                int scan_str = wmm_clamp32(p2, 0, 1000);
                if (y & 1) {
                    int dark = scan_str * (255 - lum / 2) / 1600;
                    r = r * (255 - dark) / 255;
                    g = g * (255 - dark) / 255;
                    b = b * (255 - dark) / 255;
                }
                /* Subtle RGB aperture grille phosphor triads */
                int ph = amount * 28 / 1000;
                int slot = x % 3;
                r += (slot == 0 ? ph : -ph / 3);
                g += (slot == 1 ? ph : -ph / 3);
                b += (slot == 2 ? ph : -ph / 3);
                /* Gentle CRT corner vignette */
                int vig = wmm_clamp((r2 - 140) * amount / 1800, 0, 160);
                r = r * (255 - vig) / 255;
                g = g * (255 - vig) / 255;
                b = b * (255 - vig) / 255;
                c = wmm_rgba(r, g, b, a);
                break;
            }
            case WMM_FX_LCD: {
                int cell = 1 + wmm_clamp32(p2, 0, 1000) * 4 / 1000;
                uint32_t q = wmm_sample(tmp, w, h, x / cell * cell, y / cell * cell, true);
                r = C_R(q); g = C_G(q); b = C_B(q);
                int gap = (x % cell == cell - 1 || y % cell == cell - 1) ? p3 * 100 / 1000 : 0;
                c = wmm_rgba(r - gap, g - gap, b - gap, a);
                c = wmm_mix(o, c, amount * 255 / 1000);
                break;
            }
            case WMM_FX_VHS: {
                int frame_id = local_ms / 33;
                int tear_y = (int)((uint32_t)(frame_id * 7) % (uint32_t)wmm_imax(1, h));
                int dy_tear = wmm_abs(y - tear_y);
                int shift = wmm_sin10(y * 73 + local_ms / 4) * amount / 240000;
                if (dy_tear < wmm_imax(4, h / 22)) {
                    shift += (wmm_imax(4, h / 22) - dy_tear) * amount / 700;
                }
                /* Head-switching distortion band along bottom few lines */
                if (y > h - wmm_imax(4, h / 28)) {
                    shift += ((int)(wmm_hash((uint32_t)(frame_id * 31 + y)) % 13) - 6) * amount / 600;
                }
                int bleed = 1 + wmm_clamp32(p3, 0, 1000) * 5 / 1000;
                uint32_t qy = wmm_sample(tmp, w, h, x + shift, y, true);
                uint32_t qr = wmm_sample(tmp, w, h, x + shift + bleed, y, true);
                uint32_t qb = wmm_sample(tmp, w, h, x + shift - bleed, y, true);
                int noise = ((int)(wmm_hash3(x, y, (uint32_t)frame_id) & 63) - 31) * wmm_clamp32(p2, 0, 1000) / 850;
                r = (C_R(qy) + C_R(qr) * 2) / 3 + noise;
                g = C_G(qy) + noise;
                b = (C_B(qy) + C_B(qb) * 2) / 3 + noise;
                /* Occasional bright horizontal tape snow dropouts */
                uint32_t dh = wmm_hash3(x / 10, y, (uint32_t)frame_id + 99u);
                if (dy_tear < 3 && (dh & 15u) == 0) { r += 70; g += 70; b += 70; }
                else if ((dh & 2047u) < (uint32_t)(wmm_clamp32(p2, 0, 1000) / 140)) { r = 235; g = 235; b = 235; }
                c = wmm_rgba(r, g, b, a);
                break;
            }
            case WMM_FX_GRAIN: {
                int sz = 1 + wmm_clamp32(p2, 0, 1000) * 3 / 1000;
                int v = (int)(wmm_hash3(x / sz, y / sz, (uint32_t)(local_ms / 20)) & 255) - 128;
                v = v * amount / 1000;
                if (p3) { int yv = wmm_luma(o) + v; c = wmm_rgba(yv, yv, yv, a); }
                else c = wmm_rgba(r + v, g + v, b + v, a);
                break;
            }
            case WMM_FX_BW: {
                int yv = wmm_luma(o);
                if (p2) yv = yv >= wmm_clamp32(p2, 0, 1000) * 255 / 1000 ? 255 : 0;
                if (p3 && ((x + y) & 1)) yv = wmm_clamp(yv + ((wmm_hash3(x, y, 0) & 1) ? 12 : -12), 0, 255);
                c = wmm_mix(o, wmm_rgba(yv, yv, yv, a), amount * 255 / 1000);
                break;
            }
            case WMM_FX_OLD_FILM: {
                int fid = local_ms / 55;
                uint32_t q = wmm_sepia(o, 720 + amount * 280 / 1000, 0);
                int flicker = (int)(wmm_hash((uint32_t)fid) & 31) - 15;
                int grain = (int)(wmm_hash3(x, y, (uint32_t)(local_ms / 33)) & 63) - 31;
                int v = (flicker + grain * wmm_clamp32(p2, 0, 1000) / 850) * amount / 1000;
                r = (int)C_R(q) + v; g = (int)C_G(q) + v; b = (int)C_B(q) + v;
                /* Soft projector gate vignette */
                int64_t dx = (x - w / 2) * 256 / wmm_imax(1, w / 2);
                int64_t dy = (y - h / 2) * 256 / wmm_imax(1, h / 2);
                int vd = (int)wmm_isqrt((uint32_t)(dx * dx + dy * dy));
                int vig = wmm_clamp((vd - 150) * amount / 1400, 0, 150);
                r = r * (255 - vig) / 255; g = g * (255 - vig) / 255; b = b * (255 - vig) / 255;
                /* Drifting vertical scratches + dust flecks */
                int scr = wmm_clamp32(p3, 0, 1000);
                if (scr > 0) {
                    for (int si = 0; si < 3; si++) {
                        int sx = (int)(wmm_hash((uint32_t)(fid / (2 + si) + 77 + si * 19)) % (unsigned)w);
                        if (wmm_abs(x - sx) == 0 && ((wmm_hash((uint32_t)(fid + si * 7)) & 3u) != 0)) {
                            int s_alpha = 60 + scr / 8;
                            r = r + (225 - r) * s_alpha / 255;
                            g = g + (210 - g) * s_alpha / 255;
                            b = b + (175 - b) * s_alpha / 255;
                        }
                    }
                    uint32_t dust = wmm_hash3(x / 3, y / 3, (uint32_t)fid + 333u);
                    if ((dust & 4095u) < (uint32_t)(scr / 220)) {
                        r = r / 3; g = g / 3; b = b / 3;
                    }
                }
                c = wmm_mix(o, wmm_rgba(r, g, b, a), amount * 255 / 1000);
                break;
            }
            case WMM_FX_DISTORTION: {
                int freq = 1 + wmm_clamp32(p2, 0, 1000) * 15 / 1000;
                int amp = wmm_clamp32(p1, -1000, 1000) * wmm_imin(w, h) / 10000;
                int sx = x + wmm_sin10(y * 3600 * freq / wmm_imax(1, h) + local_ms / 4) * amp / 32767;
                int sy = y;
                if (p3 >= 0) sy += wmm_sin10(x * 3600 * freq / wmm_imax(1, w) - local_ms / 5) * amp / 32767;
                c = wmm_sample(tmp, w, h, sx, sy, true);
                break;
            }
            case WMM_FX_SWIRL: {
                int cx = w / 2, cy = h / 2, dx = x - cx, dy = y - cy;
                int radius = wmm_imax(1, wmm_imin(w, h) * wmm_clamp32(p2, 1, 1000) / 2000);
                int64_t d2 = (int64_t)dx * dx + (int64_t)dy * dy;
                if (d2 < (int64_t)radius * radius) {
                    int d = (int)wmm_isqrt((uint32_t)wmm_imin(0x7FFFFFFF, (int)d2));
                    int ang = amount * 3 * (radius - d) / radius;
                    if (p3 < 0) ang = -ang;
                    int sn = wmm_sin10(ang), cs = wmm_cos10(ang);
                    int sx = cx + (dx * cs - dy * sn) / 32767;
                    int sy = cy + (dx * sn + dy * cs) / 32767;
                    c = wmm_sample(tmp, w, h, sx, sy, true);
                }
                break;
            }
            case WMM_FX_SHAKE: {
                int amp = amount * wmm_imin(w, h) / 10000;
                int phase = local_ms / 33;
                int sx = (int)(wmm_hash((uint32_t)(phase * 2)) % (unsigned)(2 * amp + 1)) - amp;
                int sy = (int)(wmm_hash((uint32_t)(phase * 2 + 1)) % (unsigned)(2 * amp + 1)) - amp;
                if (p3 >= 0) {
                    int phase2 = (int)((int64_t)local_ms * wmm_imax(1, p2) / 100 % 3600);
                    sx += wmm_sin10(phase2) * amp / 32767;
                }
                c = wmm_sample(tmp, w, h, x - sx, y - sy, p3 >= 0);
                break;
            }
            case WMM_FX_DEFORM: {
                int amp = wmm_clamp32(p1, -1000, 1000) * wmm_imin(w, h) / 12000;
                int freq = 1 + wmm_clamp32(p2, 0, 1000) * 10 / 1000;
                int dx = x - w / 2, dy = y - h / 2;
                int sx = x + wmm_sin10(dy * 3600 * freq / wmm_imax(1, h)) * amp / 32767;
                int sy = y + wmm_cos10(dx * 3600 * freq / wmm_imax(1, w)) * amp / 32767;
                if (p3 > 0) { sx += dy * amp / wmm_imax(1, w) * 4; sy -= dx * amp / wmm_imax(1, h) * 4; }
                c = wmm_sample(tmp, w, h, sx, sy, true);
                break;
            }
            case WMM_FX_VIGNETTE: {
                int64_t dx = (x - w / 2) * 256 / wmm_imax(1, w / 2);
                int64_t dy = (y - h / 2) * 256 / wmm_imax(1, h / 2);
                int d = (int)wmm_isqrt((uint32_t)(dx * dx + dy * dy));
                int start = 60 + wmm_clamp32(p2, 0, 1000) * 190 / 1000;
                int soft = 40 + wmm_clamp32(p3, 0, 1000) * 200 / 1000;
                int raw = wmm_clamp((d - start) * 255 / wmm_imax(1, soft), 0, 255);
                int v = wmm_smoothstep(raw) * amount / 1000;
                uint32_t vc = (fx->color && (fx->color & 0xFFFFFFu) != 0xFFFFFFu) ? fx->color : 0xFF000000u;
                c = wmm_mix(o, (vc & 0xFFFFFFu) | ((uint32_t)a << 24), v);
                break;
            }
            case WMM_FX_BUMP_MAP: {
                int lx = wmm_clamp32(p2, -1000, 1000), ly = wmm_clamp32(p3, -1000, 1000);
                int l0 = wmm_luma(o);
                int lx1 = wmm_luma(wmm_sample(tmp, w, h, x + (lx >= 0 ? 1 : -1), y, true));
                int ly1 = wmm_luma(wmm_sample(tmp, w, h, x, y + (ly >= 0 ? 1 : -1), true));
                int light = 128 + (l0 - lx1) * lx / 100 + (l0 - ly1) * ly / 100;
                light = 128 + (light - 128) * amount / 1000;
                c = wmm_rgba(r * light / 128, g * light / 128, b * light / 128, a);
                break;
            }
            case WMM_FX_CHROMA_KEY: {
                int dr = r - (int)C_R(fx->color), dg = g - (int)C_G(fx->color), db = b - (int)C_B(fx->color);
                int dist = (int)wmm_isqrt((uint32_t)(dr * dr + dg * dg + db * db));
                int tol = amount * 441 / 1000, soft = wmm_clamp32(p2, 0, 1000) * 128 / 1000;
                int na = dist <= tol ? 0 : dist >= tol + soft ? 255 : (dist - tol) * 255 / wmm_imax(1, soft);
                a = a * na / 255;
                if (p3 && na) {
                    int keyg = C_G(fx->color);
                    if (keyg > (int)C_R(fx->color) && keyg > (int)C_B(fx->color)) g = wmm_imin(g, wmm_imax(r, b) + 16);
                    else if (keyg < (int)C_R(fx->color) && keyg < (int)C_B(fx->color)) { r = wmm_imin(r, g + 16); b = wmm_imin(b, g + 16); }
                }
                c = wmm_rgba(r, g, b, a);
                break;
            }
            case WMM_FX_COOKIE: {
                /* Shape cutout: Circle / Oval / Diamond / Rounded Rect */
                int shape = (wmm_clamp32(p2, 0, 1000) / 250) & 3;
                int rad_px = wmm_imax(8, (wmm_imin(w, h) / 2) * wmm_clamp32(p1, 50, 1000) / 1000);
                int soft = wmm_imax(2, wmm_clamp32(p3, 0, 1000) * rad_px / 1000);
                int dx = x - w / 2, dy = y - h / 2;
                int dist;
                if (shape == 0) { /* Circle */
                    dist = (int)wmm_isqrt((uint32_t)(dx * dx + dy * dy));
                } else if (shape == 1) { /* Widescreen Oval */
                    int64_t ox = (int64_t)dx * h / wmm_imax(1, w);
                    dist = (int)wmm_isqrt((uint32_t)(ox * ox + (int64_t)dy * dy));
                } else if (shape == 2) { /* Diamond */
                    dist = (wmm_abs(dx) + wmm_abs(dy)) * 7 / 10;
                } else { /* Rounded Frame */
                    int ex = wmm_imax(0, wmm_abs(dx) - rad_px * 3 / 5);
                    int ey = wmm_imax(0, wmm_abs(dy) - rad_px * 3 / 5);
                    dist = rad_px * 3 / 5 + (int)wmm_isqrt((uint32_t)(ex * ex + ey * ey));
                }
                int mask = dist <= rad_px ? 255 : dist >= rad_px + soft ? 0 :
                           255 - wmm_smoothstep((dist - rad_px) * 255 / soft);
                uint32_t border = (fx->color & 0xFFFFFFu) ? fx->color : 0xFF081428u;
                c = wmm_mix((border & 0xFFFFFFu) | ((uint32_t)a << 24), o, mask);
                break;
            }
            case WMM_FX_SHARPEN: {
                int rad = 1 + wmm_clamp32(p2, 0, 1000) * 2 / 1000;
                int sr = 0, sg = 0, sb = 0, cnt = 0;
                for (int yy = -rad; yy <= rad; yy++) for (int xx = -rad; xx <= rad; xx++) {
                    uint32_t q = wmm_sample(tmp, w, h, x + xx, y + yy, true);
                    sr += C_R(q); sg += C_G(q); sb += C_B(q); cnt++;
                }
                int dr = r - sr / cnt, dg = g - sg / cnt, db = b - sb / cnt;
                int thresh = wmm_clamp32(p3, 0, 1000) * 40 / 1000;
                int mag = wmm_imax(wmm_abs(dr), wmm_imax(wmm_abs(dg), wmm_abs(db)));
                if (mag > thresh) {
                    int amt = amount * 2;
                    r += dr * amt / 1000; g += dg * amt / 1000; b += db * amt / 1000;
                }
                c = wmm_rgba(r, g, b, a);
                break;
            }
            case WMM_FX_POSTERIZE: {
                int steps = 2 + (1000 - amount) * 10 / 1000;
                int pr = (r * steps / 256) * 255 / wmm_imax(1, steps - 1);
                int pg = (g * steps / 256) * 255 / wmm_imax(1, steps - 1);
                int pb = (b * steps / 256) * 255 / wmm_imax(1, steps - 1);
                /* Optional saturation punch */
                int sat = 100 + wmm_clamp32(p3, -1000, 1000) / 10;
                int py = (pr * 77 + pg * 150 + pb * 29) >> 8;
                pr = py + (pr - py) * sat / 100;
                pg = py + (pg - py) * sat / 100;
                pb = py + (pb - py) * sat / 100;
                /* Classic comic/poster edge ink */
                int edge_str = wmm_clamp32(p2, 0, 1000);
                if (edge_str > 0) {
                    int l0 = wmm_luma(o);
                    int l1 = wmm_luma(wmm_sample(tmp, w, h, x + 1, y, true));
                    int l2 = wmm_luma(wmm_sample(tmp, w, h, x, y + 1, true));
                    int ed = wmm_abs(l0 - l1) + wmm_abs(l0 - l2);
                    if (ed > 28) {
                        int ink = wmm_clamp((ed - 28) * edge_str / 180, 0, 220);
                        pr = pr * (255 - ink) / 255;
                        pg = pg * (255 - ink) / 255;
                        pb = pb * (255 - ink) / 255;
                    }
                }
                c = wmm_rgba(pr, pg, pb, a);
                break;
            }
            case WMM_FX_WATERCOLOR: {
                int l0 = wmm_luma(o);
                int sr = r * 2, sg = g * 2, sb = b * 2, sw = 2;
                static const int ox[8] = { -2, 0, 2, -1, 1, -2, 0, 2 };
                static const int oy[8] = { -2, -2, -2, 0, 0, 2, 2, 2 };
                for (int k = 0; k < 8; k++) {
                    uint32_t q = wmm_sample(tmp, w, h, x + ox[k], y + oy[k], true);
                    int diff = wmm_abs(wmm_luma(q) - l0);
                    int wt = diff < 48 ? (48 - diff) / 8 + 1 : 0;
                    sr += (int)C_R(q) * wt; sg += (int)C_G(q) * wt; sb += (int)C_B(q) * wt; sw += wt;
                }
                int wr = sr / sw, wg = sg / sw, wb = sb / sw;
                /* Soft watercolor quantization + saturation lift */
                wr = (wr / 18) * 18 + 9; wg = (wg / 18) * 18 + 9; wb = (wb / 18) * 18 + 9;
                int sat = 110 + wmm_clamp32(p2, -1000, 1000) / 12;
                int wy = (wr * 77 + wg * 150 + wb * 29) >> 8;
                wr = wy + (wr - wy) * sat / 100;
                wg = wy + (wg - wy) * sat / 100;
                wb = wy + (wb - wy) * sat / 100;
                int paper = ((int)(wmm_hash3(x / 2, y / 2, 71u) & 31) - 15) * wmm_clamp32(p3, 0, 1000) / 700;
                c = wmm_mix(o, wmm_rgba(wr + paper, wg + paper, wb + paper, a), amount * 255 / 1000);
                break;
            }
            case WMM_FX_PIXELATE: {
                int bs = 2 + amount * 22 / 1000;
                int bx = (x / bs) * bs, by = (y / bs) * bs;
                uint32_t q = wmm_sample(tmp, w, h, bx + bs / 2, by + bs / 2, true);
                int pr = C_R(q), pg = C_G(q), pb = C_B(q);
                int bevel = wmm_clamp32(p2, 0, 1000) * 45 / 1000;
                if (bevel > 0 && bs >= 4) {
                    if (x == bx || y == by) { pr += bevel; pg += bevel; pb += bevel; }
                    else if (x == bx + bs - 1 || y == by + bs - 1) { pr -= bevel; pg -= bevel; pb -= bevel; }
                }
                int grid = wmm_clamp32(p3, 0, 1000) * 90 / 1000;
                if (grid > 0 && (x == bx || y == by)) { pr -= grid; pg -= grid; pb -= grid; }
                c = wmm_rgba(pr, pg, pb, a);
                break;
            }
            case WMM_FX_DUOTONE: {
                int yv = wmm_luma(o);
                int contrast = 100 + wmm_clamp32(p3, -1000, 1000) / 12;
                yv = wmm_clamp((yv - 128) * contrast / 100 + 128, 0, 255);
                uint32_t wash = (fx->color & 0xFFFFFFu) ? fx->color : 0xFF2878E0u;
                int warm = wmm_clamp32(p2, -1000, 1000) * 40 / 1000;
                int tr = wmm_clamp((int)C_R(wash) + warm, 0, 255);
                int tg = wmm_clamp((int)C_G(wash), 0, 255);
                int tb = wmm_clamp((int)C_B(wash) - warm, 0, 255);
                /* Shadows tinted dark blue/wash, highlights bright ivory */
                uint32_t dark_end = wmm_rgba(tr / 4, tg / 4, tb / 4, a);
                uint32_t mid_tone = wmm_rgba(tr, tg, tb, a);
                uint32_t hi_end = wmm_rgba(245, 248, 255, a);
                uint32_t duo = yv < 128 ? wmm_mix(dark_end, mid_tone, yv * 2) : wmm_mix(mid_tone, hi_end, (yv - 128) * 2);
                c = wmm_mix(o, duo, amount * 255 / 1000);
                break;
            }
            default: break;
            }
            buf[i] = c;
        }
    }
}

static int wmm_angle_q12(int dx, int dy)
{
    if (!dx && !dy) return 0;
    int ax = wmm_abs(dx), ay = wmm_abs(dy), a;
    if (ax >= ay) a = ay * 1024 / wmm_imax(1, ax);
    else a = 2048 - ax * 1024 / wmm_imax(1, ay);
    int ang;
    if (dx >= 0 && dy >= 0) ang = a;
    else if (dx < 0 && dy >= 0) ang = 4096 - a;
    else if (dx < 0) ang = 4096 + a;
    else ang = 8192 - a;
    return ((ang + 1024) & 8191) / 2; /* clockwise from twelve o'clock */
}
static uint32_t wmm_shade(uint32_t c, int light)
{
    return wmm_rgba(C_R(c) * light / 255, C_G(c) * light / 255,
                    C_B(c) * light / 255, C_A(c));
}

void wmm_transition_apply(uint32_t *dst, const uint32_t *a, const uint32_t *b,
                          int w, int h, int tr_kind, int t_q12, uint32_t color)
{
    size_t n;
    if (!dst || !a || !b || !wmm_frame_size(w, h, &n)) return;
    t_q12 = wmm_clamp(t_q12, 0, WMM_Q12);
    if (t_q12 == 0 || tr_kind == WMM_TR_NONE) {
        memcpy(dst, t_q12 >= WMM_Q12 ? b : a, n * sizeof *dst);
        return;
    }
    if (t_q12 >= WMM_Q12 || tr_kind < 0 || tr_kind >= WMM_TR_COUNT) {
        memcpy(dst, b, n * sizeof *dst);
        return;
    }
    int t = t_q12;
    bool sampled = tr_kind == WMM_TR_SHATTER || tr_kind == WMM_TR_3D_BLINDS ||
                   tr_kind == WMM_TR_3D_CASCADES || tr_kind == WMM_TR_3D_FLY ||
                   tr_kind == WMM_TR_CASCADES || tr_kind == WMM_TR_FLY ||
                   tr_kind == WMM_TR_SLIDES || tr_kind == WMM_TR_SQUEEZES || tr_kind == WMM_TR_ZOOMS;
    if (sampled && (dst == a || dst == b)) {
        for (size_t i = 0; i < n; i++) dst[i] = wmm_mix_q12(a[i], b[i], t);
        return;
    }
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            size_t i = (size_t)y * w + x;
            uint32_t ca = a[i], cb = b[i], c = wmm_mix_q12(ca, cb, t);
            uint32_t rnd = wmm_hash3(x, y, 0xA53u);
            switch (tr_kind) {
            case WMM_TR_CROSSFADE: break;
            case WMM_TR_DUST: {
                int v = (int)(rnd & 4095), edge = 256;
                int q = wmm_clamp((t - v) * WMM_Q12 / edge + WMM_Q12, 0, WMM_Q12);
                c = wmm_mix_q12(ca, cb, q);
                if (wmm_abs(t-v) < edge / 2) c = wmm_mix(c, color, 100);
                break;
            }
            case WMM_TR_SHATTER: {
                int ts = wmm_imax(8, wmm_imin(w,h) / 8), tx = x / ts, ty = y / ts;
                uint32_t r = wmm_hash3(tx,ty,91);
                int delay = r & 1023;
                int q = wmm_clamp((t-delay) * WMM_Q12 / (WMM_Q12-delay),0,WMM_Q12);
                int ox = (int)((r >> 12) & 31) - 15;
                int oy = 12 + (int)((r >> 18) & 31);
                int sx = x - ox * q / WMM_Q12, sy = y - oy * q / WMM_Q12;
                uint32_t piece = wmm_sample(b,w,h,sx,sy,false);
                c = q && C_A(piece) ? wmm_shade(piece,160 + (int)(r&95)) : ca;
                break;
            }
            case WMM_TR_WIPE: {
                int edge = wmm_imax(1,w/32), pos = t * (w + edge) / WMM_Q12;
                int q = wmm_clamp((pos-x)*WMM_Q12/edge,0,WMM_Q12);
                c = wmm_mix_q12(ca,cb,q);
                break;
            }
            case WMM_TR_FLASH: {
                int f = t <= 2048 ? t : WMM_Q12-t;
                c = wmm_mix_q12(ca,cb,t);
                c = wmm_mix(c,color ? color : 0xFFFFFFFFu,f*255/2048);
                break;
            }
            case WMM_TR_DISSOLVE:
                c = (int)(rnd & 4095) < t ? cb : ca;
                break;
            case WMM_TR_COLOR_DISSOLVE: {
                int key = (wmm_luma(ca) * 11 + (int)(rnd & 255) * 5) & 4095;
                int q = wmm_clamp((t-key)*4+2048,0,WMM_Q12);
                c = wmm_mix_q12(ca,cb,q);
                break;
            }
            case WMM_TR_3D_BLINDS: {
                int count = 8, sh = wmm_imax(1,(h+count-1)/count), row = y%sh;
                int reveal = sh*t/WMM_Q12;
                if (row < reveal) {
                    int sy = y-row + row*WMM_Q12/wmm_imax(1,t);
                    cb = wmm_sample(b,w,h,x,wmm_clamp(sy,y-row,y-row+sh-1),true);
                    c = wmm_shade(cb,140+115*row/wmm_imax(1,reveal));
                } else c = ca;
                break;
            }
            case WMM_TR_3D_CASCADES: {
                int nx=8, ny=6, tw=wmm_imax(1,(w+nx-1)/nx), th=wmm_imax(1,(h+ny-1)/ny);
                int tx=x/tw, ty=y/th, delay=(tx+ty)*180;
                int q=wmm_clamp((t-delay)*WMM_Q12/wmm_imax(1,WMM_Q12-delay),0,WMM_Q12);
                int sy=y-(1+q)*th;
                uint32_t qcol=wmm_sample(b,w,h,x,sy,false);
                c=C_A(qcol)?wmm_shade(qcol,140+115*q/WMM_Q12):ca;
                break;
            }
            case WMM_TR_3D_FLY: {
                int scale=256+3840*t/WMM_Q12;
                int off=(WMM_Q12-t)*w/WMM_Q12;
                int sx=w/2+(x-off-w/2)*WMM_Q12/scale;
                int sy=h/2+(y-h/2)*WMM_Q12/scale;
                uint32_t q=wmm_sample(b,w,h,sx,sy,false);
                c=C_A(q)?wmm_shade(q,128+127*t/WMM_Q12):ca;
                break;
            }
            case WMM_TR_CASCADES: {
                int cols=8, tw=wmm_imax(1,(w+cols-1)/cols), col=x/tw;
                int delay=col*256, q=wmm_clamp((t-delay)*WMM_Q12/wmm_imax(1,WMM_Q12-delay),0,WMM_Q12);
                int sy=y-h+(h+tw)*q/WMM_Q12;
                c=C_A(wmm_sample(b,w,h,x,sy,false))?wmm_sample(b,w,h,x,sy,false):ca;
                break;
            }
            case WMM_TR_FLY: {
                int sx=x+w-w*t/WMM_Q12, sy=y+h/3-h*t/(3*WMM_Q12);
                uint32_t q=wmm_sample(b,w,h,sx,sy,false);
                c=C_A(q)?q:ca;
                break;
            }
            case WMM_TR_SHUFFLE: {
                int nx=8,ny=8,tx=x*nx/w,ty=y*ny/h;
                uint32_t q=wmm_hash3(tx,ty,733);
                c=(int)(q&4095)<t?cb:ca;
                break;
            }
            case WMM_TR_BARN_DOOR: {
                int half=w*t/(2*WMM_Q12);
                c=(x>=w/2-half&&x<w/2+half)?cb:ca;
                break;
            }
            case WMM_TR_CLOCK_WIPE: {
                int ang=wmm_angle_q12(x-w/2,y-h/2);
                c=ang<=t?cb:ca;
                break;
            }
            case WMM_TR_GRADIENT_WIPE: {
                int grad=(wmm_luma(ca)*8+x*4/wmm_imax(1,w))&4095;
                int q=wmm_clamp((t-grad)*2+2048,0,WMM_Q12);
                c=wmm_mix_q12(ca,cb,q);
                break;
            }
            case WMM_TR_PAGE_PEEL: {
                int pos=t*(w+h)/WMM_Q12, d=pos-x-y;
                if (d>0) c=cb;
                else if (d>-wmm_imax(4,w/12)) {
                    int light=100+155*(-d)/wmm_imax(4,w/12);
                    c=wmm_mix(wmm_shade(ca,light),color,80);
                } else c=ca;
                break;
            }
            case WMM_TR_PORTALS: {
                int px=x%(wmm_imax(1,w/2)),py=y%(wmm_imax(1,h/2));
                int cw=wmm_imax(1,w/2),ch=wmm_imax(1,h/2);
                int64_t dx=(px-cw/2)*256/wmm_imax(1,cw/2),dy=(py-ch/2)*256/wmm_imax(1,ch/2);
                int d=wmm_isqrt((uint32_t)wmm_imin(0x7FFFFFFF,(int)(dx*dx+dy*dy)));
                c=d<=t*362/WMM_Q12?cb:ca;
                break;
            }
            case WMM_TR_SLIDES: {
                int ax=x+w*t/WMM_Q12,bx=x+w-w*t/WMM_Q12;
                uint32_t q=wmm_sample(b,w,h,bx,y,false);
                c=C_A(q)?q:wmm_sample(a,w,h,ax,y,false);
                break;
            }
            case WMM_TR_SPIRALS: {
                int dx=x-w/2,dy=y-h/2;
                int ang=wmm_angle_q12(dx,dy);
                int64_t nx=dx*256/wmm_imax(1,w/2),ny=dy*256/wmm_imax(1,h/2);
                int rad=wmm_isqrt((uint32_t)wmm_imin(0x7FFFFFFF,(int)(nx*nx+ny*ny)));
                int phase=(ang+rad*8)%WMM_Q12;if(phase<0)phase+=WMM_Q12;
                int q=wmm_clamp((t-phase)*4+1024,0,WMM_Q12);
                c=wmm_mix_q12(ca,cb,q);
                break;
            }
            case WMM_TR_SPLITS: {
                int hw=w*t/(2*WMM_Q12),hh=h*t/(2*WMM_Q12);
                c=(wmm_abs(x-w/2)<=hw&&wmm_abs(y-h/2)<=hh)?cb:ca;
                break;
            }
            case WMM_TR_SQUEEZES: {
                int sx=w/2+(x-w/2)*WMM_Q12/wmm_imax(1,t);
                uint32_t q=wmm_sample(b,w,h,sx,y,false);
                c=C_A(q)?wmm_shade(q,160+95*t/WMM_Q12):ca;
                break;
            }
            case WMM_TR_STAR_WIPE: {
                int dx=x-w/2,dy=y-h/2,ang=wmm_angle_q12(dx,dy);
                int64_t nx=dx*256/wmm_imax(1,w/2),ny=dy*256/wmm_imax(1,h/2);
                int rad=wmm_isqrt((uint32_t)wmm_imin(0x7FFFFFFF,(int)(nx*nx+ny*ny)));
                int tooth=wmm_abs((ang%819)-409)*180/409;
                int boundary=t*(362+180-tooth)/WMM_Q12;
                c=rad<=boundary?cb:ca;
                break;
            }
            case WMM_TR_VENETIAN: {
                int count=10,sh=wmm_imax(1,(h+count-1)/count),row=y%sh;
                int reveal=sh*t/WMM_Q12;
                c=row<reveal?cb:ca;
                break;
            }
            case WMM_TR_ZOOMS: {
                int scale=wmm_imax(64,t);
                int sx=w/2+(x-w/2)*WMM_Q12/scale;
                int sy=h/2+(y-h/2)*WMM_Q12/scale;
                uint32_t q=wmm_sample(b,w,h,sx,sy,false);
                c=C_A(q)?q:ca;
                break;
            }
            default: break;
            }
            dst[i]=c;
        }
    }
}

void wmm_composite_layer(uint32_t *dst, const uint32_t *src, int w, int h,
                         int blend_mode, int opacity)
{
    size_t n;
    if (!dst || !src || !wmm_frame_size(w,h,&n)) return;
    opacity=wmm_clamp(opacity,0,255);
    if (!opacity) return;
    if (blend_mode<0||blend_mode>=WMM_BLEND_COUNT) blend_mode=WMM_BLEND_NORMAL;
    for (size_t i=0;i<n;i++) {
        uint32_t d=dst[i],s=src[i];
        int sa=C_A(s)*opacity/255;
        if (!sa) continue;
        int dr=C_R(d),dg=C_G(d),db=C_B(d),sr=C_R(s),sg=C_G(s),sb=C_B(s);
        int r=sr,g=sg,b=sb;
        switch (blend_mode) {
        case WMM_BLEND_ADD:
            r=wmm_imin(255,dr+sr);g=wmm_imin(255,dg+sg);b=wmm_imin(255,db+sb);break;
        case WMM_BLEND_OVERLAY:
            r=dr<128?2*dr*sr/255:255-2*(255-dr)*(255-sr)/255;
            g=dg<128?2*dg*sg/255:255-2*(255-dg)*(255-sg)/255;
            b=db<128?2*db*sb/255:255-2*(255-db)*(255-sb)/255;break;
        case WMM_BLEND_SCREEN:
            r=255-(255-dr)*(255-sr)/255;g=255-(255-dg)*(255-sg)/255;b=255-(255-db)*(255-sb)/255;break;
        case WMM_BLEND_NEGATIVE:
            r=255-wmm_abs(dr-sr);g=255-wmm_abs(dg-sg);b=255-wmm_abs(db-sb);break;
        case WMM_BLEND_MULTIPLY:
            r=dr*sr/255;g=dg*sg/255;b=db*sb/255;break;
        default: break;
        }
        uint32_t q=wmm_rgba(r,g,b,C_A(s));
        if (blend_mode==WMM_BLEND_NORMAL||blend_mode==WMM_BLEND_SRC_ALPHA) q=s;
        dst[i]=wmm_over(d,q,opacity);
    }
}

void wmm_text_apply_template(wmm_text_t *t, int tpl_id)
{
    if (!t || tpl_id < 0 || tpl_id >= WMM_TPL_COUNT) return;
    /* Templates replace presentation, never the user's strings. */
    t->font_size=34;t->bold=false;t->align=1;t->pos_y=500;t->fill_mode=0;
    t->color1=0xFFFFFFFFu;t->color2=0xFFC8DCFFu;t->outline_px=1;
    t->outline_col=0xFF101820u;t->inner_shadow=false;t->inner_shadow_col=0x80000000u;
    t->inner_glow=false;t->inner_glow_col=0x80FFFFFFu;t->outer_glow_px=0;
    t->outer_glow_col=0x80FFFFFFu;t->outer_shadow_px=2;t->outer_shadow_col=0xA0000000u;
    t->bg_bar=false;t->bg_bar_col=0xA0000000u;t->anim=WMM_TANIM_FADE_IN_OUT;
    switch (tpl_id) {
    case WMM_TPL_LOWER_THIRD:
        t->font_size=32;t->bold=true;t->align=0;t->pos_y=800;t->fill_mode=1;
        t->color1=0xFFFFFFFFu;t->color2=0xFF8CC8FFu;t->outline_px=1;t->outline_col=0xFF0A1E3Cu;
        t->outer_shadow_px=3;t->bg_bar=true;t->bg_bar_col=0xCC0D2D5Cu;
        t->anim=WMM_TANIM_LAYERED;break;
    case WMM_TPL_CINEMATIC:
        t->font_size=50;t->bold=true;t->fill_mode=1;t->color1=0xFFF8FAFFu;t->color2=0xFFA8B8D0u;
        t->outline_px=2;t->outline_col=0xFF0A0E18u;t->inner_shadow=true;
        t->outer_glow_px=3;t->outer_glow_col=0x5588B8FFu;t->outer_shadow_px=6;
        t->anim=WMM_TANIM_FADE_IN_OUT;break;
    case WMM_TPL_XP_BLUE_CARD:
        /* Iconic Windows XP Movie Maker royal-blue title card */
        t->font_size=44;t->bold=true;t->align=1;t->pos_y=500;t->fill_mode=1;
        t->color1=0xFFFFFFFFu;t->color2=0xFFDCEBFFu;
        t->outline_px=1;t->outline_col=0xFF0A2E72u;t->outer_shadow_px=4;t->outer_shadow_col=0xB0041438u;
        t->bg_bar=true;t->bg_bar_col=0xFF1452B8u;
        t->anim=WMM_TANIM_FADE_IN_OUT;break;
    case WMM_TPL_RETRO_NEON:
        t->font_size=48;t->bold=true;t->fill_mode=2;t->color1=0xFF00F6FFu;t->color2=0xFFFF38C8u;
        t->outline_px=2;t->outline_col=0xFF380C5Cu;t->outer_glow_px=6;
        t->outer_glow_col=0xC800E8FFu;t->inner_glow=true;t->inner_glow_col=0xFFFFFFFFu;
        t->outer_shadow_px=4;t->anim=WMM_TANIM_EXPLODE_OUTLINE;break;
    case WMM_TPL_END_CREDITS:
        t->font_size=28;t->bold=false;t->pos_y=500;t->color1=0xFFFFFFFFu;t->color2=0xFFD6E2F0u;
        t->outline_px=1;t->outline_col=0xFF080A10u;t->outer_shadow_px=2;
        t->anim=WMM_TANIM_CREDITS;break;
    case WMM_TPL_DOC_CAPTION:
        t->font_size=26;t->bold=false;t->align=0;t->pos_y=820;t->color1=0xFFF6ECD4u;t->color2=0xFFE0B458u;
        t->outline_px=1;t->outline_col=0xFF12100Cu;t->bg_bar=true;t->bg_bar_col=0xC8161A20u;
        t->anim=WMM_TANIM_TYPEWRITER;break;
    case WMM_TPL_ACTION_IMPACT:
        t->font_size=62;t->bold=true;t->fill_mode=1;t->color1=0xFFFFF040u;t->color2=0xFFFF4810u;
        t->outline_px=4;t->outline_col=0xFF3A0C00u;t->outer_shadow_px=7;t->outer_shadow_col=0xCC000000u;
        t->inner_shadow=true;t->anim=WMM_TANIM_ZOOM_OUT;break;
    case WMM_TPL_SUBTITLE_BAR:
        t->font_size=26;t->bold=false;t->pos_y=890;t->color1=0xFFFFFFFFu;t->color2=0xFFE8EEF8u;
        t->outline_px=2;t->outline_col=0xFF000000u;t->outer_shadow_px=2;
        t->bg_bar=true;t->bg_bar_col=0xA8000000u;t->anim=WMM_TANIM_SUBTITLE_FADE;break;
    case WMM_TPL_WMM_NEWSPAPER:
        /* Classic Windows Movie Maker spinning Newspaper front page */
        t->font_size=44;t->bold=true;t->align=1;t->pos_y=500;t->fill_mode=0;
        t->color1=0xFF1C1914u;t->color2=0xFF705838u;t->outline_px=1;t->outline_col=0xFFEAE2CCu;
        t->outer_shadow_px=2;t->outer_shadow_col=0x40000000u;
        t->bg_bar=true;t->bg_bar_col=0xFFE8DFC8u;t->anim=WMM_TANIM_NEWSPAPER;break;
    case WMM_TPL_SPORTS_BANNER:
        /* Classic Windows Movie Maker Sports Scoreboard */
        t->font_size=38;t->bold=true;t->align=0;t->pos_y=770;t->fill_mode=1;
        t->color1=0xFFFFFFFFu;t->color2=0xFFFFD448u;t->outline_px=2;t->outline_col=0xFF0A2458u;
        t->outer_shadow_px=4;t->bg_bar=true;t->bg_bar_col=0xE0104098u;
        t->anim=WMM_TANIM_SPORTS_SCORE;break;
    case WMM_TPL_GALAXY_CRAWL:
        /* Classic Windows Movie Maker Scroll, Perspective */
        t->font_size=36;t->bold=true;t->align=1;t->pos_y=500;t->fill_mode=1;
        t->color1=0xFFFFE048u;t->color2=0xFFE8A418u;t->outline_px=1;t->outline_col=0xFF281800u;
        t->outer_glow_px=2;t->outer_glow_col=0x50FFD030u;t->outer_shadow_px=2;
        t->anim=WMM_TANIM_STAR_WARS;break;
    case WMM_TPL_NEWS_TICKER:
        /* Broadcast breaking news ticker banner */
        t->font_size=28;t->bold=true;t->align=0;t->pos_y=880;t->fill_mode=0;
        t->color1=0xFFFFFFFFu;t->color2=0xFFFFE060u;t->outline_px=1;t->outline_col=0xFF4A0808u;
        t->outer_shadow_px=2;t->bg_bar=true;t->bg_bar_col=0xE4B81822u;
        t->anim=WMM_TANIM_SCROLL;break;
    case WMM_TPL_BOUNCE_FUN:
        /* Classic playful bouncing title */
        t->font_size=48;t->bold=true;t->align=1;t->pos_y=480;t->fill_mode=1;
        t->color1=0xFF68D8FFu;t->color2=0xFF2478FFu;t->outline_px=3;t->outline_col=0xFFFFFFFFu;
        t->outer_shadow_px=5;t->outer_shadow_col=0xB00C2248u;
        t->anim=WMM_TANIM_BOUNCE;break;
    case WMM_TPL_VHS_TIMESTAMP:
        /* Retro camcorder bottom-left date/time overlay */
        t->font_size=24;t->bold=true;t->align=0;t->pos_y=890;t->fill_mode=0;
        t->color1=0xFFF5F8FFu;t->color2=0xFFD0DCECu;t->outline_px=2;t->outline_col=0xFF000000u;
        t->outer_shadow_px=2;t->bg_bar=false;t->anim=WMM_TANIM_NONE;break;
    default: break;
    }
}

#ifdef WMM_HOST_TEST
/* 5x7 column bitmaps, ASCII 32..127. Kept here so host tests do not need gfx. */
static const uint8_t wmm_font5x7[96][5] = {
 {0,0,0,0,0},{0,0,0x5F,0,0},{0,7,0,7,0},{0x14,0x7F,0x14,0x7F,0x14},
 {0x24,0x2A,0x7F,0x2A,0x12},{0x23,0x13,0x08,0x64,0x62},{0x36,0x49,0x55,0x22,0x50},
 {0,5,3,0,0},{0,0x1C,0x22,0x41,0},{0,0x41,0x22,0x1C,0},{0x14,0x08,0x3E,0x08,0x14},
 {0x08,0x08,0x3E,0x08,0x08},{0,0x50,0x30,0,0},{0x08,0x08,0x08,0x08,0x08},
 {0,0x60,0x60,0,0},{0x20,0x10,0x08,0x04,0x02},{0x3E,0x51,0x49,0x45,0x3E},
 {0,0x42,0x7F,0x40,0},{0x42,0x61,0x51,0x49,0x46},{0x21,0x41,0x45,0x4B,0x31},
 {0x18,0x14,0x12,0x7F,0x10},{0x27,0x45,0x45,0x45,0x39},{0x3C,0x4A,0x49,0x49,0x30},
 {0x01,0x71,0x09,0x05,0x03},{0x36,0x49,0x49,0x49,0x36},{0x06,0x49,0x49,0x29,0x1E},
 {0,0x36,0x36,0,0},{0,0x56,0x36,0,0},{0x08,0x14,0x22,0x41,0},
 {0x14,0x14,0x14,0x14,0x14},{0,0x41,0x22,0x14,0x08},{0x02,0x01,0x51,0x09,0x06},
 {0x32,0x49,0x79,0x41,0x3E},{0x7E,0x11,0x11,0x11,0x7E},{0x7F,0x49,0x49,0x49,0x36},
 {0x3E,0x41,0x41,0x41,0x22},{0x7F,0x41,0x41,0x22,0x1C},{0x7F,0x49,0x49,0x49,0x41},
 {0x7F,0x09,0x09,0x09,0x01},{0x3E,0x41,0x49,0x49,0x7A},{0x7F,0x08,0x08,0x08,0x7F},
 {0,0x41,0x7F,0x41,0},{0x20,0x40,0x41,0x3F,0x01},{0x7F,0x08,0x14,0x22,0x41},
 {0x7F,0x40,0x40,0x40,0x40},{0x7F,0x02,0x0C,0x02,0x7F},{0x7F,0x04,0x08,0x10,0x7F},
 {0x3E,0x41,0x41,0x41,0x3E},{0x7F,0x09,0x09,0x09,0x06},{0x3E,0x41,0x51,0x21,0x5E},
 {0x7F,0x09,0x19,0x29,0x46},{0x46,0x49,0x49,0x49,0x31},{0x01,0x01,0x7F,0x01,0x01},
 {0x3F,0x40,0x40,0x40,0x3F},{0x1F,0x20,0x40,0x20,0x1F},{0x3F,0x40,0x38,0x40,0x3F},
 {0x63,0x14,0x08,0x14,0x63},{0x07,0x08,0x70,0x08,0x07},{0x61,0x51,0x49,0x45,0x43},
 {0,0x7F,0x41,0x41,0},{0x02,0x04,0x08,0x10,0x20},{0,0x41,0x41,0x7F,0},
 {0x04,0x02,0x01,0x02,0x04},{0x40,0x40,0x40,0x40,0x40},{0,1,2,4,0},
 {0x20,0x54,0x54,0x54,0x78},{0x7F,0x48,0x44,0x44,0x38},{0x38,0x44,0x44,0x44,0x20},
 {0x38,0x44,0x44,0x48,0x7F},{0x38,0x54,0x54,0x54,0x18},{0x08,0x7E,0x09,0x01,0x02},
 {0x0C,0x52,0x52,0x52,0x3E},{0x7F,0x08,0x04,0x04,0x78},{0,0x44,0x7D,0x40,0},
 {0x20,0x40,0x44,0x3D,0},{0x7F,0x10,0x28,0x44,0},{0,0x41,0x7F,0x40,0},
 {0x7C,0x04,0x18,0x04,0x78},{0x7C,0x08,0x04,0x04,0x78},{0x38,0x44,0x44,0x44,0x38},
 {0x7C,0x14,0x14,0x14,0x08},{0x08,0x14,0x14,0x18,0x7C},{0x7C,0x08,0x04,0x04,0x08},
 {0x48,0x54,0x54,0x54,0x20},{0x04,0x3F,0x44,0x40,0x20},{0x3C,0x40,0x40,0x20,0x7C},
 {0x1C,0x20,0x40,0x20,0x1C},{0x3C,0x40,0x30,0x40,0x3C},{0x44,0x28,0x10,0x28,0x44},
 {0x0C,0x50,0x50,0x50,0x3C},{0x44,0x64,0x54,0x4C,0x44},{0,0x08,0x36,0x41,0},
 {0,0,0x7F,0,0},{0,0x41,0x36,0x08,0},{0x08,0x04,0x08,0x10,0x08},{0,0,0,0,0}
};
#endif

static int wmm_text_scale(int size) { return wmm_clamp((size+6)/7,1,10); }
static int wmm_line_height(int size, bool bold)
{
#ifdef WMM_HOST_TEST
    (void)bold;return 8*wmm_text_scale(size);
#else
    return font_height(font_sized(FAM_SANS,size,bold,false));
#endif
}
static int wmm_line_width(const char *s, int n, int size, bool bold)
{
    if (!s || n<=0) return 0;
#ifdef WMM_HOST_TEST
    int scale=wmm_text_scale(size),width=0;
    for (int i=0;i<n&&s[i];i++) width+=(s[i]=='\t'?24:6)*scale;
    if (bold&&n) width+=wmm_imax(1,scale/3);
    return width;
#else
    return text_width_n(font_sized(FAM_SANS,size,bold,false),s,n);
#endif
}
static int wmm_span(const char *s, int cap, int at)
{
    int n=0;while (at+n<cap&&s[at+n]&&s[at+n]!='\n') n++;return n;
}
static int wmm_count_lines(const char *s, int cap)
{
    if (!s||!s[0]) return 0;
    int lines=1;for (int i=0;i<cap&&s[i];i++) if (s[i]=='\n') lines++;return lines;
}
static int wmm_measure(const char *s,int cap,int size,bool bold,int *maxw)
{
    int lines=wmm_count_lines(s,cap),mw=0,at=0;
    for (int l=0;l<lines;l++) {
        int n=wmm_span(s,cap,at),width=wmm_line_width(s+at,n,size,bold);
        mw=wmm_imax(mw,width);at+=n;if (at<cap&&s[at]=='\n') at++;
    }
    if (maxw) *maxw=mw;
    return lines*wmm_line_height(size,bold);
}
static void wmm_mask_pixel(uint32_t *mask,int w,int h,int x,int y,int a)
{
    if (x<0||y<0||x>=w||y>=h||a<=0) return;
    size_t i=(size_t)y*w+x;uint32_t old=mask[i]&255;
    if ((uint32_t)a>old) mask[i]=(uint32_t)wmm_imin(255,a);
}
static void wmm_draw_raw(uint32_t *mask,int w,int h,int x,int y,const char *s,int n,
                         int size,bool bold)
{
    if (n<=0) return;
#ifdef WMM_HOST_TEST
    int sc=wmm_text_scale(size),pen=x;
    for (int k=0;k<n&&s[k];k++) {
        unsigned char ch=(unsigned char)s[k];
        if (ch=='\t') {pen+=24*sc;continue;}
        if (ch<32||ch>127) ch='?';
        const uint8_t *g=wmm_font5x7[ch-32];
        for (int col=0;col<5;col++) for (int row=0;row<7;row++) if (g[col]&(1u<<row)) {
            for (int yy=0;yy<sc;yy++) for (int xx=0;xx<sc;xx++)
                wmm_mask_pixel(mask,w,h,pen+col*sc+xx,y+row*sc+yy,255);
            if (bold) for (int yy=0;yy<sc;yy++)
                wmm_mask_pixel(mask,w,h,pen+col*sc+sc+wmm_imax(0,sc/3-1),y+row*sc+yy,255);
        }
        pen+=6*sc;
    }
#else
    canvas_t c;canvas_init(&c,mask,w,h);
    draw_text_n(&c,font_sized(FAM_SANS,size,bold,false),x,y,s,n,0xFFFFFFFFu);
#endif
}
static int wmm_align_x(const char *s,int n,int size,bool bold,int align,int w,int xoff)
{
    int margin=wmm_imax(4,w/24),width=wmm_line_width(s,n,size,bold),x;
    if (align==0) x=margin;else if (align==2) x=w-margin-width;else x=(w-width)/2;
    return x+xoff;
}
static void wmm_draw_lines(uint32_t *mask,int w,int h,const char *s,int cap,int size,bool bold,
                           int align,int y,int xoff,int yoff,int visible)
{
    int lines=wmm_count_lines(s,cap),at=0,lh=wmm_line_height(size,bold);
    for (int l=0;l<lines&&visible>0;l++) {
        int n=wmm_span(s,cap,at),dn=wmm_imin(n,visible);
        int x=wmm_align_x(s+at,dn,size,bold,align,w,xoff);
        wmm_draw_raw(mask,w,h,x,y+l*lh+yoff,s+at,dn,size,bold);
        visible-=n;if (visible>0&&at+n<cap&&s[at+n]=='\n') visible--;
        at+=n;if (at<cap&&s[at]=='\n') at++;
    }
}
static bool wmm_mask_bounds(const uint32_t *m,int w,int h,int *x0,int *y0,int *x1,int *y1)
{
    int ax=w,ay=h,bx=-1,by=-1;
    for (int y=0;y<h;y++) for (int x=0;x<w;x++) if (m[(size_t)y*w+x]&255) {
        ax=wmm_imin(ax,x);ay=wmm_imin(ay,y);bx=wmm_imax(bx,x);by=wmm_imax(by,y);
    }
    *x0=ax;*y0=ay;*x1=bx;*y1=by;return bx>=ax&&by>=ay;
}
static int wmm_mask_at(const uint32_t *m,int w,int h,int x,int y)
{
    if (x<0||y<0||x>=w||y>=h) return 0;return m[(size_t)y*w+x]&255;
}
static int wmm_ease_out(int q)
{
    q = wmm_clamp(q, 0, WMM_Q12);
    int64_t u = WMM_Q12 - q;
    return WMM_Q12 - (int)(u * u * u / ((int64_t)WMM_Q12 * WMM_Q12));
}
static int wmm_ease_in_out(int q)
{
    q = wmm_clamp(q, 0, WMM_Q12);
    int64_t qq = (int64_t)q * q / WMM_Q12;
    int64_t q3 = qq * q / WMM_Q12;
    return wmm_clamp((int)(3 * qq - 2 * q3), 0, WMM_Q12);
}
static int wmm_ease_bounce(int q)
{
    /* Classic 3-bounce gravity drop (returns 0 at top -> 4096 at rest) */
    q = wmm_clamp(q, 0, WMM_Q12);
    if (q < 1500) {
        int64_t t = q * WMM_Q12 / 1500;
        return (int)(t * t / WMM_Q12);
    } else if (q < 2750) {
        int64_t t = (q - 2125) * WMM_Q12 / 625;
        return WMM_Q12 - (int)((WMM_Q12 - t * t / WMM_Q12) * 1100 / WMM_Q12);
    } else if (q < 3550) {
        int64_t t = (q - 3150) * WMM_Q12 / 400;
        return WMM_Q12 - (int)((WMM_Q12 - t * t / WMM_Q12) * 420 / WMM_Q12);
    } else {
        int64_t t = (q - 3823) * WMM_Q12 / 273;
        int v = (int)((WMM_Q12 - t * t / WMM_Q12) * 130 / WMM_Q12);
        return wmm_clamp(WMM_Q12 - wmm_imax(0, v), 0, WMM_Q12);
    }
}
static int wmm_mask_sample_q12(const uint32_t *m, int w, int h, int64_t xq, int64_t yq)
{
    int64_t ix = xq >> 12, iy = yq >> 12;
    int fx = (int)(xq - (ix << 12)), fy = (int)(yq - (iy << 12));
    if (ix < -1 || iy < -1 || ix >= w || iy >= h) return 0;
    int a = wmm_mask_at(m, w, h, (int)ix, (int)iy);
    int b = wmm_mask_at(m, w, h, (int)ix + 1, (int)iy);
    int c = wmm_mask_at(m, w, h, (int)ix, (int)iy + 1);
    int d = wmm_mask_at(m, w, h, (int)ix + 1, (int)iy + 1);
    int top = a + (b - a) * fx / WMM_Q12;
    int bot = c + (d - c) * fx / WMM_Q12;
    return wmm_clamp(top + (bot - top) * fy / WMM_Q12, 0, 255);
}
/* Zero-allocation 2D affine warp (scale X/Y in Q12, rotation in tenths of deg)
 * using bits 8..15 of tmp as the destination plane. */
static void wmm_mask_warp_xform(uint32_t *m, int w, int h, int cx, int cy,
                                int sx_q12, int sy_q12, int rot_deg10)
{
    size_t n = (size_t)w * (size_t)h;
    if (sx_q12 == WMM_Q12 && sy_q12 == WMM_Q12 && !(rot_deg10 % 3600)) return;
    if (wmm_abs(sx_q12) < 24 || wmm_abs(sy_q12) < 24) {
        memset(m, 0, n * sizeof *m);
        return;
    }
    int sn = wmm_sin10(rot_deg10), cs = wmm_cos10(rot_deg10);
    for (int y = 0; y < h; y++) {
        int dy = y - cy;
        for (int x = 0; x < w; x++) {
            int dx = x - cx;
            int64_t rx = ((int64_t)dx * cs + (int64_t)dy * sn) * WMM_Q12 / 32767;
            int64_t ry = (-(int64_t)dx * sn + (int64_t)dy * cs) * WMM_Q12 / 32767;
            int64_t src_x = ((int64_t)cx << 12) + rx * WMM_Q12 / sx_q12;
            int64_t src_y = ((int64_t)cy << 12) + ry * WMM_Q12 / sy_q12;
            int cov = wmm_mask_sample_q12(m, w, h, src_x, src_y);
            m[(size_t)y * w + x] |= ((uint32_t)cov << 8);
        }
    }
    for (size_t i = 0; i < n; i++) m[i] >>= 8;
}
/* Zero-allocation receding perspective crawl (classic WMM "Scroll, Perspective") */
static void wmm_mask_perspective(uint32_t *m, int w, int h)
{
    size_t n = (size_t)w * (size_t)h;
    int cx = w / 2;
    int top_cut = h / 8;
    for (int y = 0; y < h; y++) {
        if (y < top_cut) continue;
        /* Perspective depth factor: 0.28 at top_cut -> 1.18 at bottom */
        int p = (y - top_cut) * WMM_Q12 / wmm_imax(1, h - 1 - top_cut);
        int width_scale = 1150 + p * 3650 / WMM_Q12;
        int fade = p < 1200 ? p * 255 / 1200 : 255;
        /* Non-linear foreshortening along Y so lines compress as they recede */
        int64_t sy_q12 = ((int64_t)h * (int64_t)p * (WMM_Q12 + p) / (2 * WMM_Q12));
        for (int x = 0; x < w; x++) {
            int64_t sx_q12 = ((int64_t)cx << 12) + (int64_t)(x - cx) * WMM_Q12 * WMM_Q12 / width_scale;
            int cov = wmm_mask_sample_q12(m, w, h, sx_q12, sy_q12);
            cov = cov * fade / 255;
            m[(size_t)y * w + x] |= ((uint32_t)cov << 8);
        }
    }
    for (size_t i = 0; i < n; i++) m[i] >>= 8;
}
static void wmm_text_backdrop(uint32_t *dst, int w, int h, const wmm_text_t *t,
                              int x, int y, int bw, int bh, int divider_y,
                              int alpha, int rule_q)
{
    if (!t->bg_bar || alpha <= 0) return;
    uint32_t col = t->bg_bar_col;
    int base_a = (int)C_A(col) * alpha / 255;
    if (base_a <= 0) return;
    int cr = C_R(col), cg = C_G(col), cb = C_B(col);
    if (C_A(col) == 255) {
        /* Full-frame classic Windows Movie Maker title card with rich gradient + subtle bezel */
        uint32_t top_c = wmm_rgba(cr + 28, cg + 28, cb + 28, base_a);
        uint32_t mid_c = wmm_rgba(cr, cg, cb, base_a);
        uint32_t bot_c = wmm_rgba(cr * 65 / 100, cg * 65 / 100, cb * 65 / 100, base_a);
        for (int yy = 0; yy < h; yy++) {
            int t1 = h > 1 ? yy * 255 / (h - 1) : 0;
            uint32_t row_c = t1 < 110 ? wmm_mix(top_c, mid_c, t1 * 255 / 110)
                                      : wmm_mix(mid_c, bot_c, (t1 - 110) * 255 / 145);
            for (int xx = 0; xx < w; xx++) {
                size_t i = (size_t)yy * w + xx;
                dst[i] = wmm_over(dst[i], row_c, 255);
            }
        }
        /* Subtle decorative title-card border frame */
        int inset = wmm_imax(6, wmm_imin(w, h) / 28);
        if (w > inset * 4 && h > inset * 4) {
            uint32_t rim = wmm_rgba(255, 255, 255, 42 * alpha / 255);
            for (int xx = inset; xx < w - inset; xx++) {
                dst[(size_t)inset * w + xx] = wmm_over(dst[(size_t)inset * w + xx], rim, 255);
                dst[(size_t)(h - 1 - inset) * w + xx] = wmm_over(dst[(size_t)(h - 1 - inset) * w + xx], rim, 255);
            }
            for (int yy = inset; yy < h - inset; yy++) {
                dst[(size_t)yy * w + inset] = wmm_over(dst[(size_t)yy * w + inset], rim, 255);
                dst[(size_t)yy * w + (w - 1 - inset)] = wmm_over(dst[(size_t)yy * w + (w - 1 - inset)], rim, 255);
            }
        }
        /* Thin animated divider line between title & subtitle (classic XP Movie Maker style) */
        if (divider_y >= 2 && divider_y < h - 2 && rule_q > 0) {
            int half = wmm_clamp(bw / 2, w / 8, w * 2 / 5) * rule_q / WMM_Q12;
            int rx0 = wmm_imax(0, w / 2 - half), rx1 = wmm_imin(w, w / 2 + half);
            uint32_t line_c = (t->color2 & 0xFFFFFFu) | ((uint32_t)(180 * alpha / 255) << 24);
            for (int xx = rx0; xx < rx1; xx++) {
                dst[(size_t)divider_y * w + xx] = wmm_over(dst[(size_t)divider_y * w + xx], line_c, 255);
                if (divider_y + 1 < h)
                    dst[(size_t)(divider_y + 1) * w + xx] = wmm_over(dst[(size_t)(divider_y + 1) * w + xx], line_c, 128);
            }
        }
        return;
    }
    /* Broadcast / Lower-Third translucent gradient bar with crisp accent stripe */
    int x0 = wmm_imax(0, x), y0 = wmm_imax(0, y), x1 = wmm_imin(w, x + bw), y1 = wmm_imin(h, y + bh);
    if (x1 <= x0 || y1 <= y0) return;
    int bar_h = wmm_imax(1, y1 - y0);
    uint32_t top_c = wmm_rgba(cr + 22, cg + 22, cb + 22, base_a);
    uint32_t bot_c = wmm_rgba(cr * 72 / 100, cg * 72 / 100, cb * 72 / 100, base_a);
    uint32_t hi_line = wmm_rgba(255, 255, 255, wmm_imin(255, base_a * 45 / 100));
    uint32_t accent = (t->color2 & 0xFFFFFFu) | ((uint32_t)wmm_imin(255, alpha) << 24);
    int stripe_w = (t->align == 0 && (x1 - x0) > 16) ? wmm_imax(3, w / 120) : 0;
    for (int yy = y0; yy < y1; yy++) {
        uint32_t row_c = yy == y0 ? hi_line : wmm_mix(top_c, bot_c, (yy - y0) * 255 / bar_h);
        for (int xx = x0; xx < x1; xx++) {
            size_t i = (size_t)yy * w + xx;
            if (stripe_w && xx < x0 + stripe_w) dst[i] = wmm_over(dst[i], accent, 255);
            else dst[i] = wmm_over(dst[i], row_c, 255);
        }
    }
}

void wmm_text_render(uint32_t *dst, uint32_t *tmp, int w, int h, const wmm_text_t *t,
                     int32_t local_ms, int32_t dur_ms)
{
    size_t n;
    if (!dst || !tmp || dst == tmp || !t || !wmm_frame_size(w, h, &n)) return;
    if (!t->text[0] && !t->subtext[0]) return;
    memset(tmp, 0, n * sizeof *tmp);
    int fs = wmm_clamp(t->font_size, 12, 72), sfs = wmm_clamp(fs * 2 / 3, 12, 72);
    int sub_lines = wmm_count_lines(t->subtext, sizeof t->subtext);
    int main_w = 0, sub_w = 0;
    int main_h = wmm_measure(t->text, sizeof t->text, fs, t->bold, &main_w);
    int sub_h = wmm_measure(t->subtext, sizeof t->subtext, sfs, false, &sub_w);
    int gap = sub_lines ? wmm_imax(4, fs / 3) : 0, total_h = main_h + gap + sub_h;
    int base_y = wmm_clamp(t->pos_y, 0, 1000) * h / 1000 - total_h / 2;
    int intro = dur_ms > 0 ? wmm_imax(1, wmm_imin(1100, dur_ms / 3)) : 900;
    int outro = dur_ms > 0 ? wmm_imax(1, wmm_imin(750, dur_ms / 5)) : 500;
    int q = wmm_clamp32(local_ms, 0, intro) * WMM_Q12 / intro;
    int eq = wmm_ease_out(q);
    int iq = wmm_ease_in_out(q);
    int full = dur_ms > 0 ? wmm_clamp32(local_ms, 0, dur_ms) * WMM_Q12 / dur_ms : q;
    int out_q = (dur_ms > intro + outro && local_ms > dur_ms - outro)
                ? wmm_clamp32(local_ms - (dur_ms - outro), 0, outro) * WMM_Q12 / outro : 0;
    int eout = wmm_ease_in_out(out_q);
    int anim = wmm_clamp(t->anim, 0, WMM_TANIM_COUNT - 1);
    int xoff = 0, yoff = 0, sub_xoff = 0, visible = 0x7FFFFFFF, sub_visible = 0x7FFFFFFF, extra_outline = 0;
    int anim_alpha = 255;
    int scale_x = WMM_Q12, scale_y = WMM_Q12, rot_deg10 = 0;
    bool draw_cursor = false;
    switch (anim) {
    case WMM_TANIM_TYPEWRITER: {
        int bytes = 0, sub_bytes = 0;
        while (bytes < (int)sizeof t->text && t->text[bytes]) bytes++;
        while (sub_bytes < (int)sizeof t->subtext && t->subtext[sub_bytes]) sub_bytes++;
        int type_end = WMM_Q12 * 82 / 100;
        int tp = wmm_clamp(full * WMM_Q12 / wmm_imax(1, type_end), 0, WMM_Q12);
        int tot = bytes + sub_bytes;
        visible = (tot * tp + WMM_Q12 / 2) / WMM_Q12;
        sub_visible = visible > bytes ? visible - bytes : 0;
        visible = wmm_imin(visible, bytes);
        draw_cursor = ((local_ms / 280) & 1) == 0 && (tp < WMM_Q12 || out_q == 0);
        if (out_q > 0) anim_alpha = 255 * (WMM_Q12 - eout) / WMM_Q12;
        break;
    }
    case WMM_TANIM_FLY_LEFT:
        xoff = -(w + main_w) * (WMM_Q12 - eq) / WMM_Q12 + (w + main_w) * eout / WMM_Q12;
        break;
    case WMM_TANIM_FLY_RIGHT:
        xoff = (w + main_w) * (WMM_Q12 - eq) / WMM_Q12 - (w + main_w) * eout / WMM_Q12;
        break;
    case WMM_TANIM_FLY_TOP:
        yoff = -(h + total_h) * (WMM_Q12 - eq) / WMM_Q12 - (h + total_h) * eout / WMM_Q12;
        break;
    case WMM_TANIM_FLY_BOTTOM:
        yoff = (h + total_h) * (WMM_Q12 - eq) / WMM_Q12 + (h + total_h) * eout / WMM_Q12;
        break;
    case WMM_TANIM_SCROLL:
        xoff = w - (int)((int64_t)(w + wmm_imax(main_w, sub_w)) * full / WMM_Q12);
        break;
    case WMM_TANIM_SCROLL_INV:
        xoff = -wmm_imax(main_w, sub_w) + (int)((int64_t)(w + wmm_imax(main_w, sub_w)) * full / WMM_Q12);
        break;
    case WMM_TANIM_LAYERED:
        xoff = -(w + main_w) * (WMM_Q12 - eq) / WMM_Q12;
        sub_xoff = (w + sub_w) * (WMM_Q12 - eq) / WMM_Q12;
        if (out_q > 0) anim_alpha = 255 * (WMM_Q12 - eout) / WMM_Q12;
        break;
    case WMM_TANIM_CREDITS:
        base_y = h - (int)((int64_t)full * (h + total_h) / WMM_Q12);
        break;
    case WMM_TANIM_EXPLODE_OUTLINE:
        extra_outline = (WMM_Q12 - eq) * 8 / WMM_Q12 + eout * 8 / WMM_Q12;
        scale_x = WMM_Q12 + (WMM_Q12 - eq) * 1800 / WMM_Q12 + eout * 2200 / WMM_Q12;
        scale_y = scale_x;
        anim_alpha = 255 * iq / WMM_Q12;
        if (out_q > 0) anim_alpha = anim_alpha * (WMM_Q12 - eout) / WMM_Q12;
        break;
    case WMM_TANIM_STRETCH:
        scale_x = 180 + (WMM_Q12 - 180) * eq / WMM_Q12;
        scale_y = WMM_Q12 + (WMM_Q12 - eq) * 1400 / WMM_Q12;
        if (out_q > 0) anim_alpha = 255 * (WMM_Q12 - eout) / WMM_Q12;
        break;
    case WMM_TANIM_FADE_IN_OUT:
    case WMM_TANIM_SUBTITLE_FADE:
        anim_alpha = 255 * iq / WMM_Q12;
        if (out_q > 0) anim_alpha = anim_alpha * (WMM_Q12 - eout) / WMM_Q12;
        break;
    case WMM_TANIM_NEWSPAPER:
        /* Iconic Windows Movie Maker Newspaper: 2 full spins while zooming in! */
        scale_x = 180 + (WMM_Q12 - 180) * eq / WMM_Q12;
        scale_y = scale_x;
        rot_deg10 = (WMM_Q12 - eq) * 7200 / WMM_Q12;
        if (out_q > 0) anim_alpha = 255 * (WMM_Q12 - eout) / WMM_Q12;
        break;
    case WMM_TANIM_SPORTS_SCORE:
        xoff = -(w + wmm_imax(main_w, sub_w)) * (WMM_Q12 - eq) / WMM_Q12;
        sub_xoff = xoff - (WMM_Q12 - eq) * w / (3 * WMM_Q12);
        if (out_q > 0) xoff += (w + wmm_imax(main_w, sub_w)) * eout / WMM_Q12;
        break;
    case WMM_TANIM_ZOOM_IN:
        scale_x = 260 + (WMM_Q12 - 260) * eq / WMM_Q12;
        scale_y = scale_x;
        anim_alpha = 255 * iq / WMM_Q12;
        if (out_q > 0) anim_alpha = anim_alpha * (WMM_Q12 - eout) / WMM_Q12;
        break;
    case WMM_TANIM_ZOOM_OUT:
        scale_x = WMM_Q12 + (WMM_Q12 - eq) * 4800 / WMM_Q12;
        scale_y = scale_x;
        anim_alpha = 255 * iq / WMM_Q12;
        if (out_q > 0) anim_alpha = anim_alpha * (WMM_Q12 - eout) / WMM_Q12;
        break;
    case WMM_TANIM_MOVING_TITLES: {
        int drift = w / 5;
        xoff = drift - (int)((int64_t)(drift * 2) * full / WMM_Q12);
        sub_xoff = -drift + (int)((int64_t)(drift * 2) * full / WMM_Q12);
        anim_alpha = 255 * iq / WMM_Q12;
        if (out_q > 0) anim_alpha = anim_alpha * (WMM_Q12 - eout) / WMM_Q12;
        break;
    }
    case WMM_TANIM_BOUNCE: {
        int bq = wmm_ease_bounce(q);
        yoff = -(base_y + total_h + h / 6) * (WMM_Q12 - bq) / WMM_Q12;
        if (out_q > 0) anim_alpha = 255 * (WMM_Q12 - eout) / WMM_Q12;
        break;
    }
    case WMM_TANIM_SPIN_IN: {
        /* 3D card flip around vertical axis */
        int spin_ang = (WMM_Q12 - eq) * 5400 / WMM_Q12;
        int cs = wmm_abs(wmm_cos10(spin_ang));
        scale_x = wmm_imax(48, cs * WMM_Q12 / 32767);
        anim_alpha = 255 * iq / WMM_Q12;
        if (out_q > 0) anim_alpha = anim_alpha * (WMM_Q12 - eout) / WMM_Q12;
        break;
    }
    case WMM_TANIM_STAR_WARS:
        base_y = h - (int)((int64_t)full * (h + total_h) / WMM_Q12);
        break;
    default: break;
    }
    if (anim_alpha <= 0) return;

    int bar_w = wmm_imax(main_w, sub_w), pad = wmm_imax(6, fs / 3);
    int bx = t->align == 0 ? wmm_imax(4, w / 24) - pad
           : t->align == 2 ? w - wmm_imax(4, w / 24) - bar_w - pad
                           : (w - bar_w) / 2 - pad;
    int bar_x = (anim == WMM_TANIM_SCROLL || anim == WMM_TANIM_SCROLL_INV) ? 0 : bx + xoff;
    int bar_bw = (anim == WMM_TANIM_SCROLL || anim == WMM_TANIM_SCROLL_INV) ? w : bar_w + pad * 2;
    int bar_alpha = (anim == WMM_TANIM_NEWSPAPER && C_A(t->bg_bar_col) == 255) ? 255 : anim_alpha;
    int divider_y = sub_lines ? (base_y + yoff + main_h + gap / 2) : -1;
    if (t->bg_bar && total_h > 0) {
        wmm_text_backdrop(dst, w, h, t, bar_x, base_y + yoff - pad / 2, bar_bw, total_h + pad,
                          divider_y, bar_alpha, eq);
    }

    wmm_draw_lines(tmp, w, h, t->text, sizeof t->text, fs, t->bold, t->align, base_y, xoff, yoff, visible);
    if (sub_lines) {
        wmm_draw_lines(tmp, w, h, t->subtext, sizeof t->subtext, sfs, false, t->align,
                       base_y + main_h + gap, sub_xoff ? sub_xoff : xoff, yoff, sub_visible);
    }
    if (draw_cursor) {
        /* Draw crisp blinking typewriter caret right after the last typed glyph */
        int cy_pos = base_y + yoff, cx_pos = 0, ch_h = wmm_line_height(fs, t->bold);
        if (sub_lines && sub_visible > 0) {
            int nsub = wmm_span(t->subtext, sizeof t->subtext, 0);
            int dn = wmm_imin(nsub, sub_visible);
            cx_pos = wmm_align_x(t->subtext, dn, sfs, false, t->align, w, sub_xoff ? sub_xoff : xoff)
                     + wmm_line_width(t->subtext, dn, sfs, false) + 2;
            cy_pos = base_y + main_h + gap + yoff;
            ch_h = wmm_line_height(sfs, false);
        } else {
            int nmain = wmm_span(t->text, sizeof t->text, 0);
            int dn = wmm_imin(nmain, visible);
            cx_pos = wmm_align_x(t->text, dn, fs, t->bold, t->align, w, xoff)
                     + wmm_line_width(t->text, dn, fs, t->bold) + 2;
        }
        int cw = wmm_imax(2, fs / 14);
        for (int yy = cy_pos; yy < cy_pos + ch_h - 2; yy++)
            for (int xx = cx_pos; xx < cx_pos + cw; xx++)
                wmm_mask_pixel(tmp, w, h, xx, yy, 255);
    }
#ifndef WMM_HOST_TEST
    for (size_t i = 0; i < n; i++) {
        uint32_t c = tmp[i];
        tmp[i] = wmm_imax(C_R(c), wmm_imax(C_G(c), C_B(c)));
    }
#endif
    int cx_mid = w / 2, cy_mid = wmm_clamp(base_y + yoff + total_h / 2, 0, h - 1);
    if (scale_x != WMM_Q12 || scale_y != WMM_Q12 || rot_deg10 != 0)
        wmm_mask_warp_xform(tmp, w, h, cx_mid, cy_mid, scale_x, scale_y, rot_deg10);
    if (anim == WMM_TANIM_STAR_WARS)
        wmm_mask_perspective(tmp, w, h);

    int x0, y0, x1, y1;
    if (!wmm_mask_bounds(tmp, w, h, &x0, &y0, &x1, &y1)) return;
    if (anim == WMM_TANIM_PAINT_DRIP) {
        int span = wmm_imax(1, y1 - y0 + 1);
        for (int x = x0; x <= x1; x++) {
            int col_id = x / wmm_imax(2, fs / 8);
            int drip = (int)(wmm_hash((uint32_t)col_id * 17u + 3u) & 255u) * fs / 256;
            int cut = wmm_imax(0, y0 + (span + drip) * eq / WMM_Q12 - drip / 2);
            for (int y = cut; y < h; y++) tmp[(size_t)y * w + x] = 0;
        }
        if (!wmm_mask_bounds(tmp, w, h, &x0, &y0, &x1, &y1)) return;
    }
    if (anim == WMM_TANIM_ELLIPSE_WIPE) {
        int cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
        int rx = wmm_imax(1, (x1 - x0 + 6) * eq / (2 * WMM_Q12) + 2);
        int ry = wmm_imax(1, (y1 - y0 + 6) * eq / (2 * WMM_Q12) + 2);
        int64_t r2 = (int64_t)rx * rx * ry * ry;
        for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) {
            int64_t dx = x - cx, dy = y - cy;
            int64_t d = dx * dx * ry * ry + dy * dy * rx * rx;
            if (d > r2) tmp[(size_t)y * w + x] = 0;
            else if (d > r2 * 3 / 4) {
                int feather = (int)((r2 - d) * 255 / wmm_imax(1, (int)(r2 / 4)));
                tmp[(size_t)y * w + x] = (tmp[(size_t)y * w + x] & 255u) * (uint32_t)wmm_clamp(feather, 0, 255) / 255u;
            }
        }
        if (!wmm_mask_bounds(tmp, w, h, &x0, &y0, &x1, &y1)) return;
    }
    if (anim == WMM_TANIM_MIRROR) {
        int axis = y1 + 2, reach = wmm_imin(h - axis, wmm_imin(y1 - y0 + 4, axis));
        for (int y = 0; y < reach; y++) {
            int ripple = wmm_sin10(y * 180 + local_ms / 4) * 2 / 32767;
            for (int x = x0; x <= x1; x++) {
                int cov = wmm_mask_at(tmp, w, h, x + ripple, axis - 2 - y);
                if (cov) wmm_mask_pixel(tmp, w, h, x, axis + y, cov * (reach - y) * eq / (wmm_imax(1, reach) * WMM_Q12) * 5 / 9);
            }
        }
        wmm_mask_bounds(tmp, w, h, &x0, &y0, &x1, &y1);
    }
    if (anim == WMM_TANIM_CREDITS) {
        /* Soft top/bottom edge fade for scrolling credits */
        int band = wmm_imax(8, h / 7);
        for (int y = y0; y <= y1; y++) {
            int ef = 255;
            if (y < band) ef = y * 255 / band;
            else if (y > h - 1 - band) ef = (h - 1 - y) * 255 / band;
            if (ef < 255) {
                for (int x = x0; x <= x1; x++)
                    tmp[(size_t)y * w + x] = (tmp[(size_t)y * w + x] & 255u) * (uint32_t)wmm_clamp(ef, 0, 255) / 255u;
            }
        }
    }

    int outline = wmm_clamp(t->outline_px + extra_outline, 0, 12);
    int glow = wmm_clamp(t->outer_glow_px, 0, 12), shadow = wmm_clamp(t->outer_shadow_px, 0, 16);
    int margin = wmm_imax(outline, wmm_imax(glow, shadow)) + 2;
    int lx = wmm_imax(0, x0 - margin), rx = wmm_imin(w - 1, x1 + margin);
    int ty = wmm_imax(0, y0 - margin), by = wmm_imin(h - 1, y1 + margin);
    if (shadow > 0) {
        for (int y = ty; y <= by; y++) for (int x = lx; x <= rx; x++) {
            int cov = wmm_mask_at(tmp, w, h, x - shadow, y - shadow);
            if (cov) {
                size_t i = (size_t)y * w + x;
                uint32_t sc = (t->outer_shadow_col & 0xFFFFFFu) | ((uint32_t)(cov * C_A(t->outer_shadow_col) / 255 * anim_alpha / 255) << 24);
                dst[i] = wmm_over(dst[i], sc, 255);
            }
        }
    }
    if (glow > 0) {
        for (int y = ty; y <= by; y++) for (int x = lx; x <= rx; x++) {
            int best = 0;
            for (int yy = -glow; yy <= glow; yy++) for (int xx = -glow; xx <= glow; xx++) {
                int d = wmm_imax(wmm_abs(xx), wmm_abs(yy));
                int cov = wmm_mask_at(tmp, w, h, x + xx, y + yy) * (glow + 1 - d) / (glow + 1);
                best = wmm_imax(best, cov);
            }
            best = best * 2 / 3;
            if (best) {
                size_t i = (size_t)y * w + x;
                uint32_t gc = (t->outer_glow_col & 0xFFFFFFu) | ((uint32_t)(best * C_A(t->outer_glow_col) / 255 * anim_alpha / 255) << 24);
                dst[i] = wmm_over(dst[i], gc, 255);
            }
        }
    }
    if (outline > 0) {
        for (int y = ty; y <= by; y++) for (int x = lx; x <= rx; x++) {
            int best = 0;
            for (int yy = -outline; yy <= outline; yy++) for (int xx = -outline; xx <= outline; xx++)
                if (xx * xx + yy * yy <= outline * outline) best = wmm_imax(best, wmm_mask_at(tmp, w, h, x + xx, y + yy));
            if (best) {
                size_t i = (size_t)y * w + x;
                uint32_t oc = (t->outline_col & 0xFFFFFFu) | ((uint32_t)(best * C_A(t->outline_col) / 255 * anim_alpha / 255) << 24);
                dst[i] = wmm_over(dst[i], oc, 255);
            }
        }
    }
    for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) {
        int cov = wmm_mask_at(tmp, w, h, x, y);
        if (!cov) continue;
        int grad = t->fill_mode == 1 ? (y - y0) * 255 / wmm_imax(1, y1 - y0)
                 : t->fill_mode == 2 ? (x - x0) * 255 / wmm_imax(1, x1 - x0) : 0;
        uint32_t fc = wmm_mix(t->color1, t->color2, grad);
        fc = (fc & 0xFFFFFFu) | ((uint32_t)(cov * C_A(fc) / 255 * anim_alpha / 255) << 24);
        size_t i = (size_t)y * w + x;
        dst[i] = wmm_over(dst[i], fc, 255);
    }
    if (t->inner_shadow) {
        for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) {
            int cov = wmm_mask_at(tmp, w, h, x, y);
            if (!cov) continue;
            int edge = cov - wmm_mask_at(tmp, w, h, x - 1, y - 1);
            if (edge <= 0) continue;
            uint32_t sc = (t->inner_shadow_col & 0xFFFFFFu) | ((uint32_t)(edge * C_A(t->inner_shadow_col) / 255 * anim_alpha / 255) << 24);
            size_t i = (size_t)y * w + x;
            dst[i] = wmm_over(dst[i], sc, 255);
        }
    }
    if (t->inner_glow) {
        for (int y = y0; y <= y1; y++) for (int x = x0; x <= x1; x++) {
            int cov = wmm_mask_at(tmp, w, h, x, y);
            if (!cov) continue;
            int around = wmm_imin(wmm_imin(wmm_mask_at(tmp, w, h, x - 1, y), wmm_mask_at(tmp, w, h, x + 1, y)),
                                  wmm_imin(wmm_mask_at(tmp, w, h, x, y - 1), wmm_mask_at(tmp, w, h, x, y + 1)));
            int edge = (cov - around) / 2;
            if (edge <= 0) continue;
            uint32_t gc = (t->inner_glow_col & 0xFFFFFFu) | ((uint32_t)(edge * C_A(t->inner_glow_col) / 255 * anim_alpha / 255) << 24);
            size_t i = (size_t)y * w + x;
            dst[i] = wmm_over(dst[i], gc, 255);
        }
    }
}
