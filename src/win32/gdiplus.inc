/* gdiplus.dll (included by user32.c, so it can reach GDI bitmaps): the flat GDI+ API for
 * images, the part programs use to load pictures, scale and turn them, draw them on one
 * another, swap them with GDI bitmaps and save them (BMP, PNG). Images are decoded by the
 * OS's own decoders (PNG, JPEG, GIF, BMP). Also ole32's CreateStreamOnHGlobal, the
 * memory stream programs hand GDI+ their pictures in. Drawing shapes and text through GDI+
 * (pens, brushes, paths) is not here. */
#include "apps.h"
#include "raster.h"

typedef uint32_t ULONG;
typedef int GpStatus;
enum { GpOk = 0, GpGenericError = 1, GpInvalidParameter = 2, GpOutOfMemory = 3, GpNotImplemented = 6, GpWin32Error = 7, GpUnknownImageFormat = 13 };
typedef int32_t HRESULT_T;
#define S_OK_ 0
#define E_POINTER_ ((HRESULT_T)0x80004003)
#define E_NOINTERFACE_ ((HRESULT_T)0x80004002)
#define E_NOTIMPL_ ((HRESULT_T)0x80004001)
#define STG_E_INVALIDFUNCTION_ ((HRESULT_T)0x80030001)

/* ---------------- memory streams (IStream on an HGLOBAL) ---------------- */
typedef struct { void **vt; int refs; uint8_t *data; uint32_t size, cap, pos; bool own; bool free_on_release; } mstream_t;
static void *mstream_vt[14];
static HRESULT_T WINAPI ms_qi(mstream_t *s, const void *iid, void **out) { (void)iid; if (!out) return E_POINTER_; *out = s; s->refs++; return S_OK_; }
static ULONG WINAPI ms_addref(mstream_t *s) { return ++s->refs; }
static ULONG WINAPI ms_release(mstream_t *s) {
    if (--s->refs > 0) return s->refs;
    if (s->own) kfree(s->data);
    kfree(s);
    return 0;
}
static HRESULT_T WINAPI ms_read(mstream_t *s, void *pv, ULONG cb, ULONG *got) {
    uint32_t n = s->pos < s->size ? MIN(cb, s->size - s->pos) : 0;
    if (n && pv) memcpy(pv, s->data + s->pos, n);
    s->pos += n;
    if (got) *got = n;
    return n < cb ? 1 : S_OK_;                                     /* S_FALSE at the end */
}
static bool ms_grow(mstream_t *s, uint32_t need) {
    if (need <= s->cap) return true;
    uint32_t cap = MAX(need, s->cap * 2 + 256);
    uint8_t *d = kmalloc(cap);
    if (!d) return false;
    if (s->data) memcpy(d, s->data, s->size);
    if (s->own) kfree(s->data);
    s->data = d; s->cap = cap; s->own = true;
    return true;
}
static HRESULT_T WINAPI ms_write(mstream_t *s, const void *pv, ULONG cb, ULONG *put) {
    if (!ms_grow(s, s->pos + cb)) return (HRESULT_T)0x8007000E;
    if (pv) memcpy(s->data + s->pos, pv, cb);
    s->pos += cb; if (s->pos > s->size) s->size = s->pos;
    if (put) *put = cb;
    return S_OK_;
}
static HRESULT_T WINAPI ms_seek(mstream_t *s, int64_t move, DWORD origin, uint64_t *newpos) {
    int64_t base = origin == 0 ? 0 : origin == 1 ? (int64_t)s->pos : (int64_t)s->size;
    int64_t p = base + move;
    if (p < 0 || origin > 2) return STG_E_INVALIDFUNCTION_;
    s->pos = (uint32_t)p;
    if (newpos) *newpos = (uint64_t)p;
    return S_OK_;
}
static HRESULT_T WINAPI ms_setsize(mstream_t *s, uint64_t n) { if (!ms_grow(s, (uint32_t)n)) return (HRESULT_T)0x8007000E; s->size = (uint32_t)n; return S_OK_; }
static HRESULT_T WINAPI ms_copyto(mstream_t *s, void *dst, uint64_t cb, uint64_t *rd, uint64_t *wr) { (void)s; (void)dst; (void)cb; (void)rd; (void)wr; return E_NOTIMPL_; }
static HRESULT_T WINAPI ms_commit(mstream_t *s, DWORD f) { (void)s; (void)f; return S_OK_; }
static HRESULT_T WINAPI ms_revert(mstream_t *s) { (void)s; return S_OK_; }
static HRESULT_T WINAPI ms_lock(mstream_t *s, uint64_t o, uint64_t n, DWORD t) { (void)s; (void)o; (void)n; (void)t; return STG_E_INVALIDFUNCTION_; }
/* STATSTG: name, type, then the size (at 8 on 32-bit, 16 on 64-bit), times, mode, locks, clsid... */
typedef struct { void *name; DWORD type; uint64_t size; uint8_t rest[48]; } statstg_t;
static HRESULT_T WINAPI ms_stat(mstream_t *s, statstg_t *st, DWORD flag) {
    (void)flag; if (!st) return E_POINTER_;
    memset(st, 0, sizeof *st); st->type = 2; st->size = s->size;      /* STGTY_STREAM */
    return S_OK_;
}
static HRESULT_T WINAPI ms_clone(mstream_t *s, void **out) { (void)s; if (out) *out = NULL; return E_NOTIMPL_; }
static mstream_t *mstream_new(uint8_t *data, uint32_t size, bool own) {
    if (!mstream_vt[0]) {
        void *f[14] = { ms_qi, ms_addref, ms_release, ms_read, ms_write, ms_seek, ms_setsize, ms_copyto, ms_commit, ms_revert, ms_lock, ms_lock, ms_stat, ms_clone };
        memcpy(mstream_vt, f, sizeof f);
    }
    mstream_t *s = kzalloc(sizeof *s);
    if (!s) return NULL;
    s->vt = mstream_vt; s->refs = 1; s->data = data; s->size = size; s->cap = own ? size : 0; s->own = own;
    return s;
}
/* the stream reads the HGLOBAL in place (here an HGLOBAL is its own pointer), or starts empty */
static HRESULT_T WINAPI CreateStreamOnHGlobal(void *h, BOOL del, void **out) {
    if (!out) return E_POINTER_;
    mstream_t *s = h ? mstream_new(h, w32_msize(h), false) : mstream_new(NULL, 0, true);
    if (!s) return (HRESULT_T)0x8007000E;
    (void)del;
    *out = s;
    return S_OK_;
}

/* ---------------- images ---------------- */
#define GPIMG_MAGIC 0x47504931
#define GPGFX_MAGIC 0x47504731
#define GPBRUSH_MAGIC 0x47504252
#define GPPEN_MAGIC 0x47505045
#define GPPATH_MAGIC 0x47505041
#define GPREG_MAGIC 0x47505247
#define GPMAT_MAGIC 0x47504D41
#define GPFAM_MAGIC 0x47504641
#define GPFONT_MAGIC 0x4750464E
#define GPSF_MAGIC 0x47505346
#define GPIA_MAGIC 0x47504941
#define GPSTATE_MAGIC 0x47505354
typedef struct { uint32_t magic; canvas_t *c; } gpimage_t;              /* 0xAARRGGBB pixels */
typedef struct {
    uint32_t magic; canvas_t *c; dc_t *dc; bool image_target;
    int interp, smooth, compq, pixoff, unit, pagemode, text_hint, text_aa;
    float page_scale, xf[6];
    bool clip_set; rgn_t clip;
    uint32_t text_contrast;
    struct gpstate *states;
} gpgfx_t;
typedef struct gpstate {
    uint32_t magic; struct gpstate *next;
    int interp, smooth, compq, pixoff, unit, pagemode, text_hint, text_aa;
    float page_scale, xf[6];
    bool clip_set; rgn_t clip;
    uint32_t text_contrast;
} gpstate_t;
typedef struct {
    uint32_t magic; int type; uint32_t color, color2, fore, back;
    float x1, y1, x2, y2; int wrap, hatch;
} gpbrush_t;
typedef struct {
    uint32_t magic; uint32_t color, color2; float width;
    int unit, dashstyle, dashcap, linejoin, linecap, align, brush_type;
    float x1, y1, x2, y2; float *dash; int ndash;
} gppen_t;
typedef struct {
    uint32_t magic; float *pts; uint8_t *types; int cap; int n, fillmode; bool need_start;
} gppath_t;
typedef struct { uint32_t magic; rgn_t r; bool infinite; } gpreg_t;
typedef struct { uint32_t magic; float m[6]; } gpmatrix_t;
typedef struct { uint32_t magic; char name[64]; int index; } gpfamily_t;
typedef struct { uint32_t magic; gpfamily_t *family; float size; int style, unit, gdipfont; } gpfont_t;
typedef struct { uint32_t magic; uint32_t flags; int align, line_align, trimming, hotkey; } gpsf_t;
typedef struct {
    uint32_t magic; bool cm_on, gamma_on, threshold_on, keys_on;
    float cm[5][5]; float gamma, threshold; uint32_t key_lo, key_hi;
    int wrap; bool wrap_set;
} gpia_t;
static gpimage_t *IMG(void *p) { gpimage_t *i = p; return i && i->magic == GPIMG_MAGIC && i->c ? i : NULL; }
static gpgfx_t *GFX(void *p) { gpgfx_t *g = p; return g && g->magic == GPGFX_MAGIC && g->c ? g : NULL; }
static void gp_mat_identity(float *m) { m[0] = 1; m[1] = 0; m[2] = 0; m[3] = 1; m[4] = 0; m[5] = 0; }
static void gp_mat_mul(float *out, const float *a, const float *b) {
    float r[6];
    r[0] = a[0] * b[0] + a[1] * b[2]; r[1] = a[0] * b[1] + a[1] * b[3];
    r[2] = a[2] * b[0] + a[3] * b[2]; r[3] = a[2] * b[1] + a[3] * b[3];
    r[4] = a[4] * b[0] + a[5] * b[2] + b[4]; r[5] = a[4] * b[1] + a[5] * b[3] + b[5];
    memcpy(out, r, sizeof r);
}
static bool gp_mat_invert(const float *m, float *inv) {
    float det = m[0] * m[3] - m[1] * m[2];
    float ad = det < 0 ? -det : det;
    if (ad < 1e-9f) return false;
    inv[0] = m[3] / det; inv[1] = -m[1] / det; inv[2] = -m[2] / det; inv[3] = m[0] / det;
    inv[4] = -(m[4] * inv[0] + m[5] * inv[2]); inv[5] = -(m[4] * inv[1] + m[5] * inv[3]);
    return true;
}
static void gp_apply_op(float *m, const float *op, int order) {
    if (order == 1) gp_mat_mul(m, m, op); else gp_mat_mul(m, op, m);
}
static void gp_translate(float *m, float dx, float dy, int order) { float n[6]; gp_mat_identity(n); n[4] = dx; n[5] = dy; gp_apply_op(m, n, order); }
static void gp_scale(float *m, float sx, float sy, int order) { float n[6]; gp_mat_identity(n); n[0] = sx; n[3] = sy; gp_apply_op(m, n, order); }
static double gp_sin(double x) {
    while (x > 3.14159265358979323846) x -= 6.28318530717958647692;
    while (x < -3.14159265358979323846) x += 6.28318530717958647692;
    double term = x, sum = x;
    for (int i = 1; i < 14; i++) { term *= -x * x / ((2 * i) * (2 * i + 1)); sum += term; }
    return sum;
}
static double gp_cos(double x) {
    while (x > 3.14159265358979323846) x -= 6.28318530717958647692;
    while (x < -3.14159265358979323846) x += 6.28318530717958647692;
    double term = 1, sum = 1;
    for (int i = 1; i < 14; i++) { term *= -x * x / ((2 * i - 1) * (2 * i)); sum += term; }
    return sum;
}
static void gp_rotate(float *m, float deg, int order) {
    double a = deg * 3.14159265358979323846 / 180.0;
    float c = (float)gp_cos(a), s = (float)gp_sin(a);
    float n[6] = { c, s, -s, c, 0, 0 };
    gp_apply_op(m, n, order);
}
static void gp_gfx_init(gpgfx_t *g, canvas_t *c, dc_t *dc, bool image_target) {
    g->magic = GPGFX_MAGIC; g->c = c; g->dc = dc; g->image_target = image_target;
    g->interp = 3; g->smooth = 0; g->compq = 2; g->pixoff = 0; g->unit = 2; g->page_scale = 1.0f;
    gp_mat_identity(g->xf); g->text_contrast = 4; g->text_hint = 0; g->text_aa = 0;
    g->clip_set = false; memset(&g->clip, 0, sizeof g->clip); g->states = NULL;
}
static void gp_map(const gpgfx_t *g, float x, float y, float *ox, float *oy) {
    float bx = g->dc ? (float)g->dc->ox : 0, by = g->dc ? (float)g->dc->oy : 0;
    *ox = g->xf[0] * x + g->xf[2] * y + g->xf[4] + bx;
    *oy = g->xf[1] * x + g->xf[3] * y + g->xf[5] + by;
}
static float gp_unitscale(const gpgfx_t *g) {
    double sx = rgn_sqrt((double)g->xf[0] * g->xf[0] + (double)g->xf[1] * g->xf[1]);
    double sy = rgn_sqrt((double)g->xf[2] * g->xf[2] + (double)g->xf[3] * g->xf[3]);
    if (sx == 0 && sy == 0) return 1.0f;
    return (float)(sx > sy ? sx : sy);
}
static int32_t gp_fix(float v) {
    double q = (double)v * 64.0;
    if (q > 0x1FFFFFFF) q = 0x1FFFFFFF; if (q < -0x1FFFFFFF) q = -0x1FFFFFFF;
    return (int32_t)(q >= 0 ? q + 0.5 : q - 0.5);
}
static void gp_rgn_ref(rgn_t *t, const rect_t *r, int n) {
    memset(t, 0, sizeof *t);
    if (r && n > 0) { t->rects = (rect_t *)r; t->n = n; t->cap = n; rgn_recalc(t); }
}
typedef struct { canvas_t *c; rect_t old_clip; const rect_t *old_rgn; int old_n; dc_t *dc; rgn_t rgn; bool use_rgn; } gp_save_t;
static void gp_begin(gpgfx_t *g, gp_save_t *sv) {
    canvas_t *c = g->c;
    sv->c = c; sv->old_clip = c->clip; sv->old_rgn = c->clip_rgn; sv->old_n = c->clip_rgn_n; sv->dc = g->dc; sv->use_rgn = false;
    memset(&sv->rgn, 0, sizeof sv->rgn);
    if (sv->dc && sv->dc->bitmap && sv->dc->bitmap->dib && sv->dc->memdc) dib_in_gp(sv->dc->bitmap);
    rect_t base = rect_intersect(R(0, 0, c->w, c->h), sv->old_clip);
    if (sv->dc) base = rect_intersect(base, sv->dc->clip);
    bool need = g->clip_set || (sv->dc && sv->dc->clip_rgn.n) || (sv->old_rgn && sv->old_n > 0);
    if (!need) { c->clip = base; c->clip_rgn = sv->old_rgn; c->clip_rgn_n = sv->old_n; return; }
    rgn_t rg; memset(&rg, 0, sizeof rg);
    if (base.w > 0 && base.h > 0) rgn_set_rect(&rg, base.x, base.y, base.x + base.w, base.y + base.h);
    if (g->clip_set) rgn_combine(&rg, &rg, &g->clip, 1);
    if (sv->dc && sv->dc->clip_rgn.n) rgn_combine(&rg, &rg, &sv->dc->clip_rgn, 1);
    if (sv->old_rgn && sv->old_n > 0) { rgn_t tmp; gp_rgn_ref(&tmp, sv->old_rgn, sv->old_n); rgn_combine(&rg, &rg, &tmp, 1); }
    sv->rgn = rg; sv->use_rgn = true;
    c->clip_rgn = rg.n ? rg.rects : NULL; c->clip_rgn_n = rg.n;
    c->clip = rg.n ? R(rg.l, rg.t, rg.r - rg.l, rg.b - rg.t) : R(0, 0, 0, 0);
}
static void gp_end(gp_save_t *sv) {
    canvas_t *c = sv->c;
    c->clip = sv->old_clip; c->clip_rgn = sv->old_rgn; c->clip_rgn_n = sv->old_n;
    if (sv->use_rgn) rgn_free_data(&sv->rgn);
    if (sv->dc && sv->dc->bitmap && sv->dc->bitmap->dib && sv->dc->memdc) dib_out_gp(sv->dc->bitmap);
    if (sv->dc && !sv->dc->memdc) { if (sv->dc->win && sv->dc->win->layered) layered_apply(sv->dc->win); wm_need_redraw = true; }
}
static bool gp_clip_active(gpgfx_t *g, int x, int y) {
    gp_save_t sv; gp_begin(g, &sv);
    bool ok = canvas_in_clip(sv.c, x, y);
    gp_end(&sv);
    return ok;
}
static gpimage_t *img_new(canvas_t *c) {
    if (!c) return NULL;
    gpimage_t *i = kzalloc(sizeof *i);
    if (!i) { canvas_free(c); return NULL; }
    i->magic = GPIMG_MAGIC; i->c = c;
    return i;
}

static GpStatus WINAPI GdiplusStartup(uintptr_t *token, const void *input, void *output) {
    (void)input;
    if (!token) return GpInvalidParameter;
    *token = 1;
    if (output) memset(output, 0, 2 * sizeof(void *));               /* no background thread hooks */
    return GpOk;
}
static void WINAPI GdiplusShutdown(uintptr_t token) { (void)token; }
static void *WINAPI GdipAlloc(size_t n) { return kmalloc(n ? n : 1); }
static void WINAPI GdipFree(void *p) { kfree(p); }

/* a whole stream (from where it stands) through its own Read */
typedef HRESULT_T (WINAPI *stream_read_t)(void *, void *, ULONG, ULONG *);
static GpStatus WINAPI GdipCreateBitmapFromStream(void *stream, void **out) {
    if (!stream || !out) return GpInvalidParameter;
    *out = NULL;
    stream_read_t rd = (stream_read_t)(*(void ***)stream)[3];
    uint32_t cap = 65536, n = 0;
    uint8_t *buf = kmalloc(cap);
    if (!buf) return GpOutOfMemory;
    for (;;) {
        if (n == cap) { uint8_t *b2 = kmalloc(cap * 2); if (!b2) { kfree(buf); return GpOutOfMemory; } memcpy(b2, buf, n); kfree(buf); buf = b2; cap *= 2; }
        ULONG got = 0;
        HRESULT_T r = rd(stream, buf + n, cap - n, &got);
        n += got;
        if (r < 0 || got == 0) break;
    }
    char e[96];
    canvas_t *c = image_decode(buf, n, e, sizeof e);
    kfree(buf);
    if (!c) { klog("gdiplus: cannot decode a %u-byte image: %s", n, e); return GpUnknownImageFormat; }
    gpimage_t *i = img_new(c);
    if (!i) return GpOutOfMemory;
    *out = i;
    return GpOk;
}
static GpStatus WINAPI GdipCreateBitmapFromStreamICM(void *stream, void **out) { return GdipCreateBitmapFromStream(stream, out); }
static GpStatus WINAPI GdipLoadImageFromStream(void *stream, void **out) { return GdipCreateBitmapFromStream(stream, out); }

static GpStatus WINAPI GdipCreateBitmapFromHBITMAP(uintptr_t hbm, uintptr_t hpal, void **out) {
    (void)hpal;
    if (!out) return GpInvalidParameter;
    *out = NULL;
    gdiobj_t *o = OBJ(hbm);
    if (!o || o->type != OBJ_BITMAP || !o->bmp) return GpInvalidParameter;
    if (o->dib) dib_in(o);                                            /* the program's bits into the picture */
    canvas_t *c = canvas_new(o->bmp->w, o->bmp->h);
    if (!c) return GpOutOfMemory;
    for (int y = 0; y < c->h; y++)
        for (int x = 0; x < c->w; x++) c->px[y * c->stride + x] = o->bmp->px[y * o->bmp->stride + x] | 0xFF000000u;
    gpimage_t *i = img_new(c);
    if (!i) return GpOutOfMemory;
    *out = i;
    return GpOk;
}
/* PixelFormat32bppARGB 0x26200A, 32bppPARGB 0xE200B, 32bppRGB 0x22009, 24bppRGB 0x21808 */
static GpStatus WINAPI GdipCreateBitmapFromScan0(INT w, INT h, INT stride, INT fmt, const uint8_t *scan0, void **out) {
    if (!out || w <= 0 || h <= 0) return GpInvalidParameter;
    *out = NULL;
    canvas_t *c = canvas_new(w, h);
    if (!c) return GpOutOfMemory;
    bool alpha = fmt == 0x26200A || fmt == 0xE200B;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t v = alpha ? 0 : 0xFF000000u;
            if (scan0) {
                const uint8_t *row = stride >= 0 ? scan0 + (size_t)y * stride : scan0 - (size_t)y * (size_t)(-stride);
                if (fmt == 0x21808) v = 0xFF000000u | row[x * 3 + 2] << 16 | row[x * 3 + 1] << 8 | row[x * 3];
                else { const uint8_t *p = row + x * 4; v = (uint32_t)p[3] << 24 | p[2] << 16 | p[1] << 8 | p[0]; if (!alpha) v |= 0xFF000000u; }
            }
            c->px[y * c->stride + x] = v;
        }
    gpimage_t *i = img_new(c);
    if (!i) return GpOutOfMemory;
    *out = i;
    return GpOk;
}
static GpStatus WINAPI GdipGetImageWidth(void *img, UINT *w) { gpimage_t *i = IMG(img); if (!i || !w) return GpInvalidParameter; *w = i->c->w; return GpOk; }
static GpStatus WINAPI GdipGetImageHeight(void *img, UINT *h) { gpimage_t *i = IMG(img); if (!i || !h) return GpInvalidParameter; *h = i->c->h; return GpOk; }
static GpStatus WINAPI GdipCloneImage(void *img, void **out) {
    gpimage_t *i = IMG(img);
    if (!i || !out) return GpInvalidParameter;
    canvas_t *c = canvas_new(i->c->w, i->c->h);
    if (!c) return GpOutOfMemory;
    for (int y = 0; y < c->h; y++) memcpy(c->px + y * c->stride, i->c->px + y * i->c->stride, c->w * 4);
    *out = img_new(c);
    return *out ? GpOk : GpOutOfMemory;
}
static GpStatus WINAPI GdipDisposeImage(void *img) {
    gpimage_t *i = IMG(img);
    if (!i) return GpInvalidParameter;
    canvas_free(i->c); i->magic = 0; kfree(i);
    return GpOk;
}
/* RotateFlipType: 0 none, 1 90, 2 180, 3 270 (clockwise), 4..7 the same then flipped left-right */
static GpStatus WINAPI GdipImageRotateFlip(void *img, INT type) {
    gpimage_t *i = IMG(img);
    if (!i || type < 0 || type > 7) return GpInvalidParameter;
    if (type == 0) return GpOk;
    int rot = type & 3; bool flip = type >= 4;
    int w = i->c->w, h = i->c->h, nw = rot & 1 ? h : w, nh = rot & 1 ? w : h;
    canvas_t *c = canvas_new(nw, nh);
    if (!c) return GpOutOfMemory;
    for (int y = 0; y < nh; y++)
        for (int x = 0; x < nw; x++) {
            int dx = flip ? nw - 1 - x : x;
            int sx, sy;
            switch (rot) {
            case 0: sx = dx; sy = y; break;
            case 1: sx = y; sy = h - 1 - dx; break;
            case 2: sx = w - 1 - dx; sy = h - 1 - y; break;
            default: sx = w - 1 - y; sy = dx; break;
            }
            c->px[y * c->stride + x] = i->c->px[sy * i->c->stride + sx];
        }
    canvas_free(i->c); i->c = c;
    return GpOk;
}
/* an HBITMAP of the picture, with what is transparent over the background colour */
static GpStatus WINAPI GdipCreateHBITMAPFromBitmap(void *img, uintptr_t *out, uint32_t bg) {
    gpimage_t *i = IMG(img);
    if (!i || !out) return GpInvalidParameter;
    *out = 0;
    /* a 32-bit bottom-up DIB section, as GDI+ makes: GetObject gives the program its pixels,
     * last row first (programs hand them to glTexImage2D as they are) */
    BIH bi = { 40, i->c->w, i->c->h, 1, 32, 0, 0, 0, 0, 0, 0 };
    void *bits = NULL;
    gdiobj_t *o = OBJ(CreateDIBSection(0, &bi, 0, &bits, 0, 0));
    if (!o || !bits) return GpOutOfMemory;
    /* premultiplied ARGB with the alpha kept; a background colour (other than black) fills in
     * where the picture is not opaque, as GDI+ does */
    uint32_t *d = bits;
    bool fill = (bg & 0xFFFFFF) != 0;
    for (int y = 0; y < i->c->h; y++)
        for (int x = 0; x < i->c->w; x++) {
            uint32_t s = i->c->px[y * i->c->stride + x], a = s >> 24;
            uint32_t r = ((s >> 16) & 255) * a / 255, g = ((s >> 8) & 255) * a / 255, b = (s & 255) * a / 255;
            if (fill && a != 255) { r += ((bg >> 16) & 255) * (255 - a) / 255; g += ((bg >> 8) & 255) * (255 - a) / 255; b += (bg & 255) * (255 - a) / 255; a = 255; }
            d[(size_t)(i->c->h - 1 - y) * i->c->w + x] = a << 24 | r << 16 | g << 8 | b;
        }
    dib_in(o);
    *out = (uintptr_t)o;
    return GpOk;
}

/* ---------------- GDI+ paths ---------------- */
static bool gp_path_reserve(gppath_t *p, int extra) {
    if (p->n + extra <= p->cap) return true;
    int nc = p->cap ? p->cap * 2 : 16;
    while (nc < p->n + extra) nc *= 2;
    float *np = krealloc(p->pts, (size_t)nc * 2 * sizeof(float));
    if (!np) return false;
    p->pts = np;
    uint8_t *nt = krealloc(p->types, (size_t)nc);
    if (!nt) return false;
    p->types = nt; p->cap = nc;
    return true;
}
static bool gp_path_push(gppath_t *p, float x, float y, uint8_t t) {
    if (!gp_path_reserve(p, 1)) return false;
    p->pts[2 * p->n] = x; p->pts[2 * p->n + 1] = y; p->types[p->n++] = t;
    return true;
}
static void gp_path_start_at(gppath_t *p, float x, float y) { p->need_start = false; gp_path_push(p, x, y, 0); }
static void gp_path_line_to(gppath_t *p, float x, float y) { gp_path_push(p, x, y, 1); }
static void gp_path_close(gppath_t *p) { if (p->n) { p->types[p->n - 1] |= 0x80; p->need_start = true; } }
static void gp_path_free(gppath_t *p) { if (!p) return; if (p->pts) kfree(p->pts); if (p->types) kfree(p->types); memset(p, 0, sizeof *p); }
static void gp_add_line2(gppath_t *p, float x1, float y1, float x2, float y2) {
    if (p->need_start || p->n == 0) { gp_path_start_at(p, x1, y1); }
    else {
        float lx = p->pts[2 * (p->n - 1)], ly = p->pts[2 * (p->n - 1) + 1];
        float dx = lx - x1, dy = ly - y1;
        if (dx > 0.01f || dx < -0.01f || dy > 0.01f || dy < -0.01f) gp_path_start_at(p, x1, y1);
    }
    gp_path_line_to(p, x2, y2);
}
static void gp_add_rect2(gppath_t *p, float x, float y, float w, float h) {
    gp_path_start_at(p, x, y); gp_path_line_to(p, x + w, y); gp_path_line_to(p, x + w, y + h); gp_path_line_to(p, x, y + h); gp_path_close(p);
}
static void gp_add_ellipse2(gppath_t *p, float x, float y, float w, float h) {
    float cx = x + w / 2, cy = y + h / 2, rx = w / 2, ry = h / 2;
    int n = 48;
    for (int i = 0; i <= n; i++) {
        double a = 6.28318530717958647692 * i / n;
        float px = cx + rx * (float)gp_cos(a), py = cy + ry * (float)gp_sin(a);
        if (i == 0) gp_path_start_at(p, px, py); else gp_path_line_to(p, px, py);
    }
    gp_path_close(p);
}
static void gp_add_arc2(gppath_t *p, float x, float y, float w, float h, float start, float sweep, bool pie) {
    float cx = x + w / 2, cy = y + h / 2, rx = w / 2, ry = h / 2;
    int n = (int)((sweep < 0 ? -sweep : sweep) * 0.5f);
    if (n < 8) n = 8; if (n > 180) n = 180;
    for (int i = 0; i <= n; i++) {
        double a = (start + sweep * i / n) * 3.14159265358979323846 / 180.0;
        float px = cx + rx * (float)gp_cos(a), py = cy + ry * (float)gp_sin(a);
        if (i == 0) { if (p->need_start || p->n == 0) gp_path_start_at(p, px, py); else { gp_add_line2(p, p->pts[2 * (p->n - 1)], p->pts[2 * (p->n - 1) + 1], px, py); } }
        else gp_path_line_to(p, px, py);
    }
    if (pie) { gp_path_line_to(p, cx, cy); gp_path_close(p); }
}
static void gp_add_bezier2(gppath_t *p, float x1, float y1, float x2, float y2, float x3, float y3, float x4, float y4) {
    if (p->need_start || p->n == 0) gp_path_start_at(p, x1, y1);
    for (int i = 1; i <= 20; i++) {
        float t = i / 20.0f, u = 1 - t;
        float a = u * u * u, b = 3 * u * u * t, c = 3 * u * t * t, d = t * t * t;
        gp_path_line_to(p, a * x1 + b * x2 + c * x3 + d * x4, a * y1 + b * y2 + c * y3 + d * y4);
    }
}
static void gp_add_poly2(gppath_t *p, const float *pts, int count, bool close) {
    if (!pts || count < 1) return;
    gp_path_start_at(p, pts[0], pts[1]);
    for (int i = 1; i < count; i++) gp_path_line_to(p, pts[2 * i], pts[2 * i + 1]);
    if (close) gp_path_close(p);
}
static void gp_add_poly_i(gppath_t *p, const int32_t *pts, int count, bool close) {
    if (!pts || count < 1) return;
    gp_path_start_at(p, (float)pts[0], (float)pts[1]);
    for (int i = 1; i < count; i++) gp_path_line_to(p, (float)pts[2 * i], (float)pts[2 * i + 1]);
    if (close) gp_path_close(p);
}
static GpStatus WINAPI GdipCreatePath(int fillMode, void **path) {
    if (!path) return GpInvalidParameter;
    gppath_t *p = kzalloc(sizeof *p);
    if (!p) return GpOutOfMemory;
    p->magic = GPPATH_MAGIC; p->fillmode = fillMode; p->need_start = true;
    *path = p;
    return GpOk;
}
static GpStatus WINAPI GdipCreatePath2(const float *pts, const uint8_t *types, INT count, int fillMode, void **path) {
    if (!path) return GpInvalidParameter;
    GpStatus st = GdipCreatePath(fillMode, path);
    if (st != GpOk) return st;
    gppath_t *p = *path;
    for (INT i = 0; i < count; i++) {
        uint8_t t = types ? types[i] : (uint8_t)(i ? 1 : 0);
        gp_path_push(p, pts[2 * i], pts[2 * i + 1], t);
    }
    if (p->n == 0 || (p->types[p->n - 1] & 0x80)) p->need_start = true;
    return GpOk;
}
static GpStatus WINAPI GdipCreatePath2I(const int32_t *pts, const uint8_t *types, INT count, int fillMode, void **path) {
    if (!path) return GpInvalidParameter;
    GpStatus st = GdipCreatePath(fillMode, path);
    if (st != GpOk) return st;
    gppath_t *p = *path;
    for (INT i = 0; i < count; i++) {
        uint8_t t = types ? types[i] : (uint8_t)(i ? 1 : 0);
        gp_path_push(p, (float)pts[2 * i], (float)pts[2 * i + 1], t);
    }
    if (p->n == 0 || (p->types[p->n - 1] & 0x80)) p->need_start = true;
    return GpOk;
}
static GpStatus WINAPI GdipClonePath(void *path, void **out) {
    gppath_t *p = path;
    if (!p || p->magic != GPPATH_MAGIC || !out) return GpInvalidParameter;
    gppath_t *q = kzalloc(sizeof *q);
    if (!q) return GpOutOfMemory;
    q->magic = GPPATH_MAGIC; q->fillmode = p->fillmode; q->need_start = p->need_start;
    if (p->n && !gp_path_reserve(q, p->n)) { kfree(q); return GpOutOfMemory; }
    if (p->n) {
        memcpy(q->pts, p->pts, (size_t)p->n * 2 * sizeof(float));
        memcpy(q->types, p->types, (size_t)p->n);
        q->n = p->n;
    }
    *out = q;
    return GpOk;
}
static GpStatus WINAPI GdipDeletePath(void *path) {
    gppath_t *p = path;
    if (!p || p->magic != GPPATH_MAGIC) return GpInvalidParameter;
    gp_path_free(p); p->magic = 0; kfree(p);
    return GpOk;
}
static GpStatus WINAPI GdipResetPath(void *path) {
    gppath_t *p = path;
    if (!p || p->magic != GPPATH_MAGIC) return GpInvalidParameter;
    p->n = 0; p->need_start = true;
    return GpOk;
}
static GpStatus WINAPI GdipGetPointCount(void *path, INT *count) {
    gppath_t *p = path;
    if (!p || p->magic != GPPATH_MAGIC || !count) return GpInvalidParameter;
    *count = p->n;
    return GpOk;
}
static GpStatus WINAPI GdipGetPathTypes(void *path, uint8_t *types, INT count) {
    gppath_t *p = path;
    if (!p || p->magic != GPPATH_MAGIC || !types) return GpInvalidParameter;
    INT n = MIN(count, p->n);
    if (n > 0) memcpy(types, p->types, (size_t)n);
    return GpOk;
}
static GpStatus WINAPI GdipGetPathPoints(void *path, float *points, INT count) {
    gppath_t *p = path;
    if (!p || p->magic != GPPATH_MAGIC || !points) return GpInvalidParameter;
    INT n = MIN(count, p->n);
    if (n > 0) memcpy(points, p->pts, (size_t)n * 2 * sizeof(float));
    return GpOk;
}
static GpStatus WINAPI GdipGetPathPointsI(void *path, int32_t *points, INT count) {
    gppath_t *p = path;
    if (!p || p->magic != GPPATH_MAGIC || !points) return GpInvalidParameter;
    INT n = MIN(count, p->n);
    for (INT i = 0; i < n; i++) { points[2 * i] = (int32_t)(p->pts[2 * i] + (p->pts[2 * i] >= 0 ? 0.5f : -0.5f)); points[2 * i + 1] = (int32_t)(p->pts[2 * i + 1] + (p->pts[2 * i + 1] >= 0 ? 0.5f : -0.5f)); }
    return GpOk;
}
static GpStatus WINAPI GdipGetPathFillMode(void *path, int *fillmode) {
    gppath_t *p = path;
    if (!p || p->magic != GPPATH_MAGIC || !fillmode) return GpInvalidParameter;
    *fillmode = p->fillmode; return GpOk;
}
static GpStatus WINAPI GdipSetPathFillMode(void *path, int fillmode) {
    gppath_t *p = path;
    if (!p || p->magic != GPPATH_MAGIC) return GpInvalidParameter;
    p->fillmode = fillmode; return GpOk;
}
static GpStatus WINAPI GdipStartPathFigure(void *path) {
    gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC) return GpInvalidParameter;
    p->need_start = true; return GpOk;
}
static GpStatus WINAPI GdipClosePathFigure(void *path) {
    gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC) return GpInvalidParameter;
    gp_path_close(p); return GpOk;
}
static GpStatus WINAPI GdipClosePathFigures(void *path) {
    gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC) return GpInvalidParameter;
    gp_path_close(p); return GpOk;
}
static GpStatus WINAPI GdipSetPathMarker(void *path) { gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC) return GpInvalidParameter; return GpNotImplemented; }
static GpStatus WINAPI GdipGetPathData(void *path, void *data) {
    gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC || !data) return GpInvalidParameter;
    uint8_t *base = data; int *hdr = (int *)base; hdr[0] = p->n;
    size_t P8 = sizeof(void *), off = (4 + P8 - 1) & ~(P8 - 1);
    float *pts = *(float **)(base + off); uint8_t *types = *(uint8_t **)(base + off + P8);
    if (pts && p->n) memcpy(pts, p->pts, (size_t)p->n * 2 * sizeof(float));
    if (types && p->n) memcpy(types, p->types, (size_t)p->n);
    return GpOk;
}
static GpStatus WINAPI GdipAddPathLine(void *path, float x1, float y1, float x2, float y2) { gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC) return GpInvalidParameter; gp_add_line2(p, x1, y1, x2, y2); return GpOk; }
static GpStatus WINAPI GdipAddPathLineI(void *path, int x1, int y1, int x2, int y2) { return GdipAddPathLine(path, (float)x1, (float)y1, (float)x2, (float)y2); }
static GpStatus WINAPI GdipAddPathLine2(void *path, const float *points, INT count) { gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC || !points || count < 1) return GpInvalidParameter; gp_add_poly2(p, points, count, false); return GpOk; }
static GpStatus WINAPI GdipAddPathLine2I(void *path, const int32_t *points, INT count) { gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC || !points || count < 1) return GpInvalidParameter; gp_add_poly_i(p, points, count, false); return GpOk; }
static GpStatus WINAPI GdipAddPathBezier(void *path, float x1, float y1, float x2, float y2, float x3, float y3, float x4, float y4) { gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC) return GpInvalidParameter; gp_add_bezier2(p, x1, y1, x2, y2, x3, y3, x4, y4); return GpOk; }
static GpStatus WINAPI GdipAddPathBezierI(void *path, int x1, int y1, int x2, int y2, int x3, int y3, int x4, int y4) { return GdipAddPathBezier(path, (float)x1, (float)y1, (float)x2, (float)y2, (float)x3, (float)y3, (float)x4, (float)y4); }
static GpStatus WINAPI GdipAddPathBeziers(void *path, const float *points, INT count) {
    gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC || !points || count < 4) return GpInvalidParameter;
    if (p->need_start || p->n == 0) gp_path_start_at(p, points[0], points[1]);
    for (INT i = 1; i + 2 < count; i += 3) gp_add_bezier2(p, points[2 * (i - 1)], points[2 * (i - 1) + 1], points[2 * i], points[2 * i + 1], points[2 * (i + 1)], points[2 * (i + 1) + 1], points[2 * (i + 2)], points[2 * (i + 2) + 1]);
    return GpOk;
}
static GpStatus WINAPI GdipAddPathBeziersI(void *path, const int32_t *points, INT count) {
    if (count < 4 || count % 3 != 1) return GpInvalidParameter;
    float *f = kmalloc((size_t)count * 2 * sizeof(float)); if (!f) return GpOutOfMemory;
    for (INT i = 0; i < count * 2; i++) f[i] = (float)points[i];
    GpStatus st = GdipAddPathBeziers(path, f, count); kfree(f); return st;
}
static GpStatus WINAPI GdipAddPathRectangle(void *path, float x, float y, float w, float h) { gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC) return GpInvalidParameter; gp_add_rect2(p, x, y, w, h); return GpOk; }
static GpStatus WINAPI GdipAddPathRectangleI(void *path, int x, int y, int w, int h) { return GdipAddPathRectangle(path, (float)x, (float)y, (float)w, (float)h); }
static GpStatus WINAPI GdipAddPathRectangles(void *path, const float *rects, INT count) { gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC || !rects) return GpInvalidParameter; for (INT i = 0; i < count; i++) gp_add_rect2(p, rects[4 * i], rects[4 * i + 1], rects[4 * i + 2], rects[4 * i + 3]); return GpOk; }
static GpStatus WINAPI GdipAddPathRectanglesI(void *path, const int32_t *rects, INT count) { gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC || !rects) return GpInvalidParameter; for (INT i = 0; i < count; i++) gp_add_rect2(p, (float)rects[4 * i], (float)rects[4 * i + 1], (float)rects[4 * i + 2], (float)rects[4 * i + 3]); return GpOk; }
static GpStatus WINAPI GdipAddPathEllipse(void *path, float x, float y, float w, float h) { gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC) return GpInvalidParameter; gp_add_ellipse2(p, x, y, w, h); return GpOk; }
static GpStatus WINAPI GdipAddPathEllipseI(void *path, int x, int y, int w, int h) { return GdipAddPathEllipse(path, (float)x, (float)y, (float)w, (float)h); }
static GpStatus WINAPI GdipAddPathArc(void *path, float x, float y, float w, float h, float start, float sweep) { gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC) return GpInvalidParameter; gp_add_arc2(p, x, y, w, h, start, sweep, false); return GpOk; }
static GpStatus WINAPI GdipAddPathArcI(void *path, int x, int y, int w, int h, float start, float sweep) { return GdipAddPathArc(path, (float)x, (float)y, (float)w, (float)h, start, sweep); }
static GpStatus WINAPI GdipAddPathPie(void *path, float x, float y, float w, float h, float start, float sweep) { gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC) return GpInvalidParameter; gp_add_arc2(p, x, y, w, h, start, sweep, true); return GpOk; }
static GpStatus WINAPI GdipAddPathPieI(void *path, int x, int y, int w, int h, float start, float sweep) { return GdipAddPathPie(path, (float)x, (float)y, (float)w, (float)h, start, sweep); }
static GpStatus WINAPI GdipAddPathPolygon(void *path, const float *points, INT count) { gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC || !points || count < 1) return GpInvalidParameter; gp_add_poly2(p, points, count, true); return GpOk; }
static GpStatus WINAPI GdipAddPathPolygonI(void *path, const int32_t *points, INT count) { gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC || !points || count < 1) return GpInvalidParameter; gp_add_poly_i(p, points, count, true); return GpOk; }
static GpStatus WINAPI GdipAddPathCurve(void *path, const float *points, INT count) { return GdipAddPathLine2(path, points, count); }
static GpStatus WINAPI GdipAddPathCurveI(void *path, const int32_t *points, INT count) { return GdipAddPathLine2I(path, points, count); }
static GpStatus WINAPI GdipAddPathCurve2(void *path, const float *points, INT count, float tension) { (void)tension; return GdipAddPathLine2(path, points, count); }
static GpStatus WINAPI GdipAddPathCurve2I(void *path, const int32_t *points, INT count, float tension) { (void)tension; return GdipAddPathLine2I(path, points, count); }
static GpStatus WINAPI GdipAddPathCurve3(void *path, const float *points, INT count, INT offset, INT nseg, float tension) { (void)tension; if (offset < 0 || nseg < 0 || offset + nseg >= count) return GpInvalidParameter; return GdipAddPathLine2(path, points + 2 * offset, nseg + 1); }
static GpStatus WINAPI GdipAddPathCurve3I(void *path, const int32_t *points, INT count, INT offset, INT nseg, float tension) { (void)tension; if (offset < 0 || nseg < 0 || offset + nseg >= count) return GpInvalidParameter; return GdipAddPathLine2I(path, points + 2 * offset, nseg + 1); }
static GpStatus WINAPI GdipAddPathClosedCurve(void *path, const float *points, INT count) { gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC || !points || count < 1) return GpInvalidParameter; gp_add_poly2(p, points, count, true); return GpOk; }
static GpStatus WINAPI GdipAddPathClosedCurveI(void *path, const int32_t *points, INT count) { gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC || !points || count < 1) return GpInvalidParameter; gp_add_poly_i(p, points, count, true); return GpOk; }
static GpStatus WINAPI GdipAddPathClosedCurve2(void *path, const float *points, INT count, float tension) { (void)tension; return GdipAddPathClosedCurve(path, points, count); }
static GpStatus WINAPI GdipAddPathClosedCurve2I(void *path, const int32_t *points, INT count, float tension) { (void)tension; return GdipAddPathClosedCurveI(path, points, count); }
static GpStatus WINAPI GdipAddPathString(void *path, const WCHAR *string, INT length, const void *family, INT style, float emSize, const float *layoutRect, const void *format) {
    (void)path; (void)string; (void)length; (void)family; (void)style; (void)emSize; (void)layoutRect; (void)format; return GpNotImplemented;
}
static GpStatus WINAPI GdipAddPathStringI(void *path, const WCHAR *string, INT length, const void *family, INT style, float emSize, const int32_t *layoutRect, const void *format) {
    (void)path; (void)string; (void)length; (void)family; (void)style; (void)emSize; (void)layoutRect; (void)format; return GpNotImplemented;
}
static GpStatus WINAPI GdipTransformPath(void *path, void *matrix) {
    gppath_t *p = path; gpmatrix_t *m = matrix;
    if (!p || p->magic != GPPATH_MAGIC || !m || m->magic != GPMAT_MAGIC) return GpInvalidParameter;
    for (int i = 0; i < p->n; i++) {
        float x = p->pts[2 * i], y = p->pts[2 * i + 1];
        p->pts[2 * i] = m->m[0] * x + m->m[2] * y + m->m[4];
        p->pts[2 * i + 1] = m->m[1] * x + m->m[3] * y + m->m[5];
    }
    return GpOk;
}
static GpStatus WINAPI GdipFlattenPath(void *path, void *matrix, float flatness) { (void)flatness; if (matrix) return GdipTransformPath(path, matrix); return path ? GpOk : GpInvalidParameter; }
static GpStatus WINAPI GdipWidenPath(void *path, void *pen, void *matrix, float flatness) { (void)path; (void)pen; (void)matrix; (void)flatness; return GpNotImplemented; }
static GpStatus WINAPI GdipReversePath(void *path) {
    gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC) return GpInvalidParameter;
    int i = 0;
    while (i < p->n) {
        int j = i + 1; while (j < p->n && (p->types[j] & 0x7f) != 0) j++;
        bool closed = (p->types[j - 1] & 0x80) != 0;
        for (int a = i, b = j - 1; a < b; a++, b--) {
            float tx = p->pts[2 * a], ty = p->pts[2 * a + 1]; p->pts[2 * a] = p->pts[2 * b]; p->pts[2 * a + 1] = p->pts[2 * b + 1];
            p->pts[2 * b] = tx; p->pts[2 * b + 1] = ty;
            uint8_t tt = p->types[a] & 0x80; uint8_t tb = p->types[b] & 0x80;
            uint8_t base = (a == i) ? 0 : 1; p->types[a] = base | (tb & 0x80); (void)tt;
            p->types[b] = (b == i) ? 0 : (1 | (closed ? 0 : 0));
        }
        p->types[i] = 0; p->types[j - 1] = 1 | (closed ? 0x80 : 0);
        i = j;
    }
    return GpOk;
}
static GpStatus WINAPI GdipGetPathLastPoint(void *path, float *lastPoint) {
    gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC || !lastPoint) return GpInvalidParameter;
    if (p->n > 0) { lastPoint[0] = p->pts[2 * (p->n - 1)]; lastPoint[1] = p->pts[2 * (p->n - 1) + 1]; }
    else { lastPoint[0] = lastPoint[1] = 0; }
    return GpOk;
}

/* ---------------- GDI+ brush, pen and path rasterization ---------------- */
static uint32_t gp_brush_color(gpbrush_t *b) {
    if (!b || b->magic != GPBRUSH_MAGIC) return 0xFF000000;
    if (b->type == 0 || b->type == 1) return b->color;
    if (b->type == 4) return b->color;
    return b->color;
}
static void gp_rpath_fill(gpgfx_t *g, const gppath_t *p, raster_path_t *rp) {
    int n = p->n;
    for (int i = 0; i < n; i++) {
        uint8_t t = p->types[i] & 0x7f;
        float dx, dy; gp_map(g, p->pts[2 * i], p->pts[2 * i + 1], &dx, &dy);
        if (t == 0) raster_move_to(rp, gp_fix(dx), gp_fix(dy)); else raster_line_to(rp, gp_fix(dx), gp_fix(dy));
    }
}
static int gp_pen_pattern(gppen_t *pen, float width_px, float *pat) {
    int np = 0;
    if (pen->ndash > 0 && pen->dash) {
        np = MIN(pen->ndash, 32);
        for (int i = 0; i < np; i++) pat[i] = pen->dash[i] * width_px;
    } else {
        switch (pen->dashstyle) {
        case 2: pat[0] = 3 * width_px; pat[1] = 1 * width_px; np = 2; break;   /* dash */
        case 3: pat[0] = 1 * width_px; pat[1] = 1 * width_px; np = 2; break;   /* dot */
        case 4: pat[0] = 3 * width_px; pat[1] = 1 * width_px; pat[2] = 1 * width_px; pat[3] = 1 * width_px; np = 4; break;
        case 5: pat[0] = 3 * width_px; pat[1] = 1 * width_px; pat[2] = 1 * width_px; pat[3] = 1 * width_px; pat[4] = 1 * width_px; pat[5] = 1 * width_px; np = 6; break;
        default: break;
        }
    }
    for (int i = 0; i < np; i++) if (pat[i] < 0.5f) pat[i] = 0.5f;
    return np;
}
static void gp_rpath_stroke(gpgfx_t *g, const gppath_t *p, gppen_t *pen, raster_path_t *rp) {
    float width_px = pen->width * gp_unitscale(g); if (width_px < 1) width_px = 1;
    float pat[32]; int np = gp_pen_pattern(pen, width_px, pat);
    bool dashed = pen->dashstyle > 1 || (pen->ndash > 0);
    int pati = 0; bool on = true; float rem = np ? pat[0] : 1;
    int fig_start = -1; float sx = 0, sy = 0, lx = 0, ly = 0;
    for (int i = 0; i < p->n; i++) {
        uint8_t raw = p->types[i], base = raw & 0x7f;
        float dx, dy; gp_map(g, p->pts[2 * i], p->pts[2 * i + 1], &dx, &dy);
        if (base == 0) { fig_start = i; sx = lx = dx; sy = ly = dy; pati = 0; on = true; rem = np ? pat[0] : 1; }
        else {
            if (!dashed) {
                raster_move_to(rp, gp_fix(lx), gp_fix(ly)); raster_line_to(rp, gp_fix(dx), gp_fix(dy));
            } else if (np > 0) {
                float vx = dx - lx, vy = dy - ly;
                float len = (float)rgn_sqrt((double)vx * vx + (double)vy * vy);
                if (len > 0.001f) {
                    float pos = 0;
                    while (pos < len) {
                        float seg = MIN(rem, len - pos);
                        if (on && seg > 0) {
                            float u0 = pos / len, u1 = (pos + seg) / len;
                            raster_move_to(rp, gp_fix(lx + vx * u0), gp_fix(ly + vy * u0));
                            raster_line_to(rp, gp_fix(lx + vx * u1), gp_fix(ly + vy * u1));
                        }
                        pos += seg; rem -= seg;
                        if (rem <= 0.001f) { pati = (pati + 1) % np; rem = pat[pati]; on = !on; }
                    }
                }
            }
            lx = dx; ly = dy;
            if ((raw & 0x80) && fig_start >= 0) {
                if (!dashed) { raster_move_to(rp, gp_fix(lx), gp_fix(ly)); raster_line_to(rp, gp_fix(sx), gp_fix(sy)); }
                else if (np > 0) {
                    float vx = sx - lx, vy = sy - ly;
                    float len = (float)rgn_sqrt((double)vx * vx + (double)vy * vy);
                    if (len > 0.001f) {
                        float pos = 0;
                        while (pos < len) {
                            float seg = MIN(rem, len - pos);
                            if (on && seg > 0) {
                                float u0 = pos / len, u1 = (pos + seg) / len;
                                raster_move_to(rp, gp_fix(lx + vx * u0), gp_fix(ly + vy * u0));
                                raster_line_to(rp, gp_fix(lx + vx * u1), gp_fix(ly + vy * u1));
                            }
                            pos += seg; rem -= seg;
                            if (rem <= 0.001f) { pati = (pati + 1) % np; rem = pat[pati]; on = !on; }
                        }
                    }
                }
                fig_start = -1;
            }
        }
    }
}
static void gp_hatch_fill(gpgfx_t *g, const gppath_t *path, gpbrush_t *b);
static void gp_fill_raster(gpgfx_t *g, const gppath_t *path, gpbrush_t *b) {
    if (!b || b->magic != GPBRUSH_MAGIC) return;
    canvas_t *c = g->c;
    bool evenodd = path->fillmode == 0;
    if (b->type == 1) { gp_hatch_fill(g, path, b); return; }
    raster_path_t *rp = raster_path_new(); if (!rp) return;
    gp_rpath_fill(g, path, rp);
    bool kid = g->image_target;
    if (b->type == 4) {
        float x1, y1, x2, y2; gp_map(g, b->x1, b->y1, &x1, &y1); gp_map(g, b->x2, b->y2, &x2, &y2);
        if (kid) raster_fill_gradient_argb(c, rp, (int)(x1 + 0.5f), (int)(y1 + 0.5f), (int)(x2 + 0.5f), (int)(y2 + 0.5f), b->color, b->color2, false, evenodd);
        else raster_fill_gradient(c, rp, (int)(x1 + 0.5f), (int)(y1 + 0.5f), (int)(x2 + 0.5f), (int)(y2 + 0.5f), b->color, b->color2, false, evenodd);
    } else {
        if (kid) raster_fill_argb(c, rp, b->color, evenodd); else raster_fill(c, rp, b->color, evenodd);
    }
    raster_path_free(rp);
}
static void gp_stroke_raster(gpgfx_t *g, const gppath_t *path, gppen_t *pen) {
    if (!pen || pen->magic != GPPEN_MAGIC) return;
    float scale = gp_unitscale(g);
    float w = pen->width * scale; if (w < 1) w = 1;
    int iw = (int)(w + 0.5f); if (iw < 1) iw = 1;
    raster_path_t *rp = raster_path_new(); if (!rp) return;
    gp_rpath_stroke(g, path, pen, rp);
    uint32_t col = pen->color;
    if (g->image_target) raster_stroke_argb(g->c, rp, iw, col); else raster_stroke(g->c, rp, iw, col);
    raster_path_free(rp);
}
static void gp_shape_path_init(gppath_t *p, int fillmode) { memset(p, 0, sizeof *p); p->magic = GPPATH_MAGIC; p->fillmode = fillmode; p->need_start = true; }
static GpStatus gp_fill_path_internal(gpgfx_t *g, const gppath_t *path, gpbrush_t *b) {
    if (!g || !path || path->magic != GPPATH_MAGIC || !b || b->magic != GPBRUSH_MAGIC) return GpInvalidParameter;
    gp_save_t sv; gp_begin(g, &sv);
    gp_fill_raster(g, path, b);
    gp_end(&sv);
    return GpOk;
}
static GpStatus gp_stroke_path_internal(gpgfx_t *g, const gppath_t *path, gppen_t *pen) {
    if (!g || !path || path->magic != GPPATH_MAGIC || !pen || pen->magic != GPPEN_MAGIC) return GpInvalidParameter;
    gp_save_t sv; gp_begin(g, &sv);
    gp_stroke_raster(g, path, pen);
    gp_end(&sv);
    return GpOk;
}

/* ---------------- GDI+ brushes ---------------- */
static GpStatus WINAPI GdipCreateSolidFill(uint32_t color, void **out) {
    if (!out) return GpInvalidParameter;
    gpbrush_t *b = kzalloc(sizeof *b); if (!b) return GpOutOfMemory;
    b->magic = GPBRUSH_MAGIC; b->type = 0; b->color = color; b->color2 = color; b->fore = color; b->back = 0xFF000000;
    *out = b; return GpOk;
}
static GpStatus WINAPI GdipSetSolidFillColor(void *brush, uint32_t color) {
    gpbrush_t *b = brush; if (!b || b->magic != GPBRUSH_MAGIC || b->type != 0) return GpInvalidParameter;
    b->color = b->color2 = color; return GpOk;
}
static GpStatus WINAPI GdipGetSolidFillColor(void *brush, uint32_t *color) {
    gpbrush_t *b = brush; if (!b || b->magic != GPBRUSH_MAGIC || !color) return GpInvalidParameter;
    *color = b->color; return GpOk;
}
static GpStatus WINAPI GdipCloneBrush(void *brush, void **out) {
    gpbrush_t *b = brush; if (!b || b->magic != GPBRUSH_MAGIC || !out) return GpInvalidParameter;
    gpbrush_t *n = kzalloc(sizeof *n); if (!n) return GpOutOfMemory;
    *n = *b; n->magic = GPBRUSH_MAGIC; *out = n; return GpOk;
}
static GpStatus WINAPI GdipDeleteBrush(void *brush) {
    gpbrush_t *b = brush; if (!b || b->magic != GPBRUSH_MAGIC) return GpInvalidParameter;
    b->magic = 0; kfree(b); return GpOk;
}
static GpStatus WINAPI GdipGetBrushType(void *brush, int *type) {
    gpbrush_t *b = brush; if (!b || b->magic != GPBRUSH_MAGIC || !type) return GpInvalidParameter;
    *type = b->type; return GpOk;
}
static GpStatus WINAPI GdipCreateLineBrush(const float *p1, const float *p2, uint32_t c1, uint32_t c2, int wrap, void **out) {
    if (!p1 || !p2 || !out) return GpInvalidParameter;
    gpbrush_t *b = kzalloc(sizeof *b); if (!b) return GpOutOfMemory;
    b->magic = GPBRUSH_MAGIC; b->type = 4; b->color = c1; b->color2 = c2; b->x1 = p1[0]; b->y1 = p1[1]; b->x2 = p2[0]; b->y2 = p2[1]; b->wrap = wrap;
    *out = b; return GpOk;
}
static GpStatus WINAPI GdipCreateLineBrushI(const int32_t *p1, const int32_t *p2, uint32_t c1, uint32_t c2, int wrap, void **out) {
    if (!p1 || !p2) return GpInvalidParameter;
    float a[2] = { (float)p1[0], (float)p1[1] }, b[2] = { (float)p2[0], (float)p2[1] };
    return GdipCreateLineBrush(a, b, c1, c2, wrap, out);
}
static GpStatus WINAPI GdipCreateLineBrushFromRect(const float *rect, uint32_t c1, uint32_t c2, int mode, int wrap, void **out) {
    if (!rect || !out) return GpInvalidParameter;
    float x = rect[0], y = rect[1], w = rect[2], h = rect[3];
    float p1[2], p2[2];
    if (mode == 1) { p1[0] = x; p1[1] = y; p2[0] = x; p2[1] = y + h; }
    else if (mode == 2) { p1[0] = x; p1[1] = y; p2[0] = x + w; p2[1] = y + h; }
    else if (mode == 3) { p1[0] = x + w; p1[1] = y; p2[0] = x; p2[1] = y + h; }
    else { p1[0] = x; p1[1] = y; p2[0] = x + w; p2[1] = y; }
    return GdipCreateLineBrush(p1, p2, c1, c2, wrap, out);
}
static GpStatus WINAPI GdipCreateLineBrushFromRectI(const int32_t *rect, uint32_t c1, uint32_t c2, int mode, int wrap, void **out) {
    if (!rect) return GpInvalidParameter;
    float r[4] = { (float)rect[0], (float)rect[1], (float)rect[2], (float)rect[3] };
    return GdipCreateLineBrushFromRect(r, c1, c2, mode, wrap, out);
}
static GpStatus WINAPI GdipCreateLineBrushFromRectWithAngle(const float *rect, uint32_t c1, uint32_t c2, float angle, BOOL scalable, int wrap, void **out) {
    (void)scalable;
    if (!rect || !out) return GpInvalidParameter;
    float cx = rect[0] + rect[2] / 2, cy = rect[1] + rect[3] / 2;
    float r = (rect[2] > rect[3] ? rect[2] : rect[3]) / 2;
    double a = angle * 3.14159265358979323846 / 180.0;
    float dx = (float)gp_cos(a) * r, dy = (float)gp_sin(a) * r;
    float p1[2] = { cx - dx, cy - dy }, p2[2] = { cx + dx, cy + dy };
    return GdipCreateLineBrush(p1, p2, c1, c2, wrap, out);
}
static GpStatus WINAPI GdipCreateLineBrushFromRectWithAngleI(const int32_t *rect, uint32_t c1, uint32_t c2, float angle, BOOL scalable, int wrap, void **out) {
    if (!rect) return GpInvalidParameter;
    float r[4] = { (float)rect[0], (float)rect[1], (float)rect[2], (float)rect[3] };
    return GdipCreateLineBrushFromRectWithAngle(r, c1, c2, angle, scalable, wrap, out);
}
static GpStatus WINAPI GdipSetLineColors(void *brush, uint32_t c1, uint32_t c2) {
    gpbrush_t *b = brush; if (!b || b->magic != GPBRUSH_MAGIC) return GpInvalidParameter;
    b->color = c1; b->color2 = c2; return GpOk;
}
static GpStatus WINAPI GdipGetLineColors(void *brush, uint32_t *colors) {
    gpbrush_t *b = brush; if (!b || b->magic != GPBRUSH_MAGIC || !colors) return GpInvalidParameter;
    colors[0] = b->color; colors[1] = b->color2; return GpOk;
}
static GpStatus WINAPI GdipSetLineWrapMode(void *brush, int wrap) {
    gpbrush_t *b = brush; if (!b || b->magic != GPBRUSH_MAGIC) return GpInvalidParameter;
    b->wrap = wrap; return GpOk;
}
static GpStatus WINAPI GdipGetLineWrapMode(void *brush, int *wrap) {
    gpbrush_t *b = brush; if (!b || b->magic != GPBRUSH_MAGIC || !wrap) return GpInvalidParameter;
    *wrap = b->wrap; return GpOk;
}
static GpStatus WINAPI GdipCreateHatchBrush(int hatch, uint32_t fore, uint32_t back, void **out) {
    if (!out) return GpInvalidParameter;
    gpbrush_t *b = kzalloc(sizeof *b); if (!b) return GpOutOfMemory;
    b->magic = GPBRUSH_MAGIC; b->type = 1; b->fore = fore; b->back = back; b->color = fore; b->color2 = back; b->hatch = hatch;
    *out = b; return GpOk;
}
static GpStatus WINAPI GdipGetHatchStyle(void *brush, int *style) { gpbrush_t *b = brush; if (!b || b->magic != GPBRUSH_MAGIC || !style) return GpInvalidParameter; *style = b->hatch; return GpOk; }
static GpStatus WINAPI GdipGetHatchForegroundColor(void *brush, uint32_t *c) { gpbrush_t *b = brush; if (!b || b->magic != GPBRUSH_MAGIC || !c) return GpInvalidParameter; *c = b->fore; return GpOk; }
static GpStatus WINAPI GdipGetHatchBackgroundColor(void *brush, uint32_t *c) { gpbrush_t *b = brush; if (!b || b->magic != GPBRUSH_MAGIC || !c) return GpInvalidParameter; *c = b->back; return GpOk; }

/* ---------------- GDI+ pens ---------------- */
static void gp_pen_init(gppen_t *p, uint32_t color, float width, int unit) {
    memset(p, 0, sizeof *p); p->magic = GPPEN_MAGIC; p->color = color; p->color2 = color; p->width = width; p->unit = unit;
    p->linecap = 2; p->dashcap = 2; p->linejoin = 2; p->align = 0; p->brush_type = 0; p->dashstyle = 0;
}
static GpStatus WINAPI GdipCreatePen1(uint32_t color, float width, int unit, void **out) {
    if (!out) return GpInvalidParameter;
    gppen_t *p = kzalloc(sizeof *p); if (!p) return GpOutOfMemory;
    gp_pen_init(p, color, width, unit); *out = p; return GpOk;
}
static GpStatus WINAPI GdipCreatePen2(void *brush, float width, int unit, void **out) {
    gpbrush_t *b = brush; if (!b || b->magic != GPBRUSH_MAGIC || !out) return GpInvalidParameter;
    gppen_t *p = kzalloc(sizeof *p); if (!p) return GpOutOfMemory;
    gp_pen_init(p, b->color, width, unit);
    p->brush_type = b->type; p->color = b->color; p->color2 = b->color2; p->x1 = b->x1; p->y1 = b->y1; p->x2 = b->x2; p->y2 = b->y2;
    *out = p; return GpOk;
}
static GpStatus WINAPI GdipClonePen(void *pen, void **out) {
    gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC || !out) return GpInvalidParameter;
    gppen_t *n = kzalloc(sizeof *n); if (!n) return GpOutOfMemory;
    *n = *p; n->magic = GPPEN_MAGIC; n->dash = NULL; n->ndash = 0;
    if (p->ndash > 0 && p->dash) { n->dash = kmalloc((size_t)p->ndash * sizeof(float)); if (n->dash) { memcpy(n->dash, p->dash, (size_t)p->ndash * sizeof(float)); n->ndash = p->ndash; } }
    *out = n; return GpOk;
}
static GpStatus WINAPI GdipDeletePen(void *pen) {
    gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC) return GpInvalidParameter;
    if (p->dash) kfree(p->dash); p->magic = 0; kfree(p); return GpOk;
}
static GpStatus WINAPI GdipSetPenWidth(void *pen, float width) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC) return GpInvalidParameter; p->width = width; return GpOk; }
static GpStatus WINAPI GdipGetPenWidth(void *pen, float *width) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC || !width) return GpInvalidParameter; *width = p->width; return GpOk; }
static GpStatus WINAPI GdipSetPenUnit(void *pen, int unit) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC) return GpInvalidParameter; p->unit = unit; return GpOk; }
static GpStatus WINAPI GdipGetPenUnit(void *pen, int *unit) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC || !unit) return GpInvalidParameter; *unit = p->unit; return GpOk; }
static GpStatus WINAPI GdipSetPenColor(void *pen, uint32_t color) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC) return GpInvalidParameter; p->color = p->color2 = color; p->brush_type = 0; return GpOk; }
static GpStatus WINAPI GdipGetPenColor(void *pen, uint32_t *color) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC || !color) return GpInvalidParameter; *color = p->color; return GpOk; }
static GpStatus WINAPI GdipSetPenBrushFill(void *pen, void *brush) {
    gppen_t *p = pen; gpbrush_t *b = brush;
    if (!p || p->magic != GPPEN_MAGIC || !b || b->magic != GPBRUSH_MAGIC) return GpInvalidParameter;
    p->brush_type = b->type; p->color = b->color; p->color2 = b->color2; p->x1 = b->x1; p->y1 = b->y1; p->x2 = b->x2; p->y2 = b->y2; return GpOk;
}
static GpStatus WINAPI GdipGetPenFillType(void *pen, int *type) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC || !type) return GpInvalidParameter; *type = p->brush_type; return GpOk; }
static GpStatus WINAPI GdipSetPenDashStyle(void *pen, int style) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC) return GpInvalidParameter; p->dashstyle = style; return GpOk; }
static GpStatus WINAPI GdipGetPenDashStyle(void *pen, int *style) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC || !style) return GpInvalidParameter; *style = p->dashstyle; return GpOk; }
static GpStatus WINAPI GdipSetPenDashArray(void *pen, const float *dash, int count) {
    gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC || !dash || count <= 0) return GpInvalidParameter;
    float *nd = kmalloc((size_t)count * sizeof(float)); if (!nd) return GpOutOfMemory;
    memcpy(nd, dash, (size_t)count * sizeof(float)); if (p->dash) kfree(p->dash); p->dash = nd; p->ndash = count; p->dashstyle = 1; return GpOk;
}
static GpStatus WINAPI GdipGetPenDashArray(void *pen, float *dash, int count) {
    gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC || !dash) return GpInvalidParameter;
    int n = MIN(count, p->ndash); if (n > 0 && p->dash) memcpy(dash, p->dash, (size_t)n * sizeof(float));
    return GpOk;
}
static GpStatus WINAPI GdipGetPenDashCount(void *pen, int *count) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC || !count) return GpInvalidParameter; *count = p->ndash; return GpOk; }
static GpStatus WINAPI GdipSetPenDashCap197819(void *pen, int cap) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC) return GpInvalidParameter; p->dashcap = cap; return GpOk; }
static GpStatus WINAPI GdipGetPenDashCap197819(void *pen, int *cap) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC || !cap) return GpInvalidParameter; *cap = p->dashcap; return GpOk; }
static GpStatus WINAPI GdipSetPenLineCap197819(void *pen, int sc, int ec, int dc) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC) return GpInvalidParameter; p->linecap = sc; p->dashcap = dc; (void)ec; return GpOk; }
static GpStatus WINAPI GdipSetPenStartCap(void *pen, int cap) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC) return GpInvalidParameter; p->linecap = cap; return GpOk; }
static GpStatus WINAPI GdipGetPenStartCap(void *pen, int *cap) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC || !cap) return GpInvalidParameter; *cap = p->linecap; return GpOk; }
static GpStatus WINAPI GdipSetPenEndCap(void *pen, int cap) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC) return GpInvalidParameter; (void)cap; return GpOk; }
static GpStatus WINAPI GdipGetPenEndCap(void *pen, int *cap) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC || !cap) return GpInvalidParameter; *cap = p->linecap; return GpOk; }
static GpStatus WINAPI GdipSetPenLineJoin(void *pen, int join) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC) return GpInvalidParameter; p->linejoin = join; return GpOk; }
static GpStatus WINAPI GdipGetPenLineJoin(void *pen, int *join) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC || !join) return GpInvalidParameter; *join = p->linejoin; return GpOk; }
static GpStatus WINAPI GdipSetPenMiterLimit(void *pen, float limit) { (void)limit; gppen_t *p = pen; return p && p->magic == GPPEN_MAGIC ? GpOk : GpInvalidParameter; }
static GpStatus WINAPI GdipGetPenMiterLimit(void *pen, float *limit) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC || !limit) return GpInvalidParameter; *limit = 10; return GpOk; }
static GpStatus WINAPI GdipSetPenMode(void *pen, int mode) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC) return GpInvalidParameter; p->align = mode; return GpOk; }
static GpStatus WINAPI GdipGetPenMode(void *pen, int *mode) { gppen_t *p = pen; if (!p || p->magic != GPPEN_MAGIC || !mode) return GpInvalidParameter; *mode = p->align; return GpOk; }

/* ---------------- drawing one picture on another ---------------- */
static GpStatus WINAPI GdipGetImageGraphicsContext(void *img, void **out) {
    gpimage_t *i = IMG(img);
    if (!i || !out) return GpInvalidParameter;
    gpgfx_t *g = kzalloc(sizeof *g);
    if (!g) return GpOutOfMemory;
    gp_gfx_init(g, i->c, NULL, true);
    *out = g;
    return GpOk;
}
static GpStatus WINAPI GdipCreateFromHDC(uintptr_t hdc, void **out) {
    dc_t *d = DC(hdc);
    if (!d || !d->surf || !out) return GpInvalidParameter;
    gpgfx_t *g = kzalloc(sizeof *g);
    if (!g) return GpOutOfMemory;
    gp_gfx_init(g, d->surf, d, false);
    *out = g;
    return GpOk;
}

static GpStatus WINAPI GdipCreateBitmapFromGraphics(INT w, INT h, void *gfx, void **out) {
    (void)gfx;
    if (!out || w <= 0 || h <= 0) return GpInvalidParameter;
    canvas_t *c = canvas_new(w, h);
    if (!c) return GpOutOfMemory;
    for (int i = 0; i < w * h; i++) c->px[i] = 0;
    gpimage_t *im = img_new(c);
    if (!im) return GpOutOfMemory;
    *out = im;
    return GpOk;
}
static GpStatus WINAPI GdipGraphicsClear(void *gfx, uint32_t color) {
    gpgfx_t *g = GFX(gfx);
    if (!g) return GpInvalidParameter;
    gp_save_t sv; gp_begin(g, &sv);
    if (g->image_target) {
        for (int y = 0; y < sv.c->h; y++) for (int x = 0; x < sv.c->w; x++)
            if (canvas_in_clip(sv.c, x, y)) sv.c->px[y * sv.c->stride + x] = color;
    } else fill_rect(sv.c, 0, 0, sv.c->w, sv.c->h, color);
    gp_end(&sv);
    return GpOk;
}
static GpStatus WINAPI GdipImageGetFrameCount(void *img, const void *dim, UINT *count) {
    (void)dim; if (!IMG(img) || !count) return GpInvalidParameter; *count = 1; return GpOk;
}
static GpStatus WINAPI GdipImageGetFrameDimensionsCount(void *img, UINT *count) {
    if (!IMG(img) || !count) return GpInvalidParameter; *count = 1; return GpOk;
}
static GpStatus WINAPI GdipImageGetFrameDimensionsList(void *img, void *dims, UINT count) {
    if (!IMG(img) || !dims || count < 1) return GpInvalidParameter;
    memset(dims, 0, 16); return GpOk;
}
static GpStatus WINAPI GdipImageSelectActiveFrame(void *img, const void *dim, UINT idx) {
    (void)dim; (void)idx; return IMG(img) ? GpOk : GpInvalidParameter;
}
static GpStatus WINAPI GdipGetPropertyItemSize(void *img, uint32_t propid, UINT *size) {
    (void)propid; if (!IMG(img) || !size) return GpInvalidParameter; *size = 0; return 19;   /* PropertyNotFound */
}
static GpStatus WINAPI GdipGetPropertyItem(void *img, uint32_t propid, UINT size, void *buf) {
    (void)propid; (void)size; (void)buf; return IMG(img) ? 19 : GpInvalidParameter;
}
static GpStatus WINAPI GdipDeleteGraphics(void *gfx) {
    gpgfx_t *g = GFX(gfx); if (!g) return GpInvalidParameter;
    while (g->states) { gpstate_t *n = g->states->next; rgn_free_data(&g->states->clip); kfree(g->states); g->states = n; }
    rgn_free_data(&g->clip); g->magic = 0; kfree(g); return GpOk;
}
static GpStatus WINAPI GdipSetInterpolationMode(void *gfx, INT mode) { gpgfx_t *g = GFX(gfx); if (!g) return GpInvalidParameter; g->interp = mode; return GpOk; }
static GpStatus WINAPI GdipGetInterpolationMode(void *gfx, INT *mode) { gpgfx_t *g = GFX(gfx); if (!g || !mode) return GpInvalidParameter; *mode = g->interp; return GpOk; }
static GpStatus WINAPI GdipSetCompositingQuality(void *gfx, INT q) { gpgfx_t *g = GFX(gfx); if (!g) return GpInvalidParameter; g->compq = q; return GpOk; }
static GpStatus WINAPI GdipGetCompositingQuality(void *gfx, INT *q) { gpgfx_t *g = GFX(gfx); if (!g || !q) return GpInvalidParameter; *q = g->compq; return GpOk; }
static GpStatus WINAPI GdipSetSmoothingMode(void *gfx, INT m) { gpgfx_t *g = GFX(gfx); if (!g) return GpInvalidParameter; g->smooth = m; return GpOk; }
static GpStatus WINAPI GdipGetSmoothingMode(void *gfx, INT *m) { gpgfx_t *g = GFX(gfx); if (!g || !m) return GpInvalidParameter; *m = g->smooth; return GpOk; }
static GpStatus WINAPI GdipSetPixelOffsetMode(void *gfx, INT m) { gpgfx_t *g = GFX(gfx); if (!g) return GpInvalidParameter; g->pixoff = m; return GpOk; }
static GpStatus WINAPI GdipGetPixelOffsetMode(void *gfx, INT *m) { gpgfx_t *g = GFX(gfx); if (!g || !m) return GpInvalidParameter; *m = g->pixoff; return GpOk; }
/* ---------------- encoders and saving: BMP and PNG ---------------- */
typedef struct { uint32_t d1; uint16_t d2, d3; uint8_t d4[8]; } guid_t;
typedef struct {
    guid_t clsid, format;
    const uint16_t *codec, *dll, *desc, *ext, *mime;
    DWORD flags, version, sigcount, sigsize;
    const uint8_t *sigpattern, *sigmask;
} codecinfo_t;
static const guid_t clsid_bmp = { 0x557CF400, 0x1A04, 0x11D3, { 0x9A, 0x73, 0x00, 0x00, 0xF8, 0x1E, 0xF3, 0x2E } };
static const guid_t clsid_png = { 0x557CF406, 0x1A04, 0x11D3, { 0x9A, 0x73, 0x00, 0x00, 0xF8, 0x1E, 0xF3, 0x2E } };
static const guid_t fmt_bmp = { 0xB96B3CAB, 0x0728, 0x11D3, { 0x9D, 0x7B, 0x00, 0x00, 0xF8, 0x1E, 0xF3, 0x2E } };
static const guid_t fmt_png = { 0xB96B3CAF, 0x0728, 0x11D3, { 0x9D, 0x7B, 0x00, 0x00, 0xF8, 0x1E, 0xF3, 0x2E } };
static const char *const enc_text[2][4] = {
    { "Built-in BMP Codec", "BMP", "*.BMP;*.DIB;*.RLE", "image/bmp" },
    { "Built-in PNG Codec", "PNG", "*.PNG", "image/png" },
};
/* the size the encoder list takes: the records, then their strings (UTF-16) */
static UINT enc_bytes(void) {
    UINT n = 2 * sizeof(codecinfo_t);
    for (int e = 0; e < 2; e++) for (int k = 0; k < 4; k++) n += (strlen(enc_text[e][k]) + 1) * 2;
    return n;
}
static GpStatus WINAPI GdipGetImageEncodersSize(UINT *num, UINT *size) {
    if (!num || !size) return GpInvalidParameter;
    *num = 2; *size = enc_bytes();
    return GpOk;
}
static GpStatus WINAPI GdipGetImageEncoders(UINT num, UINT size, codecinfo_t *out) {
    if (!out || num < 2 || size < enc_bytes()) return GpInvalidParameter;
    uint16_t *str = (uint16_t *)(out + 2);
    for (int e = 0; e < 2; e++) {
        codecinfo_t *c = &out[e];
        memset(c, 0, sizeof *c);
        c->clsid = e ? clsid_png : clsid_bmp; c->format = e ? fmt_png : fmt_bmp;
        const uint16_t **slots[4] = { &c->codec, &c->desc, &c->ext, &c->mime };
        for (int k = 0; k < 4; k++) {
            *slots[k] = str;
            for (const char *t = enc_text[e][k]; *t; t++) *str++ = (uint8_t)*t;
            *str++ = 0;
        }
        c->flags = 0x10007; c->version = 1;                            /* encoder, decoder, bitmap, built in */
    }
    return GpOk;
}
static GpStatus WINAPI GdipGetImageDecodersSize(UINT *num, UINT *size) { return GdipGetImageEncodersSize(num, size); }
static GpStatus WINAPI GdipGetImageDecoders(UINT num, UINT size, codecinfo_t *out) { return GdipGetImageEncoders(num, size, out); }

static uint32_t png_crc(const uint8_t *d, size_t n, uint32_t c) {
    static uint32_t t[256];
    if (!t[1]) for (uint32_t i = 0; i < 256; i++) { uint32_t v = i; for (int k = 0; k < 8; k++) v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1; t[i] = v; }
    c = ~c;
    for (size_t i = 0; i < n; i++) c = t[(c ^ d[i]) & 255] ^ (c >> 8);
    return ~c;
}
static void put32be(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
/* a PNG (RGBA, stored zlib blocks) or a BMP (32-bit) of the picture, in a new buffer */
uint8_t *image_encode(canvas_t *c, bool png, uint32_t *len);   /* also Paint's PNG writer */
uint8_t *image_encode(canvas_t *c, bool png, uint32_t *len) {
    int w = c->w, h = c->h;
    if (!png) {
        uint32_t n = 54 + (uint32_t)w * h * 4;
        uint8_t *b = kzalloc(n);
        if (!b) return NULL;
        b[0] = 'B'; b[1] = 'M'; memcpy(b + 2, &n, 4); b[10] = 54;
        int32_t bw = w, bh = -h; uint16_t planes = 1, bpp = 32; uint32_t hs = 40;
        memcpy(b + 14, &hs, 4); memcpy(b + 18, &bw, 4); memcpy(b + 22, &bh, 4); memcpy(b + 26, &planes, 2); memcpy(b + 28, &bpp, 2);
        for (int y = 0; y < h; y++) memcpy(b + 54 + (size_t)y * w * 4, c->px + y * c->stride, w * 4);
        *len = n;
        return b;
    }
    uint32_t raw = (uint32_t)h * (1 + w * 4);
    uint32_t blocks = (raw + 65534) / 65535;
    uint32_t zlen = 2 + raw + blocks * 5 + 4;
    uint32_t n = 8 + 25 + 12 + zlen + 12;
    uint8_t *b = kmalloc(n), *p = b;
    uint8_t *rows = kmalloc(raw);
    if (!b || !rows) { kfree(b); kfree(rows); return NULL; }
    for (int y = 0; y < h; y++) {
        uint8_t *r = rows + (size_t)y * (1 + w * 4);
        r[0] = 0;
        for (int x = 0; x < w; x++) { uint32_t v = c->px[y * c->stride + x]; r[1 + x * 4] = v >> 16; r[2 + x * 4] = v >> 8; r[3 + x * 4] = v; r[4 + x * 4] = v >> 24; }
    }
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
    memcpy(p, sig, 8); p += 8;
    put32be(p, 13); memcpy(p + 4, "IHDR", 4); put32be(p + 8, w); put32be(p + 12, h); p[16] = 8; p[17] = 6; p[18] = p[19] = p[20] = 0;
    put32be(p + 21, png_crc(p + 4, 17, 0)); p += 25;
    put32be(p, zlen); memcpy(p + 4, "IDAT", 4);
    uint8_t *z = p + 8, *q = z;
    *q++ = 0x78; *q++ = 0x01;
    uint32_t a = 1, bsum = 0;
    for (uint32_t off = 0; off < raw; ) {
        uint32_t k = MIN(65535u, raw - off);
        *q++ = off + k >= raw ? 1 : 0; *q++ = k; *q++ = k >> 8; *q++ = ~k; *q++ = (~k) >> 8;
        memcpy(q, rows + off, k); q += k;
        for (uint32_t i = 0; i < k; i++) { a = (a + rows[off + i]) % 65521; bsum = (bsum + a) % 65521; }
        off += k;
    }
    put32be(q, bsum << 16 | a); q += 4;
    put32be(q, png_crc(p + 4, 4 + zlen, 0)); q += 4;
    p = q;
    put32be(p, 0); memcpy(p + 4, "IEND", 4); put32be(p + 8, png_crc(p + 4, 4, 0)); p += 12;
    kfree(rows);
    *len = (uint32_t)(p - b);
    return b;
}
extern void *w32_builtin(const char *dll, const char *name);
typedef HANDLE (WINAPI *createfilew_t)(const WCHAR *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
typedef BOOL (WINAPI *writefile_t)(HANDLE, const void *, DWORD, DWORD *, void *);
typedef BOOL (WINAPI *closehandle_t)(HANDLE);
static GpStatus WINAPI GdipSaveImageToFile(void *img, const WCHAR *name, const guid_t *clsid, const void *params) {
    (void)params;
    gpimage_t *i = IMG(img);
    if (!i || !name || !clsid) return GpInvalidParameter;
    bool png = !memcmp(clsid, &clsid_png, sizeof(guid_t)), bmp = !memcmp(clsid, &clsid_bmp, sizeof(guid_t));
    if (!png && !bmp) return GpUnknownImageFormat;
    uint32_t len = 0;
    uint8_t *data = image_encode(i->c, png, &len);
    if (!data) return GpOutOfMemory;
    createfilew_t cf = (createfilew_t)w32_builtin("kernel32.dll", "CreateFileW");
    writefile_t wf = (writefile_t)w32_builtin("kernel32.dll", "WriteFile");
    closehandle_t ch = (closehandle_t)w32_builtin("kernel32.dll", "CloseHandle");
    GpStatus st = GpWin32Error;
    if (cf && wf && ch) {
        HANDLE f = cf(name, 0x40000000, 0, NULL, 2, 0x80, 0);         /* GENERIC_WRITE, CREATE_ALWAYS */
        if (f && f != (HANDLE)(intptr_t)-1) {
            DWORD put = 0;
            if (wf(f, data, len, &put, NULL) && put == len) st = GpOk;
            ch(f);
        }
    }
    kfree(data);
    return st;
}
static GpStatus WINAPI GdipSaveImageToStream(void *img, void *stream, const guid_t *clsid, const void *params) {
    (void)params;
    gpimage_t *i = IMG(img);
    if (!i || !stream || !clsid) return GpInvalidParameter;
    bool png = !memcmp(clsid, &clsid_png, sizeof(guid_t));
    if (!png && memcmp(clsid, &clsid_bmp, sizeof(guid_t))) return GpUnknownImageFormat;
    uint32_t len = 0;
    uint8_t *data = image_encode(i->c, png, &len);
    if (!data) return GpOutOfMemory;
    typedef HRESULT_T (WINAPI *write_t)(void *, const void *, ULONG, ULONG *);
    ULONG put = 0;
    HRESULT_T r = ((write_t)(*(void ***)stream)[4])(stream, data, len, &put);
    kfree(data);
    return r >= 0 && put == len ? GpOk : GpWin32Error;
}

static GpStatus WINAPI GdipLoadImageFromFile(const WCHAR *name, void **out) {
    if (!name || !out) return GpInvalidParameter;
    *out = NULL;
    createfilew_t cf = (createfilew_t)w32_builtin("kernel32.dll", "CreateFileW");
    closehandle_t ch = (closehandle_t)w32_builtin("kernel32.dll", "CloseHandle");
    typedef DWORD (WINAPI *getsize_t)(HANDLE, DWORD *);
    typedef BOOL (WINAPI *read_t)(HANDLE, void *, DWORD, DWORD *, void *);
    getsize_t gs = (getsize_t)w32_builtin("kernel32.dll", "GetFileSize");
    read_t rf = (read_t)w32_builtin("kernel32.dll", "ReadFile");
    if (!cf || !ch || !gs || !rf) return GpNotImplemented;
    HANDLE f = cf(name, 0x80000000, 1, NULL, 3, 0x80, 0);   /* GENERIC_READ, OPEN_EXISTING */
    if (!f || f == (HANDLE)(intptr_t)-1) return 10;         /* FileNotFound */
    DWORD n = gs(f, NULL);
    if (n == 0xFFFFFFFFu || n > 32u * 1024 * 1024) { ch(f); return GpUnknownImageFormat; }
    uint8_t *buf = kmalloc(n ? n : 1);
    DWORD got = 0;
    BOOL ok = buf ? rf(f, buf, n, &got, NULL) : 0;
    ch(f);
    if (!ok || !buf || got != n) { kfree(buf); return GpWin32Error; }
    char e[96];
    canvas_t *c = image_decode(buf, n, e, sizeof e);
    kfree(buf);
    if (!c) { klog("gdiplus: cannot decode %u-byte file: %s", n, e); return GpUnknownImageFormat; }
    gpimage_t *im = img_new(c);
    if (!im) return GpOutOfMemory;
    *out = im;
    return GpOk;
}

/* ---------------- GDI+ regions ---------------- */
static float gp_floorf(float v) { int i = (int)v; return (float)(v < (float)i ? i - 1 : i); }
static float gp_ceilf(float v) { int i = (int)v; return (float)(v > (float)i ? i + 1 : i); }
static int gp_iround(float v) { return (int)(v >= 0 ? v + 0.5f : v - 0.5f); }
static void gp_rect_to_rgn(rgn_t *g, float x, float y, float w, float h) {
    if (w < 0) { x += w; w = -w; } if (h < 0) { y += h; h = -h; }
    rgn_set_rect(g, gp_iround(x), gp_iround(y), gp_iround(x + w), gp_iround(y + h));
}
static void gp_path_region_mapped(const float *mx, const uint8_t *types, int n, int fillmode, rgn_t *out) {
    rgn_free_data(out);
    if (n < 2) return;
    float *xs = kmalloc((size_t)n * sizeof(float));
    int *dirs = kmalloc((size_t)n * sizeof(int));
    if (!xs || !dirs) { kfree(xs); kfree(dirs); return; }
    float miny = mx[1], maxy = mx[1];
    for (int i = 1; i < n; i++) { float yy = mx[2 * i + 1]; if (yy < miny) miny = yy; if (yy > maxy) maxy = yy; }
    int y0 = (int)gp_floorf(miny), y1 = (int)gp_ceilf(maxy);
    if (y1 - y0 > 8192) y1 = y0 + 8192;
    for (int y = y0; y < y1; y++) {
        float yc = y + 0.5f; int nx = 0;
        int idx = 0;
        while (idx < n) {
            int s = idx, e = idx + 1;
            while (e < n && (types[e] & 0x7f) != 0) e++;
            for (int i = s; i < e; i++) {
                int j = (i + 1 < e) ? i + 1 : s;
                if (i == j) continue;
                float x1 = mx[2 * i], yy1 = mx[2 * i + 1], x2 = mx[2 * j], yy2 = mx[2 * j + 1];
                if ((yy1 <= yc && yy2 > yc) || (yy2 <= yc && yy1 > yc)) {
                    if (nx < n) { xs[nx] = x1 + (yc - yy1) * (x2 - x1) / (yy2 - yy1); dirs[nx] = yy2 > yy1 ? 1 : -1; nx++; }
                }
            }
            idx = e;
        }
        for (int i = 1; i < nx; i++) { float xv = xs[i]; int dv = dirs[i]; int j = i - 1; while (j >= 0 && xs[j] > xv) { xs[j + 1] = xs[j]; dirs[j + 1] = dirs[j]; j--; } xs[j + 1] = xv; dirs[j + 1] = dv; }
        if (fillmode == 1) {
            int wind = 0; float start = 0;
            for (int k = 0; k < nx; k++) {
                int old = wind; wind += dirs[k];
                if (old == 0 && wind != 0) start = xs[k];
                else if (old != 0 && wind == 0) {
                    int xl = rgn_ceil(start - 0.5), xr = rgn_ceil(xs[k] - 0.5);
                    if (xr > xl) rgn_push(out, xl, y, xr - xl, 1, true);
                }
            }
        } else {
            for (int k = 0; k + 1 < nx; k += 2) {
                int xl = rgn_ceil(xs[k] - 0.5), xr = rgn_ceil(xs[k + 1] - 0.5);
                if (xr > xl) rgn_push(out, xl, y, xr - xl, 1, true);
            }
        }
    }
    kfree(xs); kfree(dirs);
    out->complex = true; rgn_recalc(out);
}
static void gp_path_region_g(gpgfx_t *g, const gppath_t *p, rgn_t *out) {
    rgn_free_data(out);
    if (!g || !p || p->magic != GPPATH_MAGIC || p->n < 2) return;
    float *mx = kmalloc((size_t)p->n * 2 * sizeof(float));
    if (!mx) return;
    for (int i = 0; i < p->n; i++) gp_map(g, p->pts[2 * i], p->pts[2 * i + 1], &mx[2 * i], &mx[2 * i + 1]);
    gp_path_region_mapped(mx, p->types, p->n, p->fillmode, out);
    kfree(mx);
}
static void gp_path_region_world(const gppath_t *p, rgn_t *out) {
    rgn_free_data(out);
    if (!p || p->magic != GPPATH_MAGIC || p->n < 2) return;
    float *mx = kmalloc((size_t)p->n * 2 * sizeof(float));
    if (!mx) return;
    memcpy(mx, p->pts, (size_t)p->n * 2 * sizeof(float));
    gp_path_region_mapped(mx, p->types, p->n, p->fillmode, out);
    kfree(mx);
}
static void gp_rect_region_g(gpgfx_t *g, float x, float y, float w, float h, rgn_t *out) {
    rgn_free_data(out);
    if (w < 0) { x += w; w = -w; } if (h < 0) { y += h; h = -h; }
    if (w <= 0 || h <= 0) return;
    if (g->xf[1] == 0 && g->xf[2] == 0) {
        float x1, y1, x2, y2; gp_map(g, x, y, &x1, &y1); gp_map(g, x + w, y + h, &x2, &y2);
        if (x2 < x1) { float q = x1; x1 = x2; x2 = q; } if (y2 < y1) { float q = y1; y1 = y2; y2 = q; }
        rgn_set_rect(out, gp_iround(x1), gp_iround(y1), gp_iround(x2), gp_iround(y2));
        return;
    }
    float ptsf[8]; gp_map(g, x, y, &ptsf[0], &ptsf[1]); gp_map(g, x + w, y, &ptsf[2], &ptsf[3]);
    gp_map(g, x + w, y + h, &ptsf[4], &ptsf[5]); gp_map(g, x, y + h, &ptsf[6], &ptsf[7]);
    LONG pts[8];
    for (int i = 0; i < 4; i++) { pts[2 * i] = gp_iround(ptsf[2 * i]); pts[2 * i + 1] = gp_iround(ptsf[2 * i + 1]); }
    rgn_build_polygon(out, pts, 4, 1);
}
static void gp_region_transform_world(gpgfx_t *g, const rgn_t *src, rgn_t *out) {
    rgn_free_data(out);
    for (int i = 0; i < src->n; i++) {
        rect_t q = src->rects[i];
        rgn_t one; memset(&one, 0, sizeof one);
        gp_rect_region_g(g, (float)q.x, (float)q.y, (float)q.w, (float)q.h, &one);
        if (!out->n) *out = one; else { rgn_combine(out, out, &one, 2); rgn_free_data(&one); }
    }
}
static void gp_region_combine_rgn(gpreg_t *r, const rgn_t *b, int mode) {
    if (mode < 0 || mode > 5) return;
    if (mode == 0) { rgn_free_data(&r->r); rgn_copy(&r->r, b); r->infinite = false; return; }
    if (mode == 1) { if (r->infinite) { r->infinite = false; rgn_copy(&r->r, b); } else rgn_combine(&r->r, &r->r, b, 1); return; }
    if (mode == 2) { if (r->infinite) return; rgn_combine(&r->r, &r->r, b, 2); return; }
    if (mode == 3) { if (r->infinite) { rgn_t t; memset(&t, 0, sizeof t); rgn_copy(&t, b); rgn_free_data(&r->r); r->infinite = false; rgn_combine(&r->r, &t, &t, 5); rgn_free_data(&t); return; } rgn_combine(&r->r, &r->r, b, 3); return; }
    if (mode == 4) { if (r->infinite) return; rgn_combine(&r->r, &r->r, b, 4); return; }
    /* complement: b - current */
    if (r->infinite) { r->infinite = false; rgn_free_data(&r->r); return; }
    rgn_combine(&r->r, b, &r->r, 4);
}
static void gp_hatch_fill(gpgfx_t *g, const gppath_t *path, gpbrush_t *b) {
    rgn_t pr; memset(&pr, 0, sizeof pr); gp_path_region_g(g, path, &pr);
    if (!pr.n) { rgn_free_data(&pr); return; }
    canvas_t *c = g->c;
    rect_t old_clip = c->clip; const rect_t *old_rgn = c->clip_rgn; int old_n = c->clip_rgn_n;
    rgn_t comb; memset(&comb, 0, sizeof comb);
    if (old_clip.w > 0 && old_clip.h > 0) rgn_set_rect(&comb, old_clip.x, old_clip.y, old_clip.x + old_clip.w, old_clip.y + old_clip.h);
    if (old_rgn && old_n > 0) { rgn_t tmp; gp_rgn_ref(&tmp, old_rgn, old_n); rgn_combine(&comb, &comb, &tmp, 1); }
    rgn_combine(&comb, &comb, &pr, 1);
    c->clip_rgn = comb.n ? comb.rects : NULL; c->clip_rgn_n = comb.n;
    c->clip = comb.n ? R(comb.l, comb.t, comb.r - comb.l, comb.b - comb.t) : R(0, 0, 0, 0);
    raster_path_t *rp = raster_path_new();
    if (rp) {
        gp_rpath_fill(g, path, rp);
        if (g->image_target) raster_fill_argb(c, rp, b->back, path->fillmode == 0);
        else raster_fill(c, rp, b->back, path->fillmode == 0);
        raster_path_free(rp);
    }
    int l = pr.l, t = pr.t, r = pr.r, bot = pr.b, step = 6, style = b->hatch;
    bool h = false, v = false, d1 = false, d2 = false;
    switch (style) {
    case 0: h = true; break; case 1: v = true; break; case 2: d1 = true; break; case 3: d2 = true; break;
    case 4: h = v = true; break; case 5: d1 = d2 = true; break; default: d1 = true; break;
    }
    if (h) for (int y = t; y < bot; y += step) hline(c, l, y, r - l, b->fore);
    if (v) for (int x = l; x < r; x += step) vline(c, x, t, bot - t, b->fore);
    if (d1) for (int k = -(r - l); k < bot - t; k += step) draw_line(c, l, t + k, r, t + k + (r - l), b->fore);
    if (d2) for (int k = -(r - l); k < bot - t; k += step) draw_line(c, r, t + k, l, t + k + (r - l), b->fore);
    c->clip = old_clip; c->clip_rgn = old_rgn; c->clip_rgn_n = old_n;
    rgn_free_data(&comb); rgn_free_data(&pr);
}
static GpStatus WINAPI GdipCreateRegion(void **region) {
    if (!region) return GpInvalidParameter;
    gpreg_t *r = kzalloc(sizeof *r); if (!r) return GpOutOfMemory;
    r->magic = GPREG_MAGIC; *region = r; return GpOk;
}
static GpStatus WINAPI GdipCreateRegionRect(const float *rect, void **region) {
    if (!rect || !region) return GpInvalidParameter;
    GpStatus st = GdipCreateRegion(region); if (st != GpOk) return st;
    gpreg_t *r = *region; gp_rect_to_rgn(&r->r, rect[0], rect[1], rect[2], rect[3]); return GpOk;
}
static GpStatus WINAPI GdipCreateRegionRectI(const int32_t *rect, void **region) {
    if (!rect || !region) return GpInvalidParameter;
    GpStatus st = GdipCreateRegion(region); if (st != GpOk) return st;
    gpreg_t *r = *region; rgn_set_rect(&r->r, rect[0], rect[1], rect[2], rect[3]); return GpOk;
}
static GpStatus WINAPI GdipCreateRegionPath(void *path, void **region) {
    gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC || !region) return GpInvalidParameter;
    GpStatus st = GdipCreateRegion(region); if (st != GpOk) return st;
    gpreg_t *r = *region; gp_path_region_world(p, &r->r); return GpOk;
}
static GpStatus WINAPI GdipCreateRegionHrgn(HGDIOBJ hRgn, void **region) {
    rgn_t *src = RGN(hRgn); if (!src || !region) return GpInvalidParameter;
    GpStatus st = GdipCreateRegion(region); if (st != GpOk) return st;
    gpreg_t *r = *region; rgn_copy(&r->r, src); return GpOk;
}
static GpStatus WINAPI GdipCloneRegion(void *region, void **out) {
    gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC || !out) return GpInvalidParameter;
    GpStatus st = GdipCreateRegion(out); if (st != GpOk) return st;
    gpreg_t *n = *out; rgn_copy(&n->r, &r->r); n->infinite = r->infinite; return GpOk;
}
static GpStatus WINAPI GdipDeleteRegion(void *region) {
    gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC) return GpInvalidParameter;
    rgn_free_data(&r->r); r->magic = 0; kfree(r); return GpOk;
}
static GpStatus WINAPI GdipCombineRegionRect(void *region, const float *rect, int mode) {
    gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC || !rect) return GpInvalidParameter;
    rgn_t t; memset(&t, 0, sizeof t); gp_rect_to_rgn(&t, rect[0], rect[1], rect[2], rect[3]);
    gp_region_combine_rgn(r, &t, mode); rgn_free_data(&t); return GpOk;
}
static GpStatus WINAPI GdipCombineRegionRectI(void *region, const int32_t *rect, int mode) {
    gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC || !rect) return GpInvalidParameter;
    rgn_t t; memset(&t, 0, sizeof t); rgn_set_rect(&t, rect[0], rect[1], rect[2], rect[3]);
    gp_region_combine_rgn(r, &t, mode); rgn_free_data(&t); return GpOk;
}
static GpStatus WINAPI GdipCombineRegionPath(void *region, void *path, int mode) {
    gpreg_t *r = region; gppath_t *p = path; if (!r || r->magic != GPREG_MAGIC || !p || p->magic != GPPATH_MAGIC) return GpInvalidParameter;
    rgn_t t; memset(&t, 0, sizeof t); gp_path_region_world(p, &t);
    gp_region_combine_rgn(r, &t, mode); rgn_free_data(&t); return GpOk;
}
static GpStatus WINAPI GdipCombineRegionRegion(void *region, void *region2, int mode) {
    gpreg_t *r = region, *r2 = region2; if (!r || r->magic != GPREG_MAGIC || !r2 || r2->magic != GPREG_MAGIC) return GpInvalidParameter;
    if (r2->infinite) gp_region_combine_rgn(r, &r2->r, mode == 1 ? 0 : 2); else gp_region_combine_rgn(r, &r2->r, mode);
    return GpOk;
}
static GpStatus WINAPI GdipGetRegionBounds(void *region, void *gfx, float *rect) {
    (void)gfx; gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC || !rect) return GpInvalidParameter;
    if (r->infinite) { rect[0] = -4194304; rect[1] = -4194304; rect[2] = 8388608; rect[3] = 8388608; return GpOk; }
    rect[0] = (float)r->r.l; rect[1] = (float)r->r.t; rect[2] = (float)(r->r.r - r->r.l); rect[3] = (float)(r->r.b - r->r.t);
    return GpOk;
}
static GpStatus WINAPI GdipGetRegionBoundsI(void *region, void *gfx, int32_t *rect) {
    (void)gfx; gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC || !rect) return GpInvalidParameter;
    if (r->infinite) { rect[0] = rect[1] = -4194304; rect[2] = rect[3] = 8388608; return GpOk; }
    rect[0] = r->r.l; rect[1] = r->r.t; rect[2] = r->r.r - r->r.l; rect[3] = r->r.b - r->r.t;
    return GpOk;
}
static GpStatus WINAPI GdipIsEmptyRegion(void *region, void *gfx, BOOL *result) {
    (void)gfx; gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC || !result) return GpInvalidParameter;
    *result = !r->infinite && r->r.n == 0; return GpOk;
}
static GpStatus WINAPI GdipIsInfiniteRegion(void *region, void *gfx, BOOL *result) {
    (void)gfx; gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC || !result) return GpInvalidParameter;
    *result = r->infinite; return GpOk;
}
static GpStatus WINAPI GdipSetEmpty(void *region) { gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC) return GpInvalidParameter; rgn_free_data(&r->r); r->infinite = false; return GpOk; }
static GpStatus WINAPI GdipSetInfinite(void *region) { gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC) return GpInvalidParameter; rgn_free_data(&r->r); r->infinite = true; return GpOk; }
static bool gp_region_has_point(gpreg_t *r, float x, float y) {
    if (!r) return false; if (r->infinite) return true;
    return rgn_point_in(&r->r, (int)gp_floorf(x), (int)gp_floorf(y));
}
static GpStatus WINAPI GdipIsVisibleRegionPoint(void *region, float x, float y, void *gfx, BOOL *result) {
    (void)gfx; gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC || !result) return GpInvalidParameter;
    *result = gp_region_has_point(r, x, y); return GpOk;
}
static GpStatus WINAPI GdipIsVisibleRegionPointI(void *region, int x, int y, void *gfx, BOOL *result) { return GdipIsVisibleRegionPoint(region, (float)x, (float)y, gfx, result); }
static GpStatus WINAPI GdipIsVisibleRegionRect(void *region, float x, float y, float w, float h, void *gfx, BOOL *result) {
    (void)gfx; gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC || !result) return GpInvalidParameter;
    if (r->infinite) { *result = true; return GpOk; }
    *result = rgn_rect_hits(&r->r, (int)gp_floorf(x), (int)gp_floorf(y), (int)gp_ceilf(x + w), (int)gp_ceilf(y + h)); return GpOk;
}
static GpStatus WINAPI GdipIsVisibleRegionRectI(void *region, int x, int y, int w, int h, void *gfx, BOOL *result) { return GdipIsVisibleRegionRect(region, (float)x, (float)y, (float)w, (float)h, gfx, result); }
static GpStatus WINAPI GdipTranslateRegion(void *region, float dx, float dy) {
    gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC) return GpInvalidParameter;
    rgn_offset(&r->r, gp_iround(dx), gp_iround(dy)); return GpOk;
}
static GpStatus WINAPI GdipTranslateRegionI(void *region, int dx, int dy) { gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC) return GpInvalidParameter; rgn_offset(&r->r, dx, dy); return GpOk; }
static GpStatus WINAPI GdipGetRegionScansCount(void *region, UINT *count, void *matrix) {
    (void)matrix; gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC || !count) return GpInvalidParameter;
    *count = r->infinite ? 1 : (UINT)r->r.n; return GpOk;
}
static GpStatus WINAPI GdipGetRegionScans(void *region, float *rects, int *count, void *matrix) {
    (void)matrix; gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC || !rects || !count) return GpInvalidParameter;
    int n = r->infinite ? 1 : r->r.n;
    if (r->infinite) { rects[0] = -4194304; rects[1] = -4194304; rects[2] = 8388608; rects[3] = 8388608; }
    else for (int i = 0; i < n; i++) { rect_t q = r->r.rects[i]; rects[4 * i] = (float)q.x; rects[4 * i + 1] = (float)q.y; rects[4 * i + 2] = (float)q.w; rects[4 * i + 3] = (float)q.h; }
    *count = n; return GpOk;
}
static GpStatus WINAPI GdipGetRegionScansI(void *region, int32_t *rects, int *count, void *matrix) {
    (void)matrix; gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC || !rects || !count) return GpInvalidParameter;
    int n = r->infinite ? 1 : r->r.n;
    if (r->infinite) { rects[0] = rects[1] = -4194304; rects[2] = rects[3] = 8388608; }
    else for (int i = 0; i < n; i++) { rect_t q = r->r.rects[i]; rects[4 * i] = q.x; rects[4 * i + 1] = q.y; rects[4 * i + 2] = q.w; rects[4 * i + 3] = q.h; }
    *count = n; return GpOk;
}
static GpStatus WINAPI GdipGetRegionHRgn(void *region, void *gfx, HGDIOBJ *hrgn) {
    (void)gfx; gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC || !hrgn) return GpInvalidParameter;
    gdiobj_t *o = new_rgn_obj(); if (!o) return GpOutOfMemory;
    rgn_copy(o->rgn, &r->r); *hrgn = (HGDIOBJ)o; return GpOk;
}
static GpStatus WINAPI GdipGetRegionDataSize(void *region, UINT *size) {
    gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC || !size) return GpInvalidParameter;
    *size = 8 + (r->infinite ? 4 : (UINT)r->r.n * 16); return GpOk;
}
static GpStatus WINAPI GdipGetRegionData(void *region, uint8_t *buffer, UINT size, UINT *filled) {
    gpreg_t *r = region; if (!r || r->magic != GPREG_MAGIC || !buffer) return GpInvalidParameter;
    UINT need = 8 + (r->infinite ? 4 : (UINT)r->r.n * 16);
    if (size < need) { if (filled) *filled = need; return GpInvalidParameter; }
    uint32_t *h = (uint32_t *)buffer; h[0] = 0x47505247; h[1] = r->infinite ? 0xFFFFFFFFu : (uint32_t)r->r.n;
    if (r->infinite) { h[2] = 1; } else for (int i = 0; i < r->r.n; i++) {
        rect_t q = r->r.rects[i]; int32_t *d = (int32_t *)(buffer + 8 + i * 16);
        d[0] = q.x; d[1] = q.y; d[2] = q.w; d[3] = q.h;
    }
    if (filled) *filled = need; return GpOk;
}
static GpStatus WINAPI GdipCreateRegionRgnData(const uint8_t *data, int size, void **region) {
    if (!data || size < 8 || !region) return GpInvalidParameter;
    GpStatus st = GdipCreateRegion(region); if (st != GpOk) return st;
    gpreg_t *r = *region; const uint32_t *h = (const uint32_t *)data;
    if (h[1] == 0xFFFFFFFFu) { r->infinite = true; return GpOk; }
    int n = (int)h[1]; if (n < 0 || size < 8 + n * 16) { GdipDeleteRegion(r); return GpInvalidParameter; }
    for (int i = 0; i < n; i++) { const int32_t *d = (const int32_t *)(data + 8 + i * 16); rgn_add_rect(&r->r, d[0], d[1], d[0] + d[2], d[1] + d[3]); }
    rgn_recalc(&r->r); return GpOk;
}

/* ---------------- GDI+ matrices and graphics transforms ---------------- */
static GpStatus WINAPI GdipCreateMatrix(void **matrix) {
    if (!matrix) return GpInvalidParameter;
    gpmatrix_t *m = kzalloc(sizeof *m); if (!m) return GpOutOfMemory;
    m->magic = GPMAT_MAGIC; gp_mat_identity(m->m); *matrix = m; return GpOk;
}
static GpStatus WINAPI GdipCreateMatrix2(float m11, float m12, float m21, float m22, float dx, float dy, void **matrix) {
    GpStatus st = GdipCreateMatrix(matrix); if (st != GpOk) return st;
    gpmatrix_t *m = *matrix; m->m[0] = m11; m->m[1] = m12; m->m[2] = m21; m->m[3] = m22; m->m[4] = dx; m->m[5] = dy; return GpOk;
}
static GpStatus WINAPI GdipCreateMatrix3(const float *rect, const float *pts, void **matrix) {
    if (!rect || !pts) return GpInvalidParameter;
    double w = rect[2], h = rect[3];
    if (w == 0 || h == 0) return GpInvalidParameter;
    float m11 = (pts[2] - pts[0]) / (float)w, m12 = (pts[3] - pts[1]) / (float)w;
    float m21 = (pts[4] - pts[0]) / (float)h, m22 = (pts[5] - pts[1]) / (float)h;
    float dx = pts[0] - m11 * rect[0] - m21 * rect[1], dy = pts[1] - m12 * rect[0] - m22 * rect[1];
    return GdipCreateMatrix2(m11, m12, m21, m22, dx, dy, matrix);
}
static GpStatus WINAPI GdipCreateMatrix3I(const int32_t *rect, const int32_t *pts, void **matrix) {
    float r[4] = { (float)rect[0], (float)rect[1], (float)rect[2], (float)rect[3] };
    float p[6] = { (float)pts[0], (float)pts[1], (float)pts[2], (float)pts[3], (float)pts[4], (float)pts[5] };
    return GdipCreateMatrix3(r, p, matrix);
}
static GpStatus WINAPI GdipCloneMatrix(void *matrix, void **out) {
    gpmatrix_t *m = matrix; if (!m || m->magic != GPMAT_MAGIC || !out) return GpInvalidParameter;
    gpmatrix_t *n = kzalloc(sizeof *n); if (!n) return GpOutOfMemory;
    n->magic = GPMAT_MAGIC; memcpy(n->m, m->m, sizeof n->m); *out = n; return GpOk;
}
static GpStatus WINAPI GdipDeleteMatrix(void *matrix) { gpmatrix_t *m = matrix; if (!m || m->magic != GPMAT_MAGIC) return GpInvalidParameter; m->magic = 0; kfree(m); return GpOk; }
static GpStatus WINAPI GdipSetMatrixElements(void *matrix, float m11, float m12, float m21, float m22, float dx, float dy) {
    gpmatrix_t *m = matrix; if (!m || m->magic != GPMAT_MAGIC) return GpInvalidParameter;
    m->m[0] = m11; m->m[1] = m12; m->m[2] = m21; m->m[3] = m22; m->m[4] = dx; m->m[5] = dy; return GpOk;
}
static GpStatus WINAPI GdipGetMatrixElements(const void *matrix, float *out) {
    const gpmatrix_t *m = matrix; if (!m || m->magic != GPMAT_MAGIC || !out) return GpInvalidParameter;
    memcpy(out, m->m, sizeof m->m); return GpOk;
}
static GpStatus WINAPI GdipMultiplyMatrix(void *matrix, void *matrix2, int order) {
    gpmatrix_t *m = matrix, *m2 = matrix2; if (!m || m->magic != GPMAT_MAGIC || !m2 || m2->magic != GPMAT_MAGIC) return GpInvalidParameter;
    gp_apply_op(m->m, m2->m, order); return GpOk;
}
static GpStatus WINAPI GdipTranslateMatrix(void *matrix, float x, float y, int order) { gpmatrix_t *m = matrix; if (!m || m->magic != GPMAT_MAGIC) return GpInvalidParameter; gp_translate(m->m, x, y, order); return GpOk; }
static GpStatus WINAPI GdipScaleMatrix(void *matrix, float x, float y, int order) { gpmatrix_t *m = matrix; if (!m || m->magic != GPMAT_MAGIC) return GpInvalidParameter; gp_scale(m->m, x, y, order); return GpOk; }
static GpStatus WINAPI GdipRotateMatrix(void *matrix, float angle, int order) { gpmatrix_t *m = matrix; if (!m || m->magic != GPMAT_MAGIC) return GpInvalidParameter; gp_rotate(m->m, angle, order); return GpOk; }
static GpStatus WINAPI GdipInvertMatrix(void *matrix) {
    gpmatrix_t *m = matrix; if (!m || m->magic != GPMAT_MAGIC) return GpInvalidParameter;
    float inv[6]; if (!gp_mat_invert(m->m, inv)) return GpInvalidParameter; memcpy(m->m, inv, sizeof inv); return GpOk;
}
static void gp_mat_pt(const float *m, float *x, float *y, bool vec) {
    float ox = *x * m[0] + *y * m[2] + (vec ? 0 : m[4]);
    float oy = *x * m[1] + *y * m[3] + (vec ? 0 : m[5]);
    *x = ox; *y = oy;
}
static GpStatus WINAPI GdipTransformMatrixPoints(void *matrix, float *pts, int count) {
    gpmatrix_t *m = matrix; if (!m || m->magic != GPMAT_MAGIC || !pts) return GpInvalidParameter;
    for (int i = 0; i < count; i++) gp_mat_pt(m->m, &pts[2 * i], &pts[2 * i + 1], false); return GpOk;
}
static GpStatus WINAPI GdipTransformMatrixPointsI(void *matrix, int32_t *pts, int count) {
    gpmatrix_t *m = matrix; if (!m || m->magic != GPMAT_MAGIC || !pts) return GpInvalidParameter;
    for (int i = 0; i < count; i++) { float x = (float)pts[2 * i], y = (float)pts[2 * i + 1]; gp_mat_pt(m->m, &x, &y, false); pts[2 * i] = gp_iround(x); pts[2 * i + 1] = gp_iround(y); }
    return GpOk;
}
static GpStatus WINAPI GdipVectorTransformMatrixPoints(void *matrix, float *pts, int count) { gpmatrix_t *m = matrix; if (!m || m->magic != GPMAT_MAGIC || !pts) return GpInvalidParameter; for (int i = 0; i < count; i++) gp_mat_pt(m->m, &pts[2 * i], &pts[2 * i + 1], true); return GpOk; }
static GpStatus WINAPI GdipVectorTransformMatrixPointsI(void *matrix, int32_t *pts, int count) { gpmatrix_t *m = matrix; if (!m || m->magic != GPMAT_MAGIC || !pts) return GpInvalidParameter; for (int i = 0; i < count; i++) { float x = (float)pts[2 * i], y = (float)pts[2 * i + 1]; gp_mat_pt(m->m, &x, &y, true); pts[2 * i] = gp_iround(x); pts[2 * i + 1] = gp_iround(y); } return GpOk; }
static GpStatus WINAPI GdipIsMatrixIdentity(const void *matrix, BOOL *result) {
    const gpmatrix_t *m = matrix; if (!m || m->magic != GPMAT_MAGIC || !result) return GpInvalidParameter;
    *result = m->m[0] == 1 && m->m[1] == 0 && m->m[2] == 0 && m->m[3] == 1 && m->m[4] == 0 && m->m[5] == 0; return GpOk;
}
static GpStatus WINAPI GdipIsMatrixInvertible(const void *matrix, BOOL *result) {
    const gpmatrix_t *m = matrix; if (!m || m->magic != GPMAT_MAGIC || !result) return GpInvalidParameter;
    float det = m->m[0] * m->m[3] - m->m[1] * m->m[2]; *result = det > 1e-9f || det < -1e-9f; return GpOk;
}
static GpStatus WINAPI GdipTranslateWorldTransform(void *gfx, float dx, float dy, int order) { gpgfx_t *g = GFX(gfx); if (!g) return GpInvalidParameter; gp_translate(g->xf, dx, dy, order); return GpOk; }
static GpStatus WINAPI GdipScaleWorldTransform(void *gfx, float sx, float sy, int order) { gpgfx_t *g = GFX(gfx); if (!g) return GpInvalidParameter; gp_scale(g->xf, sx, sy, order); return GpOk; }
static GpStatus WINAPI GdipRotateWorldTransform(void *gfx, float angle, int order) { gpgfx_t *g = GFX(gfx); if (!g) return GpInvalidParameter; gp_rotate(g->xf, angle, order); return GpOk; }
static GpStatus WINAPI GdipResetWorldTransform(void *gfx) { gpgfx_t *g = GFX(gfx); if (!g) return GpInvalidParameter; gp_mat_identity(g->xf); return GpOk; }
static GpStatus WINAPI GdipGetWorldTransform(void *gfx, void *matrix) {
    gpgfx_t *g = GFX(gfx); gpmatrix_t *m = matrix; if (!g || !m || m->magic != GPMAT_MAGIC) return GpInvalidParameter;
    memcpy(m->m, g->xf, sizeof g->xf); return GpOk;
}
static GpStatus WINAPI GdipSetWorldTransform(void *gfx, void *matrix) {
    gpgfx_t *g = GFX(gfx); gpmatrix_t *m = matrix; if (!g || !m || m->magic != GPMAT_MAGIC) return GpInvalidParameter;
    memcpy(g->xf, m->m, sizeof g->xf); return GpOk;
}
static GpStatus WINAPI GdipMultiplyWorldTransform(void *gfx, const void *matrix, int order) {
    gpgfx_t *g = GFX(gfx); const gpmatrix_t *m = matrix; if (!g || !m || m->magic != GPMAT_MAGIC) return GpInvalidParameter;
    gp_apply_op(g->xf, m->m, order); return GpOk;
}
static GpStatus WINAPI GdipGetPageUnit(void *gfx, int *unit) { gpgfx_t *g = GFX(gfx); if (!g || !unit) return GpInvalidParameter; *unit = g->unit; return GpOk; }
static GpStatus WINAPI GdipSetPageUnit(void *gfx, int unit) { gpgfx_t *g = GFX(gfx); if (!g) return GpInvalidParameter; g->unit = unit; return GpOk; }
static GpStatus WINAPI GdipGetPageScale(void *gfx, float *scale) { gpgfx_t *g = GFX(gfx); if (!g || !scale) return GpInvalidParameter; *scale = g->page_scale; return GpOk; }
static GpStatus WINAPI GdipSetPageScale(void *gfx, float scale) { gpgfx_t *g = GFX(gfx); if (!g) return GpInvalidParameter; g->page_scale = scale; return GpOk; }
static GpStatus WINAPI GdipGetDpiX(void *gfx, float *dpi) { if (!GFX(gfx) || !dpi) return GpInvalidParameter; *dpi = 96.0f; return GpOk; }
static GpStatus WINAPI GdipGetDpiY(void *gfx, float *dpi) { if (!GFX(gfx) || !dpi) return GpInvalidParameter; *dpi = 96.0f; return GpOk; }
static GpStatus WINAPI GdipSetTextRenderingHint(void *gfx, int mode) { gpgfx_t *g = GFX(gfx); if (!g) return GpInvalidParameter; g->text_hint = mode; return GpOk; }
static GpStatus WINAPI GdipGetTextRenderingHint(void *gfx, int *mode) { gpgfx_t *g = GFX(gfx); if (!g || !mode) return GpInvalidParameter; *mode = g->text_hint; return GpOk; }
static GpStatus WINAPI GdipSetTextContrast(void *gfx, UINT contrast) { gpgfx_t *g = GFX(gfx); if (!g) return GpInvalidParameter; g->text_contrast = contrast; return GpOk; }
static GpStatus WINAPI GdipGetTextContrast(void *gfx, UINT *contrast) { gpgfx_t *g = GFX(gfx); if (!g || !contrast) return GpInvalidParameter; *contrast = g->text_contrast; return GpOk; }
static GpStatus WINAPI GdipFlush(void *gfx, int intention) { (void)intention; return GFX(gfx) ? GpOk : GpInvalidParameter; }

/* ---------------- GDI+ clipping ---------------- */
static void gp_clip_base(gpgfx_t *g, rgn_t *out) {
    memset(out, 0, sizeof *out);
    rect_t b = rect_intersect(R(0, 0, g->c->w, g->c->h), g->c->clip);
    if (g->dc) b = rect_intersect(b, g->dc->clip);
    if (b.w > 0 && b.h > 0) rgn_set_rect(out, b.x, b.y, b.x + b.w, b.y + b.h);
    if (g->dc && g->dc->clip_rgn.n) rgn_combine(out, out, &g->dc->clip_rgn, 1);
}
static void gp_clip_apply(gpgfx_t *g, const rgn_t *r, int mode) {
    rgn_t cur; memset(&cur, 0, sizeof cur);
    if (g->clip_set) rgn_copy(&cur, &g->clip); else gp_clip_base(g, &cur);
    rgn_t out; memset(&out, 0, sizeof out);
    switch (mode) {
    case 0: rgn_copy(&out, r); break;
    case 1: rgn_combine(&out, &cur, r, 1); break;
    case 2: rgn_combine(&out, &cur, r, 2); break;
    case 3: rgn_combine(&out, &cur, r, 3); break;
    case 4: rgn_combine(&out, &cur, r, 4); break;
    case 5: rgn_combine(&out, r, &cur, 4); break;
    default: rgn_copy(&out, &cur); break;
    }
    rgn_free_data(&g->clip); g->clip = out; g->clip_set = true;
    rgn_free_data(&cur);
}
static GpStatus WINAPI GdipSetClipRect(void *gfx, float x, float y, float w, float h, int mode) {
    gpgfx_t *g = GFX(gfx); if (!g) return GpInvalidParameter;
    rgn_t r; memset(&r, 0, sizeof r); gp_rect_region_g(g, x, y, w, h, &r);
    gp_clip_apply(g, &r, mode); rgn_free_data(&r); return GpOk;
}
static GpStatus WINAPI GdipSetClipRectI(void *gfx, int x, int y, int w, int h, int mode) { return GdipSetClipRect(gfx, (float)x, (float)y, (float)w, (float)h, mode); }
static GpStatus WINAPI GdipSetClipPath(void *gfx, void *path, int mode) {
    gpgfx_t *g = GFX(gfx); gppath_t *p = path; if (!g || !p || p->magic != GPPATH_MAGIC) return GpInvalidParameter;
    rgn_t r; memset(&r, 0, sizeof r); gp_path_region_g(g, p, &r); gp_clip_apply(g, &r, mode); rgn_free_data(&r); return GpOk;
}
static GpStatus WINAPI GdipSetClipRegion(void *gfx, void *region, int mode) {
    gpgfx_t *g = GFX(gfx); gpreg_t *rg = region; if (!g || !rg || rg->magic != GPREG_MAGIC) return GpInvalidParameter;
    if (rg->infinite) { if (mode == 0) { rgn_free_data(&g->clip); g->clip_set = false; } else if (mode == 1) { /* intersect infinite: unchanged */ } else if (mode == 2) { rgn_free_data(&g->clip); g->clip_set = false; } return GpOk; }
    rgn_t r; memset(&r, 0, sizeof r); gp_region_transform_world(g, &rg->r, &r);
    gp_clip_apply(g, &r, mode); rgn_free_data(&r); return GpOk;
}
static GpStatus WINAPI GdipResetClip(void *gfx) { gpgfx_t *g = GFX(gfx); if (!g) return GpInvalidParameter; rgn_free_data(&g->clip); g->clip_set = false; return GpOk; }
static GpStatus WINAPI GdipGetClip(void *gfx, void *region) {
    gpgfx_t *g = GFX(gfx); gpreg_t *r = region; if (!g || !r || r->magic != GPREG_MAGIC) return GpInvalidParameter;
    rgn_free_data(&r->r);
    if (!g->clip_set) { r->infinite = true; return GpOk; }
    r->infinite = false; rgn_copy(&r->r, &g->clip); return GpOk;
}
static bool gp_gfx_clip_bounds(gpgfx_t *g, rect_t *out) {
    if (!g->clip_set) { *out = R(0, 0, g->c->w, g->c->h); return out->w > 0 && out->h > 0; }
    if (!g->clip.n) return false;
    *out = R(g->clip.l, g->clip.t, g->clip.r - g->clip.l, g->clip.b - g->clip.t); return true;
}
static GpStatus WINAPI GdipGetClipBounds(void *gfx, float *rect) {
    gpgfx_t *g = GFX(gfx); if (!g || !rect) return GpInvalidParameter;
    rect_t b; gp_gfx_clip_bounds(g, &b); rect[0] = (float)b.x; rect[1] = (float)b.y; rect[2] = (float)b.w; rect[3] = (float)b.h; return GpOk;
}
static GpStatus WINAPI GdipGetClipBoundsI(void *gfx, int32_t *rect) {
    gpgfx_t *g = GFX(gfx); if (!g || !rect) return GpInvalidParameter;
    rect_t b; gp_gfx_clip_bounds(g, &b); rect[0] = b.x; rect[1] = b.y; rect[2] = b.w; rect[3] = b.h; return GpOk;
}
static bool gp_gfx_point_visible(gpgfx_t *g, float x, float y) {
    float dx, dy; gp_map(g, x, y, &dx, &dy); int ix = (int)gp_floorf(dx), iy = (int)gp_floorf(dy);
    if (ix < 0 || iy < 0 || ix >= g->c->w || iy >= g->c->h) return false;
    if (g->dc) { if (!pt_in(g->dc->clip, ix, iy)) return false; if (g->dc->clip_rgn.n && !rgn_point_in(&g->dc->clip_rgn, ix, iy)) return false; }
    if (g->clip_set && !rgn_point_in(&g->clip, ix, iy)) return false;
    return true;
}
static GpStatus WINAPI GdipIsClipEmpty(void *gfx, BOOL *result) {
    gpgfx_t *g = GFX(gfx); if (!g || !result) return GpInvalidParameter;
    if (!g->clip_set) *result = false; else *result = g->clip.n == 0; return GpOk;
}
static GpStatus WINAPI GdipIsVisiblePoint(void *gfx, float x, float y, BOOL *result) { gpgfx_t *g = GFX(gfx); if (!g || !result) return GpInvalidParameter; *result = gp_gfx_point_visible(g, x, y); return GpOk; }
static GpStatus WINAPI GdipIsVisiblePointI(void *gfx, int x, int y, BOOL *result) { return GdipIsVisiblePoint(gfx, (float)x + 0.5f, (float)y + 0.5f, result); }
static GpStatus WINAPI GdipIsVisibleRect(void *gfx, float x, float y, float w, float h, BOOL *result) {
    gpgfx_t *g = GFX(gfx); if (!g || !result) return GpInvalidParameter;
    if (w < 0) { x += w; w = -w; } if (h < 0) { y += h; h = -h; }
    float x1, y1, x2, y2; gp_map(g, x, y, &x1, &y1); gp_map(g, x + w, y + h, &x2, &y2);
    if (x2 < x1) { float q = x1; x1 = x2; x2 = q; } if (y2 < y1) { float q = y1; y1 = y2; y2 = q; }
    rgn_t t; memset(&t, 0, sizeof t); gp_rect_region_g(g, x, y, w, h, &t);
    bool hit = false;
    if (t.n) {
        if (g->clip_set) { rgn_t c; memset(&c, 0, sizeof c); rgn_combine(&c, &t, &g->clip, 1); hit = c.n > 0; rgn_free_data(&c); }
        else hit = true;
    }
    rgn_free_data(&t); *result = hit; return GpOk;
}
static GpStatus WINAPI GdipIsVisibleRectI(void *gfx, int x, int y, int w, int h, BOOL *result) { return GdipIsVisibleRect(gfx, (float)x, (float)y, (float)w, (float)h, result); }

/* ---------------- GDI+ save/restore ---------------- */
static gpstate_t *gp_saved_states[64];
static GpStatus WINAPI GdipSaveGraphics(void *gfx, UINT *state) {
    gpgfx_t *g = GFX(gfx); if (!g || !state) return GpInvalidParameter;
    int slot = -1; for (int i = 0; i < 64; i++) if (!gp_saved_states[i]) { slot = i; break; }
    if (slot < 0) return GpOutOfMemory;
    gpstate_t *st = kzalloc(sizeof *st); if (!st) return GpOutOfMemory;
    st->magic = GPSTATE_MAGIC; st->interp = g->interp; st->smooth = g->smooth; st->compq = g->compq; st->pixoff = g->pixoff;
    st->unit = g->unit; st->pagemode = g->pagemode; st->text_hint = g->text_hint; st->text_aa = g->text_aa; st->page_scale = g->page_scale;
    memcpy(st->xf, g->xf, sizeof st->xf); st->clip_set = g->clip_set; rgn_copy(&st->clip, &g->clip); st->text_contrast = g->text_contrast;
    gp_saved_states[slot] = st; *state = (UINT)(slot + 1); return GpOk;
}
static GpStatus WINAPI GdipRestoreGraphics(void *gfx, UINT state) {
    gpgfx_t *g = GFX(gfx); if (!g || state == 0 || state > 64) return GpInvalidParameter;
    gpstate_t *st = gp_saved_states[state - 1]; if (!st || st->magic != GPSTATE_MAGIC) return GpInvalidParameter;
    g->interp = st->interp; g->smooth = st->smooth; g->compq = st->compq; g->pixoff = st->pixoff; g->unit = st->unit; g->pagemode = st->pagemode;
    g->text_hint = st->text_hint; g->text_aa = st->text_aa; g->page_scale = st->page_scale; memcpy(g->xf, st->xf, sizeof g->xf);
    g->clip_set = st->clip_set; rgn_free_data(&g->clip); rgn_copy(&g->clip, &st->clip); g->text_contrast = st->text_contrast;
    rgn_free_data(&st->clip); st->magic = 0; kfree(st); gp_saved_states[state - 1] = NULL; return GpOk;
}

/* ---------------- GDI+ fonts, text and string formats ---------------- */
static int gp_family_lookup(const char *n) {
    if (!n || !*n) return -1;
    int f = font_family_index(n);
    if (f >= 0) return f;
    if (!strcasecmp(n, "Arial") || !strcasecmp(n, "Tahoma") || !strcasecmp(n, "Segoe UI") || !strcasecmp(n, "MS Sans Serif") || !strcasecmp(n, "Microsoft Sans Serif") || !strcasecmp(n, "Verdana") || !strcasecmp(n, "Calibri")) return 0;
    if (!strcasecmp(n, "Times New Roman") || !strcasecmp(n, "Georgia") || !strcasecmp(n, "Cambria")) return 1;
    if (!strcasecmp(n, "Courier New") || !strcasecmp(n, "Consolas") || !strcasecmp(n, "Lucida Console")) return 2;
    return 0;
}
static GpStatus WINAPI GdipCreateFontFamilyFromName(const WCHAR *name, void *fc, void **out) {
    (void)fc; if (!name || !out) return GpInvalidParameter;
    gpfamily_t *f = kzalloc(sizeof *f); if (!f) return GpOutOfMemory;
    f->magic = GPFAM_MAGIC; w2u(name, f->name, sizeof f->name); f->index = gp_family_lookup(f->name);
    if (f->index < 0) f->index = 0;
    *out = f; return GpOk;
}
static GpStatus WINAPI GdipDeleteFontFamily(void *ff) { gpfamily_t *f = ff; if (!f || f->magic != GPFAM_MAGIC) return GpInvalidParameter; f->magic = 0; kfree(f); return GpOk; }
static GpStatus WINAPI GdipCloneFontFamily(void *ff, void **out) {
    gpfamily_t *f = ff; if (!f || f->magic != GPFAM_MAGIC || !out) return GpInvalidParameter;
    gpfamily_t *n = kzalloc(sizeof *n); if (!n) return GpOutOfMemory; *n = *f; n->magic = GPFAM_MAGIC; *out = n; return GpOk;
}
static GpStatus WINAPI GdipGetFamilyName(const void *ff, WCHAR *name, uint16_t lang) {
    (void)lang; const gpfamily_t *f = ff; if (!f || f->magic != GPFAM_MAGIC || !name) return GpInvalidParameter;
    u2w(f->name, name, 64); return GpOk;
}
static GpStatus WINAPI GdipIsStyleAvailable(const void *ff, int style, BOOL *avail) {
    (void)style; const gpfamily_t *f = ff; if (!f || f->magic != GPFAM_MAGIC || !avail) return GpInvalidParameter;
    *avail = true; return GpOk;
}
static GpStatus WINAPI GdipGetEmHeight(const void *ff, int style, uint16_t *h) { (void)style; if (!ff || !h) return GpInvalidParameter; *h = 2048; return GpOk; }
static GpStatus WINAPI GdipGetCellAscent(const void *ff, int style, uint16_t *h) { (void)style; if (!ff || !h) return GpInvalidParameter; *h = 1900; return GpOk; }
static GpStatus WINAPI GdipGetCellDescent(const void *ff, int style, uint16_t *h) { (void)style; if (!ff || !h) return GpInvalidParameter; *h = 148; return GpOk; }
static GpStatus WINAPI GdipGetLineSpacing(const void *ff, int style, uint16_t *h) { (void)style; if (!ff || !h) return GpInvalidParameter; *h = 2048; return GpOk; }
static int gp_font_px(gpfont_t *f, float dpi) {
    float sz = f->size, px = sz;
    if (f->unit == 3) px = sz * dpi / 72.0f;
    else if (f->unit == 4) px = sz * dpi;
    else if (f->unit == 5) px = sz * dpi / 25.4f;
    else if (f->unit == 0) px = sz * dpi / 72.0f;
    int ipx = gp_iround(px); if (ipx < 6) ipx = 6; if (ipx > 400) ipx = 400;
    return ipx;
}
static GpStatus WINAPI GdipCreateFont(const void *ff, float emSize, int style, int unit, void **out) {
    const gpfamily_t *f = ff; if (!f || f->magic != GPFAM_MAGIC || !out) return GpInvalidParameter;
    gpfont_t *font = kzalloc(sizeof *font); if (!font) return GpOutOfMemory;
    font->magic = GPFONT_MAGIC; font->family = (gpfamily_t *)f; font->size = emSize; font->style = style; font->unit = unit; font->gdipfont = -1;
    *out = font; return GpOk;
}
static GpStatus WINAPI GdipDeleteFont(void *ff) { gpfont_t *f = ff; if (!f || f->magic != GPFONT_MAGIC) return GpInvalidParameter; f->magic = 0; kfree(f); return GpOk; }
static GpStatus WINAPI GdipGetFontSize(void *ff, float *size) { gpfont_t *f = ff; if (!f || f->magic != GPFONT_MAGIC || !size) return GpInvalidParameter; *size = f->size; return GpOk; }
static GpStatus WINAPI GdipGetFontStyle(void *ff, int *style) { gpfont_t *f = ff; if (!f || f->magic != GPFONT_MAGIC || !style) return GpInvalidParameter; *style = f->style; return GpOk; }
static GpStatus WINAPI GdipGetFontUnit(void *ff, int *unit) { gpfont_t *f = ff; if (!f || f->magic != GPFONT_MAGIC || !unit) return GpInvalidParameter; *unit = f->unit; return GpOk; }
static int gp_font_id(gpfont_t *f, float dpi) {
    if (!f || f->magic != GPFONT_MAGIC) return FONT_UI;
    int px = gp_font_px(f, dpi);
    int fam = f->family && f->family->magic == GPFAM_MAGIC ? f->family->index : 0;
    return font_sized(fam, px, (f->style & 1) != 0, (f->style & 2) != 0);
}
static GpStatus WINAPI GdipGetFontHeight(const void *ff, const void *gfx, float *height) {
    gpfont_t *f = (gpfont_t *)ff; if (!f || f->magic != GPFONT_MAGIC || !height) return GpInvalidParameter;
    (void)gfx; int id = gp_font_id(f, 96.0f); *height = (float)font_height(id); return GpOk;
}
static GpStatus WINAPI GdipGetFontHeightGivenDPI(const void *ff, float dpi, float *height) {
    gpfont_t *f = (gpfont_t *)ff; if (!f || f->magic != GPFONT_MAGIC || !height) return GpInvalidParameter;
    int id = gp_font_id(f, dpi); *height = (float)font_height(id); return GpOk;
}
typedef struct { uint32_t magic; } gpfontcol_t;
static GpStatus WINAPI GdipNewInstalledFontCollection(void **out) { if (!out) return GpInvalidParameter; gpfontcol_t *c = kzalloc(sizeof *c); if (!c) return GpOutOfMemory; c->magic = 0x47504354; *out = c; return GpOk; }
static GpStatus WINAPI GdipDeleteFontCollection(void *c) { kfree(c); return GpOk; }
static GpStatus WINAPI GdipGetFontCollectionFamilyCount(void *c, int *n) { (void)c; if (!n) return GpInvalidParameter; *n = font_family_count(); return GpOk; }
static gpfamily_t gp_family_cache[32];
static GpStatus WINAPI GdipGetFontCollectionFamilyList(void *c, INT sought, void **families, INT *found) {
    (void)c; if (!families || !found) return GpInvalidParameter;
    int n = MIN(sought, font_family_count()); if (n > 32) n = 32;
    for (int i = 0; i < n; i++) {
        gpfamily_t *f = &gp_family_cache[i];
        if (f->magic != GPFAM_MAGIC) { memset(f, 0, sizeof *f); f->magic = GPFAM_MAGIC; strlcpy(f->name, font_family_name(i), sizeof f->name); f->index = i; }
        families[i] = f;
    }
    *found = n; return GpOk;
}
static gpsf_t gp_sf_generic_default = { GPSF_MAGIC, 0, 0, 0, 0, 0 };
static gpsf_t gp_sf_generic_typo = { GPSF_MAGIC, 0x5000, 0, 0, 0, 0 };
static GpStatus WINAPI GdipCreateStringFormat(int attrs, uint16_t lang, void **out) {
    (void)lang; if (!out) return GpInvalidParameter;
    gpsf_t *f = kzalloc(sizeof *f); if (!f) return GpOutOfMemory;
    f->magic = GPSF_MAGIC; f->flags = (uint32_t)attrs; f->align = 0; f->line_align = 0; f->trimming = 0; f->hotkey = 0; *out = f; return GpOk;
}
static GpStatus WINAPI GdipDeleteStringFormat(void *fmt) {
    gpsf_t *f = fmt; if (!f || f->magic != GPSF_MAGIC) return GpInvalidParameter;
    if (f == &gp_sf_generic_default || f == &gp_sf_generic_typo) return GpOk;
    f->magic = 0; kfree(f); return GpOk;
}
static GpStatus WINAPI GdipCloneStringFormat(const void *fmt, void **out) {
    const gpsf_t *f = fmt; if (!f || f->magic != GPSF_MAGIC || !out) return GpInvalidParameter;
    gpsf_t *n = kzalloc(sizeof *n); if (!n) return GpOutOfMemory; *n = *f; n->magic = GPSF_MAGIC; *out = n; return GpOk;
}
static GpStatus WINAPI GdipSetStringFormatAlign(void *fmt, int align) { gpsf_t *f = fmt; if (!f || f->magic != GPSF_MAGIC) return GpInvalidParameter; f->align = align; return GpOk; }
static GpStatus WINAPI GdipGetStringFormatAlign(const void *fmt, int *align) { const gpsf_t *f = fmt; if (!f || f->magic != GPSF_MAGIC || !align) return GpInvalidParameter; *align = f->align; return GpOk; }
static GpStatus WINAPI GdipSetStringFormatLineAlign(void *fmt, int align) { gpsf_t *f = fmt; if (!f || f->magic != GPSF_MAGIC) return GpInvalidParameter; f->line_align = align; return GpOk; }
static GpStatus WINAPI GdipGetStringFormatLineAlign(const void *fmt, int *align) { const gpsf_t *f = fmt; if (!f || f->magic != GPSF_MAGIC || !align) return GpInvalidParameter; *align = f->line_align; return GpOk; }
static GpStatus WINAPI GdipSetStringFormatFlags(void *fmt, int flags) { gpsf_t *f = fmt; if (!f || f->magic != GPSF_MAGIC) return GpInvalidParameter; f->flags = (uint32_t)flags; return GpOk; }
static GpStatus WINAPI GdipGetStringFormatFlags(const void *fmt, int *flags) { const gpsf_t *f = fmt; if (!f || f->magic != GPSF_MAGIC || !flags) return GpInvalidParameter; *flags = (int)f->flags; return GpOk; }
static GpStatus WINAPI GdipSetStringFormatTrimming(void *fmt, int trimming) { gpsf_t *f = fmt; if (!f || f->magic != GPSF_MAGIC) return GpInvalidParameter; f->trimming = trimming; return GpOk; }
static GpStatus WINAPI GdipGetStringFormatTrimming(const void *fmt, int *trimming) { const gpsf_t *f = fmt; if (!f || f->magic != GPSF_MAGIC || !trimming) return GpInvalidParameter; *trimming = f->trimming; return GpOk; }
static GpStatus WINAPI GdipSetStringFormatHotkeyPrefix(void *fmt, int h) { gpsf_t *f = fmt; if (!f || f->magic != GPSF_MAGIC) return GpInvalidParameter; f->hotkey = h; return GpOk; }
static GpStatus WINAPI GdipGetStringFormatHotkeyPrefix(const void *fmt, int *h) { const gpsf_t *f = fmt; if (!f || f->magic != GPSF_MAGIC || !h) return GpInvalidParameter; *h = f->hotkey; return GpOk; }
static GpStatus WINAPI GdipGetStringFormatTabStops(const void *fmt, int count, float *offset, float *stops) { (void)fmt; (void)count; if (offset) *offset = 0; if (stops) for (int i = 0; i < count; i++) stops[i] = 0; return GpOk; }
static GpStatus WINAPI GdipSetStringFormatTabStops(void *fmt, float offset, int count, const float *stops) { (void)fmt; (void)offset; (void)count; (void)stops; return GpOk; }
static GpStatus WINAPI GdipGetStringFormatMeasurableCharacterRangeCount(const void *fmt, int *count) { if (!fmt || !count) return GpInvalidParameter; *count = 0; return GpOk; }
static GpStatus WINAPI GdipSetStringFormatMeasurableCharacterRanges(void *fmt, int count, const void *ranges) { (void)fmt; (void)count; (void)ranges; return GpNotImplemented; }
static GpStatus WINAPI GdipStringFormatGetGenericDefault(void **out) { if (!out) return GpInvalidParameter; *out = &gp_sf_generic_default; return GpOk; }
static GpStatus WINAPI GdipStringFormatGetGenericTypographic(void **out) { if (!out) return GpInvalidParameter; *out = &gp_sf_generic_typo; return GpOk; }
static const char *gp_next_line(const char *s, int font, int maxw, bool wrap, int *out_len) {
    if (!*s) { *out_len = 0; return NULL; }
    if (*s == '\n') { *out_len = 0; return s + 1; }
    const char *nl = s; while (*nl && *nl != '\n') nl++;
    int plen = (int)(nl - s), fit = plen;
    if (wrap && maxw > 0 && plen > 0) {
        int f = text_fit_chars(font, s, maxw);
        if (f < plen) {
            int br = f; while (br > 0 && s[br - 1] != ' ' && s[br - 1] != '\t') br--;
            if (br > 0) fit = br; else fit = f;
            if (fit <= 0) fit = f > 0 ? f : 1;
        }
    }
    *out_len = fit;
    if (fit < plen) { const char *nx = s + fit; while (*nx == ' ' || *nx == '\t') nx++; return nx; }
    return *nl == '\n' ? nl + 1 : nl;
}
static void gp_text_measure(int font, const char *s, int maxw, bool wrap, int *out_w, int *out_lines) {
    int lw = 0, lines = 0; const char *p = s;
    while (p) {
        if (!*p) { if (lines == 0) { lines = 1; lw = 0; } break; }
        int len = 0; const char *nx = gp_next_line(p, font, maxw, wrap, &len);
        int w = text_width_n(font, p, len); if (w > lw) lw = w; lines++;
        if (!nx || nx == p) break;
        if (*nx == '\0' && (nx == p + len)) { /* trailing newline */ }
        p = nx;
        if (!*p) { break; }
    }
    if (lines == 0) lines = 1;
    *out_w = lw; *out_lines = lines;
}
static void gp_text_draw(canvas_t *c, int font, const char *s, int x, int y, int maxw, bool wrap, int align, int trimming, uint32_t color) {
    const char *p = s; int py = y;
    while (p) {
        if (!*p) break;
        int len = 0; const char *nx = gp_next_line(p, font, maxw, wrap, &len);
        int w = text_width_n(font, p, len);
        int px = x + (align == 1 ? (maxw - w) / 2 : align == 2 ? maxw - w : 0);
        if (trimming == 3 || trimming == 4) {
            if (maxw > 0 && w > maxw) draw_text_ellipsis(c, font, px, py, maxw, p, color);
            else draw_text_n(c, font, px, py, p, len, color);
        } else draw_text_n(c, font, px, py, p, len, color);
        py += font_height(font);
        if (!nx || nx == p) break;
        p = nx;
    }
}
static int gp_w2u_buf(const WCHAR *w, int len, char *out, int cap) {
    if (!w) { if (cap) out[0] = 0; return 0; }
    if (len < 0) len = w_len(w);
    if (len > 2047) len = 2047;
    WCHAR tmp[2048]; memcpy(tmp, w, (size_t)len * sizeof(WCHAR)); tmp[len] = 0;
    w2u(tmp, out, cap);
    return (int)strlen(out);
}
static GpStatus WINAPI GdipDrawString(void *gfx, const WCHAR *string, INT length, const void *font, const float *layout, const void *format, const void *brush) {
    gpgfx_t *g = GFX(gfx); gpfont_t *f = (gpfont_t *)font; gpbrush_t *b = (gpbrush_t *)brush;
    if (!g || !string || !f || f->magic != GPFONT_MAGIC) return GpInvalidParameter;
    char s[4096]; int slen = gp_w2u_buf(string, length, s, sizeof s); (void)slen;
    const gpsf_t *sf = format && ((const gpsf_t *)format)->magic == GPSF_MAGIC ? (const gpsf_t *)format : &gp_sf_generic_default;
    float lx = layout ? layout[0] : 0, ly = layout ? layout[1] : 0, lw = layout ? layout[2] : 0, lh = layout ? layout[3] : 0;
    int fontid = gp_font_id(f, 96.0f);
    float scale = gp_unitscale(g);
    int maxw = lw > 0 ? (int)(lw * scale + 0.5f) : 0;
    bool wrap = !(sf->flags & 0x1000) && lw > 0;
    int mw, lines; gp_text_measure(fontid, s, maxw, wrap, &mw, &lines);
    int total_h = lines * font_height(fontid);
    float dx, dy; gp_map(g, lx, ly, &dx, &dy);
    int ix = gp_iround(dx), iy = gp_iround(dy);
    gp_save_t sv; gp_begin(g, &sv);
    canvas_t *c = g->c;
    rect_t oldclip = c->clip;
    if (lw > 0 && lh > 0) {
        float x2, y2; gp_map(g, lx + lw, ly + lh, &x2, &y2);
        int rx = gp_iround(x2), ry = gp_iround(y2), cx0 = MIN(ix, rx), cy0 = MIN(iy, ry);
        int cw = rx - ix, ch = ry - iy; if (cw < 0) cw = -cw; if (ch < 0) ch = -ch;
        rect_t clip = R(cx0, cy0, cw, ch);
        if (clip.w > 0 && clip.h > 0) c->clip = rect_intersect(c->clip, clip);
    }
    int yoff = 0; if (lh > 0) { if (sf->line_align == 1) yoff = ((int)(lh * scale) - total_h) / 2; else if (sf->line_align == 2) yoff = (int)(lh * scale) - total_h; }
    uint32_t col = gp_brush_color(b);
    gp_text_draw(c, fontid, s, ix, iy + yoff, maxw, wrap, sf->align, sf->trimming, col);
    c->clip = oldclip;
    gp_end(&sv);
    return GpOk;
}
static GpStatus WINAPI GdipMeasureString(void *gfx, const WCHAR *string, INT length, const void *font, const float *layout, const void *format, float *bounds, INT *fitted, INT *linesFilled) {
    gpgfx_t *g = GFX(gfx); gpfont_t *f = (gpfont_t *)font;
    if (!g || !string || !f || f->magic != GPFONT_MAGIC) return GpInvalidParameter;
    char s[4096]; gp_w2u_buf(string, length, s, sizeof s);
    const gpsf_t *sf = format && ((const gpsf_t *)format)->magic == GPSF_MAGIC ? (const gpsf_t *)format : &gp_sf_generic_default;
    float lx = layout ? layout[0] : 0, ly = layout ? layout[1] : 0, lw = layout ? layout[2] : 0, lh = layout ? layout[3] : 0;
    int fontid = gp_font_id(f, 96.0f);
    bool wrap = !(sf->flags & 0x1000) && lw > 0;
    int maxw = lw > 0 ? gp_iround(lw) : 0;
    int mw, lines; gp_text_measure(fontid, s, maxw, wrap, &mw, &lines);
    if (bounds) { bounds[0] = lx; bounds[1] = ly; bounds[2] = (float)mw; bounds[3] = (float)(lines * font_height(fontid)); }
    if (fitted) *fitted = (INT)strlen(s);
    if (linesFilled) *linesFilled = lines;
    (void)lh;
    return GpOk;
}

/* ---------------- GDI+ image attributes ---------------- */
static float gp_logf(float x) {
    if (x <= 0) return -1000.0f;
    int k = 0; while (x > 2.0f) { x *= 0.5f; k++; } while (x < 1.0f) { x *= 2.0f; k--; }
    float t = (x - 1) / (x + 1), t2 = t * t, sum = 0, term = t;
    for (int i = 1; i < 21; i += 2) { sum += term / (float)i; term *= t2; }
    return 2.0f * sum + (float)k * 0.69314718056f;
}
static float gp_expf(float x) {
    int k = (int)(x / 0.69314718056f); if (x < 0 && x != (float)k * 0.69314718056f) k--;
    float r = x - (float)k * 0.69314718056f, sum = 1, term = 1;
    for (int i = 1; i < 21; i++) { term *= r / (float)i; sum += term; }
    while (k > 0) { sum *= 2.0f; k--; } while (k < 0) { sum *= 0.5f; k++; }
    return sum;
}
static float gp_powf(float v, float e) { if (v <= 0) return 0; if (e == 1.0f) return v; return gp_expf(gp_logf(v) * e); }
static uint32_t gp_image_attr_apply(gpia_t *ia, uint32_t p) {
    if (!ia || ia->magic != GPIA_MAGIC) return p;
    int a = (int)((p >> 24) & 255), r = (int)((p >> 16) & 255), g = (int)((p >> 8) & 255), b = (int)(p & 255);
    if (ia->keys_on) {
        int lr = (int)((ia->key_lo >> 16) & 255), lg = (int)((ia->key_lo >> 8) & 255), lb = (int)(ia->key_lo & 255);
        int hr = (int)((ia->key_hi >> 16) & 255), hg = (int)((ia->key_hi >> 8) & 255), hb = (int)(ia->key_hi & 255);
        if (lr > hr) { int q = lr; lr = hr; hr = q; } if (lg > hg) { int q = lg; lg = hg; hg = q; } if (lb > hb) { int q = lb; lb = hb; hb = q; }
        if (r >= lr && r <= hr && g >= lg && g <= hg && b >= lb && b <= hb) a = 0;
    }
    if (ia->gamma_on && ia->gamma > 0) {
        float e = 1.0f / ia->gamma;
        r = (int)(gp_powf(r / 255.0f, e) * 255.0f + 0.5f); g = (int)(gp_powf(g / 255.0f, e) * 255.0f + 0.5f); b = (int)(gp_powf(b / 255.0f, e) * 255.0f + 0.5f);
        if (r > 255) r = 255; if (g > 255) g = 255; if (b > 255) b = 255;
    }
    if (ia->threshold_on) {
        int t = (int)(ia->threshold * 255.0f + 0.5f);
        r = r >= t ? 255 : 0; g = g >= t ? 255 : 0; b = b >= t ? 255 : 0;
    }
    if (ia->cm_on) {
        float rr = (float)r, gg = (float)g, bb = (float)b, aa = (float)a;
        const float (*m)[5] = ia->cm;
        float R = rr * m[0][0] + gg * m[1][0] + bb * m[2][0] + aa * m[3][0] + 255.0f * m[4][0];
        float G = rr * m[0][1] + gg * m[1][1] + bb * m[2][1] + aa * m[3][1] + 255.0f * m[4][1];
        float B = rr * m[0][2] + gg * m[1][2] + bb * m[2][2] + aa * m[3][2] + 255.0f * m[4][2];
        float A = rr * m[0][3] + gg * m[1][3] + bb * m[2][3] + aa * m[3][3] + 255.0f * m[4][3];
        r = (int)(R + 0.5f); g = (int)(G + 0.5f); b = (int)(B + 0.5f); a = (int)(A + 0.5f);
        if (r < 0) r = 0; if (r > 255) r = 255; if (g < 0) g = 0; if (g > 255) g = 255;
        if (b < 0) b = 0; if (b > 255) b = 255; if (a < 0) a = 0; if (a > 255) a = 255;
    }
    return ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}
static GpStatus WINAPI GdipCreateImageAttributes(void **out) {
    if (!out) return GpInvalidParameter;
    gpia_t *a = kzalloc(sizeof *a); if (!a) return GpOutOfMemory;
    a->magic = GPIA_MAGIC; for (int i = 0; i < 5; i++) for (int j = 0; j < 5; j++) a->cm[i][j] = i == j ? 1.0f : 0.0f;
    a->gamma = 1.0f; a->threshold = 0.5f; *out = a; return GpOk;
}
static GpStatus WINAPI GdipCloneImageAttributes(void *src, void **out) {
    gpia_t *a = src; if (!a || a->magic != GPIA_MAGIC || !out) return GpInvalidParameter;
    gpia_t *n = kzalloc(sizeof *n); if (!n) return GpOutOfMemory; *n = *a; n->magic = GPIA_MAGIC; *out = n; return GpOk;
}
static GpStatus WINAPI GdipDisposeImageAttributes(void *a) { gpia_t *x = a; if (!x || x->magic != GPIA_MAGIC) return GpInvalidParameter; x->magic = 0; kfree(x); return GpOk; }
static GpStatus WINAPI GdipSetImageAttributesColorMatrix(void *a, int type, BOOL enable, const float *m, const float *gray, int flags) {
    (void)gray; (void)flags; gpia_t *x = a; if (!x || x->magic != GPIA_MAGIC) return GpInvalidParameter;
    if (type != 0) return GpOk;
    x->cm_on = enable != 0; if (m) memcpy(x->cm, m, sizeof x->cm); return GpOk;
}
static GpStatus WINAPI GdipSetImageAttributesWrapMode(void *a, int mode, uint32_t arg, BOOL clamp) { (void)arg; (void)clamp; gpia_t *x = a; if (!x || x->magic != GPIA_MAGIC) return GpInvalidParameter; x->wrap = mode; x->wrap_set = true; return GpOk; }
static GpStatus WINAPI GdipSetImageAttributesColorKeys(void *a, int type, BOOL enable, uint32_t lo, uint32_t hi) {
    if (type != 0) return GpOk; gpia_t *x = a; if (!x || x->magic != GPIA_MAGIC) return GpInvalidParameter;
    x->keys_on = enable != 0; x->key_lo = lo; x->key_hi = hi; return GpOk;
}
static GpStatus WINAPI GdipSetImageAttributesOutputChannel(void *a, int type, int ch) { (void)a; (void)type; (void)ch; return GpNotImplemented; }
static GpStatus WINAPI GdipSetImageAttributesOutputChannelColorProfile(void *a, int type, BOOL enable, const WCHAR *p) { (void)a; (void)type; (void)enable; (void)p; return GpNotImplemented; }
static GpStatus WINAPI GdipSetImageAttributesRemapTable(void *a, int type, BOOL enable, uint32_t n, const void *m) { (void)a; (void)type; (void)enable; (void)n; (void)m; return GpNotImplemented; }
static GpStatus WINAPI GdipSetImageAttributesThreshold(void *a, int type, BOOL enable, float t) { if (type != 0) return GpOk; gpia_t *x = a; if (!x || x->magic != GPIA_MAGIC) return GpInvalidParameter; x->threshold_on = enable != 0; x->threshold = t; return GpOk; }
static GpStatus WINAPI GdipSetImageAttributesGamma(void *a, int type, BOOL enable, float g) { if (type != 0) return GpOk; gpia_t *x = a; if (!x || x->magic != GPIA_MAGIC) return GpInvalidParameter; x->gamma_on = enable != 0; x->gamma = g; return GpOk; }
static GpStatus WINAPI GdipSetImageAttributesICMMode(void *a, BOOL enable) { (void)a; (void)enable; return GpNotImplemented; }
static GpStatus WINAPI GdipSetImageAttributesCachedBackground(void *a, BOOL enable) { (void)a; (void)enable; return GpOk; }
static GpStatus WINAPI GdipSetImageAttributesToOriginal(void *a) {
    gpia_t *x = a; if (!x || x->magic != GPIA_MAGIC) return GpInvalidParameter;
    x->cm_on = x->gamma_on = x->threshold_on = x->keys_on = false; x->gamma = 1.0f; x->threshold = 0.5f; x->wrap_set = false;
    for (int i = 0; i < 5; i++) for (int j = 0; j < 5; j++) x->cm[i][j] = i == j ? 1.0f : 0.0f;
    return GpOk;
}
static GpStatus WINAPI GdipGetImageAttributesAdjustedPalette(void *a, void *pal, int type) { (void)a; (void)pal; (void)type; return GpNotImplemented; }

/* ---------------- GDI+ image drawing (with clip, transform and attributes) ---------------- */
static uint32_t gp_sample_pixel(canvas_t *s, float fx, float fy, bool nearest) {
    if (nearest) {
        int ix = (int)(fx + 0.5f), iy = (int)(fy + 0.5f);
        if (ix < 0 || iy < 0 || ix >= s->w || iy >= s->h) return 0;
        return s->px[iy * s->stride + ix];
    }
    int x0 = (int)gp_floorf(fx), y0 = (int)gp_floorf(fy);
    float ax = fx - (float)x0, ay = fy - (float)y0;
    uint32_t q[4]; int sx[2], sy[2];
    sx[0] = x0 < 0 ? (x0 + 1 < 0 ? -1 : 0) : (x0 >= s->w ? s->w - 1 : x0);
    sx[1] = x0 + 1 < 0 ? 0 : (x0 + 1 >= s->w ? s->w - 1 : x0 + 1);
    sy[0] = y0 < 0 ? (y0 + 1 < 0 ? -1 : 0) : (y0 >= s->h ? s->h - 1 : y0);
    sy[1] = y0 + 1 < 0 ? 0 : (y0 + 1 >= s->h ? s->h - 1 : y0 + 1);
    for (int k = 0; k < 4; k++) {
        int xx = sx[k & 1], yy = sy[k >> 1];
        if (fx < 0 || fy < 0 || fx > s->w - 1 || fy > s->h - 1) {
            if (xx < 0 || yy < 0) { q[k] = 0; continue; }
        }
        q[k] = s->px[yy * s->stride + xx];
    }
    uint32_t p = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        float a = (float)((q[0] >> sh) & 255) * (1 - ax) + (float)((q[1] >> sh) & 255) * ax;
        float b = (float)((q[2] >> sh) & 255) * (1 - ax) + (float)((q[3] >> sh) & 255) * ax;
        int v = (int)(a * (1 - ay) + b * ay + 0.5f);
        if (v < 0) v = 0; if (v > 255) v = 255;
        p |= (uint32_t)v << sh;
    }
    return p;
}
static void gp_over_pixel(canvas_t *c, int x, int y, uint32_t p) {
    if (!canvas_in_clip(c, x, y)) return;
    int sa = (int)(p >> 24);
    if (!sa) return;
    if (!c->clip_rgn || c->clip_rgn_n <= 0) {
        if (sa >= 255) { c->px[y * c->stride + x] = p | 0xFF000000u; return; }
        blend_pixel(c, x, y, p, sa); return;
    }
    uint32_t *dp = &c->px[y * c->stride + x];
    uint32_t d = *dp; int da = (int)(d >> 24);
    int oa = sa + da * (255 - sa) / 255;
    if (oa <= 0) { *dp = 0; return; }
    int r = ((int)((p >> 16) & 255) * sa + (int)((d >> 16) & 255) * da * (255 - sa) / 255) / oa;
    int g = ((int)((p >> 8) & 255) * sa + (int)((d >> 8) & 255) * da * (255 - sa) / 255) / oa;
    int b = ((int)(p & 255) * sa + (int)(d & 255) * da * (255 - sa) / 255) / oa;
    *dp = ((uint32_t)oa << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}
static GpStatus gp_draw_image_rect_f(gpgfx_t *g, gpimage_t *i, float dx, float dy, float dw, float dh, float sx, float sy, float sw, float sh, gpia_t *attrs) {
    if (!g || !i) return GpInvalidParameter;
    if (dw == 0 || dh == 0 || sw == 0 || sh == 0) return GpOk;
    canvas_t *d = g->c, *s = i->c;
    gp_save_t sv; gp_begin(g, &sv);
    float inv[6]; if (!gp_mat_invert(g->xf, inv)) { gp_end(&sv); return GpOk; }
    float ox = g->dc ? (float)g->dc->ox : 0, oy = g->dc ? (float)g->dc->oy : 0;
    float cx[4], cy[4]; gp_map(g, dx, dy, &cx[0], &cy[0]); gp_map(g, dx + dw, dy, &cx[1], &cy[1]);
    gp_map(g, dx + dw, dy + dh, &cx[2], &cy[2]); gp_map(g, dx, dy + dh, &cx[3], &cy[3]);
    float minx = cx[0], maxx = cx[0], miny = cy[0], maxy = cy[0];
    for (int k = 1; k < 4; k++) { if (cx[k] < minx) minx = cx[k]; if (cx[k] > maxx) maxx = cx[k]; if (cy[k] < miny) miny = cy[k]; if (cy[k] > maxy) maxy = cy[k]; }
    int x0 = MAX(0, (int)gp_floorf(minx)), x1 = MIN(d->w, (int)gp_ceilf(maxx) + 1);
    int y0 = MAX(0, (int)gp_floorf(miny)), y1 = MIN(d->h, (int)gp_ceilf(maxy) + 1);
    bool nearest = g->interp == 5;
    bool dst_alpha = g->image_target || (g->dc && g->dc->bitmap && dib_argb32(g->dc->bitmap->dib));
    if (dw < 0) { dx += dw; dw = -dw; } if (dh < 0) { dy += dh; dh = -dh; }
    for (int yy = y0; yy < y1; yy++) for (int xx = x0; xx < x1; xx++) {
        if (!canvas_in_clip(d, xx, yy)) continue;
        float devx = (float)xx + 0.5f - ox, devy = (float)yy + 0.5f - oy;
        float wx = devx * inv[0] + devy * inv[2] + inv[4];
        float wy = devx * inv[1] + devy * inv[3] + inv[5];
        if (wx < dx || wy < dy || wx >= dx + dw || wy >= dy + dh) continue;
        float u = (wx - dx) / dw, v = (wy - dy) / dh;
        float sxf = sx + u * sw, syf = sy + v * sh;
        float srcx = sxf - 0.5f, srcy = syf - 0.5f;
        uint32_t p = gp_sample_pixel(s, srcx, srcy, nearest);
        p = gp_image_attr_apply(attrs, p);
        if (!(p >> 24)) continue;
        if (dst_alpha) gp_over_pixel(d, xx, yy, p);
        else blend_pixel(d, xx, yy, p, (int)(p >> 24));
    }
    gp_end(&sv);
    return GpOk;
}

/* ---------------- GDI+ shape and image drawing API ---------------- */
static GpStatus WINAPI GdipCreateFromHDC2(uintptr_t hdc, void *hdev, void **out) { (void)hdev; return GdipCreateFromHDC(hdc, out); }
static GpStatus WINAPI GdipFillRectangle(void *gfx, void *brush, float x, float y, float w, float h) {
    gppath_t p; gp_shape_path_init(&p, 0); gp_add_rect2(&p, x, y, w, h);
    GpStatus st = gp_fill_path_internal(GFX(gfx), &p, (gpbrush_t *)brush); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipFillRectangleI(void *gfx, void *brush, int x, int y, int w, int h) { return GdipFillRectangle(gfx, brush, (float)x, (float)y, (float)w, (float)h); }
static GpStatus WINAPI GdipFillRectangles(void *gfx, void *brush, const float *rects, int count) {
    if (!rects) return GpInvalidParameter;
    gppath_t p; gp_shape_path_init(&p, 0);
    for (int i = 0; i < count; i++) gp_add_rect2(&p, rects[4 * i], rects[4 * i + 1], rects[4 * i + 2], rects[4 * i + 3]);
    GpStatus st = gp_fill_path_internal(GFX(gfx), &p, (gpbrush_t *)brush); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipFillRectanglesI(void *gfx, void *brush, const int32_t *rects, int count) {
    if (!rects) return GpInvalidParameter;
    gppath_t p; gp_shape_path_init(&p, 0);
    for (int i = 0; i < count; i++) gp_add_rect2(&p, (float)rects[4 * i], (float)rects[4 * i + 1], (float)rects[4 * i + 2], (float)rects[4 * i + 3]);
    GpStatus st = gp_fill_path_internal(GFX(gfx), &p, (gpbrush_t *)brush); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipFillEllipse(void *gfx, void *brush, float x, float y, float w, float h) {
    gppath_t p; gp_shape_path_init(&p, 0); gp_add_ellipse2(&p, x, y, w, h);
    GpStatus st = gp_fill_path_internal(GFX(gfx), &p, (gpbrush_t *)brush); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipFillEllipseI(void *gfx, void *brush, int x, int y, int w, int h) { return GdipFillEllipse(gfx, brush, (float)x, (float)y, (float)w, (float)h); }
static GpStatus WINAPI GdipFillPie(void *gfx, void *brush, float x, float y, float w, float h, float start, float sweep) {
    gppath_t p; gp_shape_path_init(&p, 0); gp_add_arc2(&p, x, y, w, h, start, sweep, true);
    GpStatus st = gp_fill_path_internal(GFX(gfx), &p, (gpbrush_t *)brush); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipFillPieI(void *gfx, void *brush, int x, int y, int w, int h, float start, float sweep) { return GdipFillPie(gfx, brush, (float)x, (float)y, (float)w, (float)h, start, sweep); }
static GpStatus WINAPI GdipFillPolygon(void *gfx, void *brush, const float *points, int count, int fillmode) {
    if (!points || count < 1) return GpInvalidParameter;
    gppath_t p; gp_shape_path_init(&p, fillmode); gp_add_poly2(&p, points, count, true);
    GpStatus st = gp_fill_path_internal(GFX(gfx), &p, (gpbrush_t *)brush); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipFillPolygonI(void *gfx, void *brush, const int32_t *points, int count, int fillmode) {
    if (!points || count < 1) return GpInvalidParameter;
    gppath_t p; gp_shape_path_init(&p, fillmode); gp_add_poly_i(&p, points, count, true);
    GpStatus st = gp_fill_path_internal(GFX(gfx), &p, (gpbrush_t *)brush); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipFillPolygon2(void *gfx, void *brush, const float *points, int count) { return GdipFillPolygon(gfx, brush, points, count, 0); }
static GpStatus WINAPI GdipFillPolygon2I(void *gfx, void *brush, const int32_t *points, int count) { return GdipFillPolygonI(gfx, brush, points, count, 0); }
static GpStatus WINAPI GdipFillClosedCurve(void *gfx, void *brush, const float *points, int count) { return GdipFillPolygon(gfx, brush, points, count, 0); }
static GpStatus WINAPI GdipFillClosedCurveI(void *gfx, void *brush, const int32_t *points, int count) { return GdipFillPolygonI(gfx, brush, points, count, 0); }
static GpStatus WINAPI GdipFillClosedCurve2(void *gfx, void *brush, const float *points, int count, float tension, int fillmode) { (void)tension; return GdipFillPolygon(gfx, brush, points, count, fillmode); }
static GpStatus WINAPI GdipFillClosedCurve2I(void *gfx, void *brush, const int32_t *points, int count, float tension, int fillmode) { (void)tension; return GdipFillPolygonI(gfx, brush, points, count, fillmode); }
static GpStatus WINAPI GdipFillPath(void *gfx, void *brush, void *path) { return gp_fill_path_internal(GFX(gfx), (gppath_t *)path, (gpbrush_t *)brush); }
static GpStatus WINAPI GdipFillRegion(void *gfx, void *brush, void *region) {
    gpgfx_t *g = GFX(gfx); gpreg_t *rg = region;
    if (!g || !rg || rg->magic != GPREG_MAGIC) return GpInvalidParameter;
    gppath_t p; gp_shape_path_init(&p, 0);
    if (rg->infinite) gp_add_rect2(&p, 0, 0, (float)g->c->w, (float)g->c->h);
    else for (int i = 0; i < rg->r.n; i++) { rect_t q = rg->r.rects[i]; gp_add_rect2(&p, (float)q.x, (float)q.y, (float)q.w, (float)q.h); }
    GpStatus st = gp_fill_path_internal(g, &p, (gpbrush_t *)brush); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipDrawLine(void *gfx, void *pen, float x1, float y1, float x2, float y2) {
    gppath_t p; gp_shape_path_init(&p, 0); gp_add_line2(&p, x1, y1, x2, y2);
    GpStatus st = gp_stroke_path_internal(GFX(gfx), &p, (gppen_t *)pen); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipDrawLineI(void *gfx, void *pen, int x1, int y1, int x2, int y2) { return GdipDrawLine(gfx, pen, (float)x1, (float)y1, (float)x2, (float)y2); }
static GpStatus WINAPI GdipDrawLines(void *gfx, void *pen, const float *points, int count) {
    if (!points || count < 1) return GpInvalidParameter;
    gppath_t p; gp_shape_path_init(&p, 0); gp_add_poly2(&p, points, count, false);
    GpStatus st = gp_stroke_path_internal(GFX(gfx), &p, (gppen_t *)pen); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipDrawLinesI(void *gfx, void *pen, const int32_t *points, int count) {
    if (!points || count < 1) return GpInvalidParameter;
    gppath_t p; gp_shape_path_init(&p, 0); gp_add_poly_i(&p, points, count, false);
    GpStatus st = gp_stroke_path_internal(GFX(gfx), &p, (gppen_t *)pen); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipDrawArc(void *gfx, void *pen, float x, float y, float w, float h, float start, float sweep) {
    gppath_t p; gp_shape_path_init(&p, 0); gp_add_arc2(&p, x, y, w, h, start, sweep, false);
    GpStatus st = gp_stroke_path_internal(GFX(gfx), &p, (gppen_t *)pen); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipDrawArcI(void *gfx, void *pen, int x, int y, int w, int h, float start, float sweep) { return GdipDrawArc(gfx, pen, (float)x, (float)y, (float)w, (float)h, start, sweep); }
static GpStatus WINAPI GdipDrawBezier(void *gfx, void *pen, float x1, float y1, float x2, float y2, float x3, float y3, float x4, float y4) {
    gppath_t p; gp_shape_path_init(&p, 0); gp_add_bezier2(&p, x1, y1, x2, y2, x3, y3, x4, y4);
    GpStatus st = gp_stroke_path_internal(GFX(gfx), &p, (gppen_t *)pen); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipDrawBezierI(void *gfx, void *pen, int x1, int y1, int x2, int y2, int x3, int y3, int x4, int y4) { return GdipDrawBezier(gfx, pen, (float)x1, (float)y1, (float)x2, (float)y2, (float)x3, (float)y3, (float)x4, (float)y4); }
static GpStatus WINAPI GdipDrawBeziers(void *gfx, void *pen, const float *points, int count) {
    if (!points || count < 4) return GpInvalidParameter;
    gppath_t p; gp_shape_path_init(&p, 0); gp_path_start_at(&p, points[0], points[1]);
    for (int i = 1; i + 2 < count; i += 3) gp_add_bezier2(&p, points[2 * (i - 1)], points[2 * (i - 1) + 1], points[2 * i], points[2 * i + 1], points[2 * (i + 1)], points[2 * (i + 1) + 1], points[2 * (i + 2)], points[2 * (i + 2) + 1]);
    GpStatus st = gp_stroke_path_internal(GFX(gfx), &p, (gppen_t *)pen); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipDrawBeziersI(void *gfx, void *pen, const int32_t *points, int count) {
    if (count < 4 || count % 3 != 1) return GpInvalidParameter;
    float *f = kmalloc((size_t)count * 2 * sizeof(float)); if (!f) return GpOutOfMemory;
    for (int i = 0; i < count * 2; i++) f[i] = (float)points[i];
    GpStatus st = GdipDrawBeziers(gfx, pen, f, count); kfree(f); return st;
}
static GpStatus WINAPI GdipDrawRectangle(void *gfx, void *pen, float x, float y, float w, float h) {
    gppath_t p; gp_shape_path_init(&p, 0); gp_add_rect2(&p, x, y, w, h);
    GpStatus st = gp_stroke_path_internal(GFX(gfx), &p, (gppen_t *)pen); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipDrawRectangleI(void *gfx, void *pen, int x, int y, int w, int h) { return GdipDrawRectangle(gfx, pen, (float)x, (float)y, (float)w, (float)h); }
static GpStatus WINAPI GdipDrawRectangles(void *gfx, void *pen, const float *rects, int count) {
    if (!rects) return GpInvalidParameter;
    gppath_t p; gp_shape_path_init(&p, 0);
    for (int i = 0; i < count; i++) gp_add_rect2(&p, rects[4 * i], rects[4 * i + 1], rects[4 * i + 2], rects[4 * i + 3]);
    GpStatus st = gp_stroke_path_internal(GFX(gfx), &p, (gppen_t *)pen); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipDrawRectanglesI(void *gfx, void *pen, const int32_t *rects, int count) {
    if (!rects) return GpInvalidParameter;
    gppath_t p; gp_shape_path_init(&p, 0);
    for (int i = 0; i < count; i++) gp_add_rect2(&p, (float)rects[4 * i], (float)rects[4 * i + 1], (float)rects[4 * i + 2], (float)rects[4 * i + 3]);
    GpStatus st = gp_stroke_path_internal(GFX(gfx), &p, (gppen_t *)pen); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipDrawEllipse(void *gfx, void *pen, float x, float y, float w, float h) {
    gppath_t p; gp_shape_path_init(&p, 0); gp_add_ellipse2(&p, x, y, w, h);
    GpStatus st = gp_stroke_path_internal(GFX(gfx), &p, (gppen_t *)pen); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipDrawEllipseI(void *gfx, void *pen, int x, int y, int w, int h) { return GdipDrawEllipse(gfx, pen, (float)x, (float)y, (float)w, (float)h); }
static GpStatus WINAPI GdipDrawPie(void *gfx, void *pen, float x, float y, float w, float h, float start, float sweep) {
    gppath_t p; gp_shape_path_init(&p, 0); gp_add_arc2(&p, x, y, w, h, start, sweep, true);
    GpStatus st = gp_stroke_path_internal(GFX(gfx), &p, (gppen_t *)pen); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipDrawPieI(void *gfx, void *pen, int x, int y, int w, int h, float start, float sweep) { return GdipDrawPie(gfx, pen, (float)x, (float)y, (float)w, (float)h, start, sweep); }
static GpStatus WINAPI GdipDrawPolygon(void *gfx, void *pen, const float *points, int count) {
    if (!points || count < 1) return GpInvalidParameter;
    gppath_t p; gp_shape_path_init(&p, 0); gp_add_poly2(&p, points, count, true);
    GpStatus st = gp_stroke_path_internal(GFX(gfx), &p, (gppen_t *)pen); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipDrawPolygonI(void *gfx, void *pen, const int32_t *points, int count) {
    if (!points || count < 1) return GpInvalidParameter;
    gppath_t p; gp_shape_path_init(&p, 0); gp_add_poly_i(&p, points, count, true);
    GpStatus st = gp_stroke_path_internal(GFX(gfx), &p, (gppen_t *)pen); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipDrawCurve(void *gfx, void *pen, const float *points, int count) { return GdipDrawLines(gfx, pen, points, count); }
static GpStatus WINAPI GdipDrawCurveI(void *gfx, void *pen, const int32_t *points, int count) { return GdipDrawLinesI(gfx, pen, points, count); }
static GpStatus WINAPI GdipDrawCurve2(void *gfx, void *pen, const float *points, int count, float tension) { (void)tension; return GdipDrawLines(gfx, pen, points, count); }
static GpStatus WINAPI GdipDrawCurve2I(void *gfx, void *pen, const int32_t *points, int count, float tension) { (void)tension; return GdipDrawLinesI(gfx, pen, points, count); }
static GpStatus WINAPI GdipDrawClosedCurve(void *gfx, void *pen, const float *points, int count) {
    if (!points || count < 1) return GpInvalidParameter;
    gppath_t p; gp_shape_path_init(&p, 0); gp_add_poly2(&p, points, count, true);
    GpStatus st = gp_stroke_path_internal(GFX(gfx), &p, (gppen_t *)pen); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipDrawClosedCurveI(void *gfx, void *pen, const int32_t *points, int count) {
    if (!points || count < 1) return GpInvalidParameter;
    gppath_t p; gp_shape_path_init(&p, 0); gp_add_poly_i(&p, points, count, true);
    GpStatus st = gp_stroke_path_internal(GFX(gfx), &p, (gppen_t *)pen); gp_path_free(&p); return st;
}
static GpStatus WINAPI GdipDrawClosedCurve2(void *gfx, void *pen, const float *points, int count, float tension) { (void)tension; return GdipDrawClosedCurve(gfx, pen, points, count); }
static GpStatus WINAPI GdipDrawClosedCurve2I(void *gfx, void *pen, const int32_t *points, int count, float tension) { (void)tension; return GdipDrawClosedCurveI(gfx, pen, points, count); }
static GpStatus WINAPI GdipDrawPath(void *gfx, void *pen, void *path) { return gp_stroke_path_internal(GFX(gfx), (gppath_t *)path, (gppen_t *)pen); }

static GpStatus WINAPI GdipGetPathWorldBounds(void *path, float *bounds, const void *matrix, const void *pen) {
    gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC || !bounds) return GpInvalidParameter;
    if (p->n <= 0) { bounds[0] = bounds[1] = bounds[2] = bounds[3] = 0; return GpOk; }
    const gpmatrix_t *m = matrix && ((const gpmatrix_t *)matrix)->magic == GPMAT_MAGIC ? (const gpmatrix_t *)matrix : NULL;
    float minx = 1e30f, miny = 1e30f, maxx = -1e30f, maxy = -1e30f;
    for (int i = 0; i < p->n; i++) {
        float x = p->pts[2 * i], y = p->pts[2 * i + 1];
        if (m) gp_mat_pt(m->m, &x, &y, false);
        if (x < minx) minx = x; if (x > maxx) maxx = x; if (y < miny) miny = y; if (y > maxy) maxy = y;
    }
    if (pen && ((const gppen_t *)pen)->magic == GPPEN_MAGIC) {
        float w = ((const gppen_t *)pen)->width * 0.5f;
        minx -= w; miny -= w; maxx += w; maxy += w;
    }
    bounds[0] = minx; bounds[1] = miny; bounds[2] = maxx - minx; bounds[3] = maxy - miny;
    return GpOk;
}
static GpStatus WINAPI GdipGetPathWorldBoundsI(void *path, int32_t *bounds, const void *matrix, const void *pen) {
    float b[4]; GpStatus st = GdipGetPathWorldBounds(path, b, matrix, pen);
    if (st == GpOk) { bounds[0] = gp_iround(b[0]); bounds[1] = gp_iround(b[1]); bounds[2] = gp_iround(b[2]); bounds[3] = gp_iround(b[3]); }
    return st;
}
static GpStatus WINAPI GdipIsVisiblePathPoint(void *path, float x, float y, void *gfx, BOOL *result) {
    (void)gfx; gppath_t *p = path; if (!p || p->magic != GPPATH_MAGIC || !result) return GpInvalidParameter;
    rgn_t r; memset(&r, 0, sizeof r); gp_path_region_world(p, &r);
    *result = rgn_point_in(&r, (int)gp_floorf(x), (int)gp_floorf(y)); rgn_free_data(&r); return GpOk;
}
static GpStatus WINAPI GdipIsVisiblePathPointI(void *path, int x, int y, void *gfx, BOOL *result) { return GdipIsVisiblePathPoint(path, (float)x, (float)y, gfx, result); }
static GpStatus WINAPI GdipIsOutlineVisiblePathPoint(void *path, float x, float y, void *pen, void *gfx, BOOL *result) {
    (void)gfx; gppath_t *p = path; gppen_t *pn = pen; if (!p || p->magic != GPPATH_MAGIC || !result) return GpInvalidParameter;
    float w = pn && pn->magic == GPPEN_MAGIC ? pn->width * 0.5f + 1.0f : 1.0f;
    bool hit = false;
    for (int i = 0; i < p->n && !hit; i++) {
        int j = (i + 1 < p->n && (p->types[i + 1] & 0x7f) != 0) ? i + 1 : i;
        if (j == i) continue;
        float x1 = p->pts[2 * i], y1 = p->pts[2 * i + 1], x2 = p->pts[2 * j], y2 = p->pts[2 * j + 1];
        float vx = x2 - x1, vy = y2 - y1, len2 = vx * vx + vy * vy;
        float t = len2 > 0 ? ((x - x1) * vx + (y - y1) * vy) / len2 : 0; if (t < 0) t = 0; if (t > 1) t = 1;
        float px = x1 + vx * t - x, py = y1 + vy * t - y; if (px * px + py * py <= w * w) hit = true;
    }
    *result = hit; return GpOk;
}
static GpStatus WINAPI GdipIsOutlineVisiblePathPointI(void *path, int x, int y, void *pen, void *gfx, BOOL *result) { return GdipIsOutlineVisiblePathPoint(path, (float)x, (float)y, pen, gfx, result); }

static GpStatus WINAPI GdipDrawImage(void *gfx, void *img, float x, float y) {
    gpimage_t *i = IMG(img); if (!i) return GpInvalidParameter;
    return gp_draw_image_rect_f(GFX(gfx), i, x, y, (float)i->c->w, (float)i->c->h, 0, 0, (float)i->c->w, (float)i->c->h, NULL);
}
static GpStatus WINAPI GdipDrawImageRect(void *gfx, void *img, float x, float y, float w, float h) {
    gpimage_t *i = IMG(img); if (!i) return GpInvalidParameter;
    return gp_draw_image_rect_f(GFX(gfx), i, x, y, w, h, 0, 0, (float)i->c->w, (float)i->c->h, NULL);
}
static GpStatus WINAPI GdipDrawImageRectI(void *gfx, void *img, int x, int y, int w, int h) {
    gpimage_t *i = IMG(img); if (!i) return GpInvalidParameter;
    return gp_draw_image_rect_f(GFX(gfx), i, (float)x, (float)y, (float)w, (float)h, 0, 0, (float)i->c->w, (float)i->c->h, NULL);
}
static GpStatus WINAPI GdipDrawImageI(void *gfx, void *img, int x, int y) {
    gpimage_t *i = IMG(img); if (!i) return GpInvalidParameter;
    return gp_draw_image_rect_f(GFX(gfx), i, (float)x, (float)y, (float)i->c->w, (float)i->c->h, 0, 0, (float)i->c->w, (float)i->c->h, NULL);
}
static GpStatus WINAPI GdipDrawImagePointRect(void *gfx, void *img, float x, float y, float sx, float sy, float sw, float sh, int unit) {
    (void)unit; gpimage_t *i = IMG(img); if (!i) return GpInvalidParameter;
    return gp_draw_image_rect_f(GFX(gfx), i, x, y, sw, sh, sx, sy, sw, sh, NULL);
}
static GpStatus WINAPI GdipDrawImagePointRectI(void *gfx, void *img, int x, int y, int sx, int sy, int sw, int sh, int unit) {
    return GdipDrawImagePointRect(gfx, img, (float)x, (float)y, (float)sx, (float)sy, (float)sw, (float)sh, unit);
}
static GpStatus WINAPI GdipDrawImageRectRect(void *gfx, void *img, float dx, float dy, float dw, float dh, float sx, float sy, float sw, float sh, int unit, void *attrs, void *cb, void *data) {
    (void)unit; (void)cb; (void)data; gpimage_t *i = IMG(img); if (!i) return GpInvalidParameter;
    return gp_draw_image_rect_f(GFX(gfx), i, dx, dy, dw, dh, sx, sy, sw, sh, (gpia_t *)attrs);
}
static GpStatus WINAPI GdipDrawImageRectRectI(void *gfx, void *img, int dx, int dy, int dw, int dh, int sx, int sy, int sw, int sh, int unit, void *attrs, void *cb, void *data) {
    (void)unit; (void)cb; (void)data; gpimage_t *i = IMG(img); if (!i) return GpInvalidParameter;
    return gp_draw_image_rect_f(GFX(gfx), i, (float)dx, (float)dy, (float)dw, (float)dh, (float)sx, (float)sy, (float)sw, (float)sh, (gpia_t *)attrs);
}
static GpStatus WINAPI GdipDrawImagePointsRect(void *gfx, void *img, const float *points, int count, float sx, float sy, float sw, float sh, int unit, void *attrs, void *cb, void *data) {
    (void)unit; (void)cb; (void)data; gpimage_t *i = IMG(img); if (!i || !points || count < 1) return GpInvalidParameter;
    float minx = points[0], maxx = points[0], miny = points[1], maxy = points[1];
    for (int k = 1; k < count; k++) { if (points[2 * k] < minx) minx = points[2 * k]; if (points[2 * k] > maxx) maxx = points[2 * k]; if (points[2 * k + 1] < miny) miny = points[2 * k + 1]; if (points[2 * k + 1] > maxy) maxy = points[2 * k + 1]; }
    return gp_draw_image_rect_f(GFX(gfx), i, minx, miny, maxx - minx, maxy - miny, sx, sy, sw, sh, (gpia_t *)attrs);
}
static GpStatus WINAPI GdipDrawImagePointsRectI(void *gfx, void *img, const int32_t *points, int count, int sx, int sy, int sw, int sh, int unit, void *attrs, void *cb, void *data) {
    if (!points || count < 1) return GpInvalidParameter;
    float *f = kmalloc((size_t)count * 2 * sizeof(float)); if (!f) return GpOutOfMemory;
    for (int k = 0; k < count * 2; k++) f[k] = (float)points[k];
    GpStatus st = GdipDrawImagePointsRect(gfx, img, f, count, (float)sx, (float)sy, (float)sw, (float)sh, unit, attrs, cb, data); kfree(f); return st;
}

static GpStatus WINAPI GdipBitmapGetPixel(void *img, int x, int y, uint32_t *color) {
    gpimage_t *i = IMG(img); if (!i || !color) return GpInvalidParameter;
    if (x < 0 || y < 0 || x >= i->c->w || y >= i->c->h) return GpInvalidParameter;
    *color = i->c->px[y * i->c->stride + x]; return GpOk;
}
static GpStatus WINAPI GdipBitmapSetPixel(void *img, int x, int y, uint32_t color) {
    gpimage_t *i = IMG(img); if (!i) return GpInvalidParameter;
    if (x < 0 || y < 0 || x >= i->c->w || y >= i->c->h) return GpInvalidParameter;
    i->c->px[y * i->c->stride + x] = color; return GpOk;
}
static GpStatus WINAPI GdipGetImagePixelFormat(void *img, int *fmt) { if (!IMG(img) || !fmt) return GpInvalidParameter; *fmt = 0x26200A; return GpOk; }
static GpStatus WINAPI GdipGetImageBounds(void *img, float *rect, int *unit) {
    gpimage_t *i = IMG(img); if (!i || !rect) return GpInvalidParameter;
    rect[0] = 0; rect[1] = 0; rect[2] = (float)i->c->w; rect[3] = (float)i->c->h; if (unit) *unit = 2; return GpOk;
}
static GpStatus WINAPI GdipGetImageType(void *img, int *type) { if (!IMG(img) || !type) return GpInvalidParameter; *type = 1; return GpOk; }
static GpStatus WINAPI GdipGetImageDimension(void *img, float *w, float *h) {
    gpimage_t *i = IMG(img); if (!i || !w || !h) return GpInvalidParameter; *w = (float)i->c->w; *h = (float)i->c->h; return GpOk;
}
#define GP(n) { "gdiplus", #n, (void *)n }
const w32_api_t gdiplus_api[] = {
    GP(GdiplusStartup), GP(GdiplusShutdown), GP(GdipAlloc), GP(GdipFree),
    GP(GdipCreateBitmapFromStream), GP(GdipCreateBitmapFromStreamICM), GP(GdipLoadImageFromStream), GP(GdipCreateBitmapFromHBITMAP),
    GP(GdipCreateBitmapFromScan0), GP(GdipGetImageWidth), GP(GdipGetImageHeight), GP(GdipCloneImage), GP(GdipDisposeImage),
    GP(GdipBitmapGetPixel), GP(GdipBitmapSetPixel), GP(GdipGetImagePixelFormat), GP(GdipGetImageBounds), GP(GdipGetImageType), GP(GdipGetImageDimension),
    GP(GdipImageRotateFlip), GP(GdipCreateHBITMAPFromBitmap), GP(GdipGetImageGraphicsContext), GP(GdipCreateFromHDC), GP(GdipCreateFromHDC2),
    GP(GdipCreateBitmapFromGraphics), GP(GdipDeleteGraphics), GP(GdipGraphicsClear),
    GP(GdipSetInterpolationMode), GP(GdipGetInterpolationMode), GP(GdipSetCompositingQuality), GP(GdipGetCompositingQuality),
    GP(GdipSetSmoothingMode), GP(GdipGetSmoothingMode), GP(GdipSetPixelOffsetMode), GP(GdipGetPixelOffsetMode),
    GP(GdipDrawImage), GP(GdipDrawImageI), GP(GdipDrawImageRect), GP(GdipDrawImageRectI), GP(GdipDrawImageRectRect), GP(GdipDrawImageRectRectI),
    GP(GdipDrawImagePointRect), GP(GdipDrawImagePointRectI), GP(GdipDrawImagePointsRect), GP(GdipDrawImagePointsRectI),
    GP(GdipGetImageEncodersSize), GP(GdipGetImageEncoders), GP(GdipGetImageDecodersSize), GP(GdipGetImageDecoders),
    GP(GdipSaveImageToFile), GP(GdipSaveImageToStream), GP(GdipLoadImageFromFile),
    GP(GdipImageGetFrameCount), GP(GdipImageGetFrameDimensionsCount), GP(GdipImageGetFrameDimensionsList), GP(GdipImageSelectActiveFrame),
    GP(GdipGetPropertyItemSize), GP(GdipGetPropertyItem),
    GP(GdipCreateImageAttributes), GP(GdipCloneImageAttributes), GP(GdipDisposeImageAttributes),
    GP(GdipSetImageAttributesColorMatrix), GP(GdipSetImageAttributesWrapMode), GP(GdipSetImageAttributesColorKeys),
    GP(GdipSetImageAttributesOutputChannel), GP(GdipSetImageAttributesOutputChannelColorProfile), GP(GdipSetImageAttributesRemapTable),
    GP(GdipSetImageAttributesThreshold), GP(GdipSetImageAttributesGamma), GP(GdipSetImageAttributesICMMode),
    GP(GdipSetImageAttributesCachedBackground), GP(GdipSetImageAttributesToOriginal), GP(GdipGetImageAttributesAdjustedPalette),
    GP(GdipCreatePath), GP(GdipCreatePath2), GP(GdipCreatePath2I), GP(GdipClonePath), GP(GdipDeletePath), GP(GdipResetPath),
    GP(GdipGetPointCount), GP(GdipGetPathTypes), GP(GdipGetPathPoints), GP(GdipGetPathPointsI), GP(GdipGetPathFillMode), GP(GdipSetPathFillMode),
    GP(GdipGetPathData), GP(GdipStartPathFigure), GP(GdipClosePathFigure), GP(GdipClosePathFigures), GP(GdipSetPathMarker),
    GP(GdipAddPathLine), GP(GdipAddPathLineI), GP(GdipAddPathLine2), GP(GdipAddPathLine2I),
    GP(GdipAddPathBezier), GP(GdipAddPathBezierI), GP(GdipAddPathBeziers), GP(GdipAddPathBeziersI),
    GP(GdipAddPathRectangle), GP(GdipAddPathRectangleI), GP(GdipAddPathRectangles), GP(GdipAddPathRectanglesI),
    GP(GdipAddPathEllipse), GP(GdipAddPathEllipseI), GP(GdipAddPathArc), GP(GdipAddPathArcI), GP(GdipAddPathPie), GP(GdipAddPathPieI),
    GP(GdipAddPathPolygon), GP(GdipAddPathPolygonI), GP(GdipAddPathCurve), GP(GdipAddPathCurveI), GP(GdipAddPathCurve2), GP(GdipAddPathCurve2I),
    GP(GdipAddPathCurve3), GP(GdipAddPathCurve3I), GP(GdipAddPathClosedCurve), GP(GdipAddPathClosedCurveI), GP(GdipAddPathClosedCurve2), GP(GdipAddPathClosedCurve2I),
    GP(GdipAddPathString), GP(GdipAddPathStringI), GP(GdipTransformPath), GP(GdipFlattenPath), GP(GdipWidenPath), GP(GdipReversePath),
    GP(GdipGetPathLastPoint), GP(GdipGetPathWorldBounds), GP(GdipGetPathWorldBoundsI), GP(GdipIsVisiblePathPoint), GP(GdipIsVisiblePathPointI),
    GP(GdipIsOutlineVisiblePathPoint), GP(GdipIsOutlineVisiblePathPointI),
    GP(GdipCreateSolidFill), GP(GdipSetSolidFillColor), GP(GdipGetSolidFillColor), GP(GdipCloneBrush), GP(GdipDeleteBrush), GP(GdipGetBrushType),
    GP(GdipCreateLineBrush), GP(GdipCreateLineBrushI), GP(GdipCreateLineBrushFromRect), GP(GdipCreateLineBrushFromRectI),
    GP(GdipCreateLineBrushFromRectWithAngle), GP(GdipCreateLineBrushFromRectWithAngleI), GP(GdipSetLineColors), GP(GdipGetLineColors),
    GP(GdipSetLineWrapMode), GP(GdipGetLineWrapMode), GP(GdipCreateHatchBrush), GP(GdipGetHatchStyle), GP(GdipGetHatchForegroundColor), GP(GdipGetHatchBackgroundColor),
    GP(GdipCreatePen1), GP(GdipCreatePen2), GP(GdipClonePen), GP(GdipDeletePen), GP(GdipSetPenWidth), GP(GdipGetPenWidth), GP(GdipSetPenUnit), GP(GdipGetPenUnit),
    GP(GdipSetPenColor), GP(GdipGetPenColor), GP(GdipSetPenBrushFill), GP(GdipGetPenFillType), GP(GdipSetPenDashStyle), GP(GdipGetPenDashStyle),
    GP(GdipSetPenDashArray), GP(GdipGetPenDashArray), GP(GdipGetPenDashCount), GP(GdipSetPenDashCap197819), GP(GdipGetPenDashCap197819),
    GP(GdipSetPenLineCap197819), GP(GdipSetPenStartCap), GP(GdipGetPenStartCap), GP(GdipSetPenEndCap), GP(GdipGetPenEndCap),
    GP(GdipSetPenLineJoin), GP(GdipGetPenLineJoin), GP(GdipSetPenMiterLimit), GP(GdipGetPenMiterLimit), GP(GdipSetPenMode), GP(GdipGetPenMode),
    GP(GdipFillRectangle), GP(GdipFillRectangleI), GP(GdipFillRectangles), GP(GdipFillRectanglesI), GP(GdipFillEllipse), GP(GdipFillEllipseI),
    GP(GdipFillPie), GP(GdipFillPieI), GP(GdipFillPolygon), GP(GdipFillPolygonI), GP(GdipFillPolygon2), GP(GdipFillPolygon2I),
    GP(GdipFillClosedCurve), GP(GdipFillClosedCurveI), GP(GdipFillClosedCurve2), GP(GdipFillClosedCurve2I), GP(GdipFillPath), GP(GdipFillRegion),
    GP(GdipDrawLine), GP(GdipDrawLineI), GP(GdipDrawLines), GP(GdipDrawLinesI), GP(GdipDrawArc), GP(GdipDrawArcI),
    GP(GdipDrawBezier), GP(GdipDrawBezierI), GP(GdipDrawBeziers), GP(GdipDrawBeziersI), GP(GdipDrawRectangle), GP(GdipDrawRectangleI),
    GP(GdipDrawRectangles), GP(GdipDrawRectanglesI), GP(GdipDrawEllipse), GP(GdipDrawEllipseI), GP(GdipDrawPie), GP(GdipDrawPieI),
    GP(GdipDrawPolygon), GP(GdipDrawPolygonI), GP(GdipDrawCurve), GP(GdipDrawCurveI), GP(GdipDrawCurve2), GP(GdipDrawCurve2I),
    GP(GdipDrawClosedCurve), GP(GdipDrawClosedCurveI), GP(GdipDrawClosedCurve2), GP(GdipDrawClosedCurve2I), GP(GdipDrawPath),
    GP(GdipDrawString), GP(GdipMeasureString),
    GP(GdipSetClipRect), GP(GdipSetClipRectI), GP(GdipSetClipPath), GP(GdipSetClipRegion), GP(GdipResetClip), GP(GdipGetClip),
    GP(GdipGetClipBounds), GP(GdipGetClipBoundsI), GP(GdipIsClipEmpty), GP(GdipIsVisiblePoint), GP(GdipIsVisiblePointI),
    GP(GdipIsVisibleRect), GP(GdipIsVisibleRectI), GP(GdipTranslateWorldTransform), GP(GdipScaleWorldTransform), GP(GdipRotateWorldTransform),
    GP(GdipResetWorldTransform), GP(GdipGetWorldTransform), GP(GdipSetWorldTransform), GP(GdipMultiplyWorldTransform),
    GP(GdipGetPageUnit), GP(GdipSetPageUnit), GP(GdipGetPageScale), GP(GdipSetPageScale), GP(GdipGetDpiX), GP(GdipGetDpiY),
    GP(GdipSetTextRenderingHint), GP(GdipGetTextRenderingHint), GP(GdipSetTextContrast), GP(GdipGetTextContrast),
    GP(GdipSaveGraphics), GP(GdipRestoreGraphics), GP(GdipFlush),
    GP(GdipCreateMatrix), GP(GdipCreateMatrix2), GP(GdipCreateMatrix3), GP(GdipCreateMatrix3I), GP(GdipCloneMatrix), GP(GdipDeleteMatrix),
    GP(GdipSetMatrixElements), GP(GdipGetMatrixElements), GP(GdipMultiplyMatrix), GP(GdipTranslateMatrix), GP(GdipScaleMatrix), GP(GdipRotateMatrix),
    GP(GdipInvertMatrix), GP(GdipTransformMatrixPoints), GP(GdipTransformMatrixPointsI), GP(GdipVectorTransformMatrixPoints),
    GP(GdipVectorTransformMatrixPointsI), GP(GdipIsMatrixIdentity), GP(GdipIsMatrixInvertible),
    GP(GdipCreateRegion), GP(GdipCreateRegionRect), GP(GdipCreateRegionRectI), GP(GdipCreateRegionPath), GP(GdipCreateRegionHrgn),
    GP(GdipCloneRegion), GP(GdipDeleteRegion), GP(GdipCombineRegionRect), GP(GdipCombineRegionRectI), GP(GdipCombineRegionPath),
    GP(GdipCombineRegionRegion), GP(GdipGetRegionBounds), GP(GdipGetRegionBoundsI), GP(GdipIsEmptyRegion), GP(GdipIsInfiniteRegion),
    GP(GdipSetEmpty), GP(GdipSetInfinite), GP(GdipIsVisibleRegionPoint), GP(GdipIsVisibleRegionPointI), GP(GdipIsVisibleRegionRect),
    GP(GdipIsVisibleRegionRectI), GP(GdipTranslateRegion), GP(GdipTranslateRegionI), GP(GdipGetRegionScansCount), GP(GdipGetRegionScans),
    GP(GdipGetRegionScansI), GP(GdipGetRegionHRgn), GP(GdipGetRegionDataSize), GP(GdipGetRegionData), GP(GdipCreateRegionRgnData),
    GP(GdipCreateFontFamilyFromName), GP(GdipDeleteFontFamily), GP(GdipCloneFontFamily), GP(GdipGetFamilyName), GP(GdipIsStyleAvailable),
    GP(GdipGetEmHeight), GP(GdipGetCellAscent), GP(GdipGetCellDescent), GP(GdipGetLineSpacing), GP(GdipCreateFont), GP(GdipDeleteFont),
    GP(GdipGetFontSize), GP(GdipGetFontStyle), GP(GdipGetFontUnit), GP(GdipGetFontHeight), GP(GdipGetFontHeightGivenDPI),
    GP(GdipNewInstalledFontCollection), GP(GdipDeleteFontCollection), GP(GdipGetFontCollectionFamilyCount), GP(GdipGetFontCollectionFamilyList),
    GP(GdipCreateStringFormat), GP(GdipDeleteStringFormat), GP(GdipCloneStringFormat), GP(GdipSetStringFormatAlign), GP(GdipGetStringFormatAlign),
    GP(GdipSetStringFormatLineAlign), GP(GdipGetStringFormatLineAlign), GP(GdipSetStringFormatFlags), GP(GdipGetStringFormatFlags),
    GP(GdipSetStringFormatTrimming), GP(GdipGetStringFormatTrimming), GP(GdipSetStringFormatHotkeyPrefix), GP(GdipGetStringFormatHotkeyPrefix),
    GP(GdipGetStringFormatTabStops), GP(GdipSetStringFormatTabStops), GP(GdipGetStringFormatMeasurableCharacterRangeCount),
    GP(GdipSetStringFormatMeasurableCharacterRanges), GP(GdipStringFormatGetGenericDefault), GP(GdipStringFormatGetGenericTypographic),
    { "ole32", "CreateStreamOnHGlobal", (void *)CreateStreamOnHGlobal },
    { NULL, NULL, NULL }
};
