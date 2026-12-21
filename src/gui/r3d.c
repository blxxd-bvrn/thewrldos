/* WRLD 3D: the fixed-function 3D pipeline (see r3d.h).
 *
 * Vertices are transformed by model, view and projection, lit per vertex, then
 * each triangle is clipped against the near plane (Sutherland-Hodgman), divided
 * by w and mapped to the viewport. Rasterisation walks the triangle's bounding
 * box row by row with edge functions; attributes are interpolated as attr/w and
 * 1/w so textures stay straight in perspective, and the depth buffer keeps 1/w
 * (larger is nearer).
 *
 * Two execution paths share that pipeline. On a supported GPU backend
 * (VMware SVGA3D or VirtIO GPU virgl, src/kernel/gpu3d.c) a large draw is
 * handed to the GPU in bounded batches (up to 4096 triangles), with the same
 * fixed-function maths and a depth-buffer convention conversion;
 * any unsupported state or failed draw falls back here. The software rasteriser
 * is row-parallel across the application processors when the work is large
 * enough, and uses SSE2 for vertex transforms, depth clearing and four-pixel
 * depth rejection on x86-64. */
#include "kernel.h"
#include "gfx.h"
#include "r3d.h"
#include "smp.h"
#include "gpu3d.h"
#ifdef __x86_64__
#include <emmintrin.h>
#endif

bool accel3d = true;

/* ---------------- maths (the kernel has no libm) ---------------- */
#define PI_F 3.14159265f
float r3d_sin(float x) {
    while (x > PI_F) x -= 2 * PI_F;
    while (x < -PI_F) x += 2 * PI_F;
    float x2 = x * x;
    return x * (1 - x2 / 6 * (1 - x2 / 20 * (1 - x2 / 42 * (1 - x2 / 72 * (1 - x2 / 110)))));
}
float r3d_cos(float x) { return r3d_sin(x + PI_F / 2); }
float r3d_sqrt(float x) {
    if (x <= 0) return 0;
    float r = x > 1 ? x / 2 : 1;
    for (int i = 0; i < 16; i++) r = 0.5f * (r + x / r);
    return r;
}
mat4 m4_identity(void) { mat4 m = { { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 } }; return m; }
mat4 m4_mul(mat4 a, mat4 b) {
    mat4 r;
    for (int c = 0; c < 4; c++)
        for (int row = 0; row < 4; row++) {
            float s = 0;
            for (int k = 0; k < 4; k++) s += a.m[k * 4 + row] * b.m[c * 4 + k];
            r.m[c * 4 + row] = s;
        }
    return r;
}
mat4 m4_translate(float x, float y, float z) { mat4 m = m4_identity(); m.m[12] = x; m.m[13] = y; m.m[14] = z; return m; }
mat4 m4_scale(float x, float y, float z) { mat4 m = m4_identity(); m.m[0] = x; m.m[5] = y; m.m[10] = z; return m; }
mat4 m4_rotate_x(float a) { mat4 m = m4_identity(); float c = r3d_cos(a), s = r3d_sin(a); m.m[5] = c; m.m[6] = s; m.m[9] = -s; m.m[10] = c; return m; }
mat4 m4_rotate_y(float a) { mat4 m = m4_identity(); float c = r3d_cos(a), s = r3d_sin(a); m.m[0] = c; m.m[2] = -s; m.m[8] = s; m.m[10] = c; return m; }
mat4 m4_rotate_z(float a) { mat4 m = m4_identity(); float c = r3d_cos(a), s = r3d_sin(a); m.m[0] = c; m.m[1] = s; m.m[4] = -s; m.m[5] = c; return m; }
mat4 m4_perspective(float fovy, float aspect, float n, float f) {
    float t = r3d_sin(fovy / 2) / r3d_cos(fovy / 2), fl = 1 / t;
    mat4 m = { { 0 } };
    m.m[0] = fl / aspect; m.m[5] = fl;
    m.m[10] = (f + n) / (n - f); m.m[11] = -1;
    m.m[14] = 2 * f * n / (n - f);
    return m;
}

/* ---------------- state ---------------- */
static float *zbuf;
static int zcap;
const char *r3d_renderer(void) {
    if (gpu3d_available()) return "WRLD 3D fixed-function (GPU offload + multi-core CPU fallback)";
    return ARCH_BITS == 64 ? "WRLD 3D software renderer (x64, SSE2, multi-core)" : "WRLD 3D software renderer (x86, x87)";
}
static void defaults(r3d_t *r) {
    r->proj = m4_perspective(PI_F / 3, (float)r->view.w / r->view.h, 0.1f, 100);
    r->view_m = m4_identity(); r->model = m4_identity();
    r->light[0] = -0.4f; r->light[1] = 0.6f; r->light[2] = 0.7f;
    float l = r3d_sqrt(r->light[0] * r->light[0] + r->light[1] * r->light[1] + r->light[2] * r->light[2]);
    for (int i = 0; i < 3; i++) r->light[i] /= l;
    r->ambient = 0.35f; r->diffuse = 0.75f;
    r->bilinear = true; r->depth_test = r->depth_write = true; r->cull_back = true;
    r->alpha = 255; r->blend = true;
}
bool r3d_begin_with(r3d_t *r, canvas_t *target, rect_t view, float *depth, bool clear) {
    if (!accel3d || !depth) return false;
    memset(r, 0, sizeof *r);
    r->target = target;
    r->view = rect_intersect(view, R(0, 0, target->w, target->h));
    if (r->view.w <= 0 || r->view.h <= 0 || r->view.w != view.w || r->view.h != view.h) return false;
    r->depth = depth;
    defaults(r);
    if (clear) r3d_clear_depth(r);
    return true;
}
bool r3d_begin(r3d_t *r, canvas_t *target, rect_t view) {
    if (!accel3d) return false;
    memset(r, 0, sizeof *r);
    r->target = target;
    r->view = rect_intersect(view, R(0, 0, target->w, target->h));
    if (r->view.w <= 0 || r->view.h <= 0) return false;
    int need = r->view.w * r->view.h;
    if (need > zcap) {
        float *nz = krealloc(zbuf, sizeof(float) * need);
        if (!nz) return false;
        zbuf = nz; zcap = need;
    }
    r->depth = zbuf;
    defaults(r);
    r3d_clear_depth(r);
    return true;
}
void r3d_clear_depth(r3d_t *r) {
    int n = r->view.w * r->view.h;
    float *d = r->depth;
#ifdef __x86_64__
    __m128 z = _mm_setzero_ps();
    int i = 0;
    for (; i + 4 <= n; i += 4) _mm_storeu_ps(d + i, z);
    for (; i < n; i++) d[i] = 0;
#else
    for (int i = 0; i < n; i++) d[i] = 0;
#endif
}

/* ---------------- pipeline ---------------- */
typedef struct { float x, y, z, w; float u, v; float r, g, b, a; } cv_t;   /* clip-space vertex with attributes */

/* lighting and colour are kept scalar and in the original evaluation order, so
 * the SSE vertex path and the scalar path produce bit-identical vertices. */
static void shade_vertex(r3d_t *r, const r3d_vertex_t *v, cv_t *o) {
    o->u = v->u; o->v = v->v;
    float k = 1;
    if (r->lighting) {                                        /* normal through the model matrix (no scaling assumed) */
        const float *mm = r->model.m;
        float nx = mm[0] * v->nx + mm[4] * v->ny + mm[8] * v->nz;
        float ny = mm[1] * v->nx + mm[5] * v->ny + mm[9] * v->nz;
        float nz = mm[2] * v->nx + mm[6] * v->ny + mm[10] * v->nz;
        float l = r3d_sqrt(nx * nx + ny * ny + nz * nz);
        if (l > 0) { nx /= l; ny /= l; nz /= l; }
        float d = nx * r->light[0] + ny * r->light[1] + nz * r->light[2];
        k = r->ambient + (d > 0 ? d : 0) * r->diffuse;
        if (k > 1.25f) k = 1.25f;
    }
    o->r = C_R(v->color) / 255.0f * k; o->g = C_G(v->color) / 255.0f * k; o->b = C_B(v->color) / 255.0f * k;
    o->a = C_A(v->color) / 255.0f;
}
static cv_t transform(r3d_t *r, const mat4 *mvp, const r3d_vertex_t *v) {
    const float *m = mvp->m;
    cv_t o;
    float W = v->w != 0 ? v->w : 1;
    o.x = m[0] * v->x + m[4] * v->y + m[8] * v->z + m[12] * W;
    o.y = m[1] * v->x + m[5] * v->y + m[9] * v->z + m[13] * W;
    o.z = m[2] * v->x + m[6] * v->y + m[10] * v->z + m[14] * W;
    o.w = m[3] * v->x + m[7] * v->y + m[11] * v->z + m[15] * W;
    shade_vertex(r, v, &o);
    return o;
}
#ifdef __x86_64__
/* Four vertices through the same matrix and lighting with SSE2. The matrix
 * products are accumulated in the scalar order. */
static void transform4(r3d_t *r, const mat4 *mvp, const r3d_vertex_t *v, cv_t *o) {
    float x[4], y[4], z[4], w[4];
    for (int i = 0; i < 4; i++) {
        x[i] = v[i].x; y[i] = v[i].y; z[i] = v[i].z; w[i] = v[i].w != 0 ? v[i].w : 1;
    }
    __m128 vx = _mm_loadu_ps(x), vy = _mm_loadu_ps(y), vz = _mm_loadu_ps(z), vw = _mm_loadu_ps(w);
    const float *m = mvp->m;
    __m128 ox = _mm_add_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(vx, _mm_set1_ps(m[0])), _mm_mul_ps(vy, _mm_set1_ps(m[4]))),
                                      _mm_mul_ps(vz, _mm_set1_ps(m[8]))), _mm_mul_ps(vw, _mm_set1_ps(m[12])));
    __m128 oy = _mm_add_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(vx, _mm_set1_ps(m[1])), _mm_mul_ps(vy, _mm_set1_ps(m[5]))),
                                      _mm_mul_ps(vz, _mm_set1_ps(m[9]))), _mm_mul_ps(vw, _mm_set1_ps(m[13])));
    __m128 oz = _mm_add_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(vx, _mm_set1_ps(m[2])), _mm_mul_ps(vy, _mm_set1_ps(m[6]))),
                                      _mm_mul_ps(vz, _mm_set1_ps(m[10]))), _mm_mul_ps(vw, _mm_set1_ps(m[14])));
    __m128 ow = _mm_add_ps(_mm_add_ps(_mm_add_ps(_mm_mul_ps(vx, _mm_set1_ps(m[3])), _mm_mul_ps(vy, _mm_set1_ps(m[7]))),
                                      _mm_mul_ps(vz, _mm_set1_ps(m[11]))), _mm_mul_ps(vw, _mm_set1_ps(m[15])));
    float fx[4], fy[4], fz[4], fw[4];
    _mm_storeu_ps(fx, ox); _mm_storeu_ps(fy, oy); _mm_storeu_ps(fz, oz); _mm_storeu_ps(fw, ow);
    for (int i = 0; i < 4; i++) {
        o[i].x = fx[i]; o[i].y = fy[i]; o[i].z = fz[i]; o[i].w = fw[i];
        shade_vertex(r, &v[i], &o[i]);
    }
}
#endif
static cv_t lerp(const cv_t *a, const cv_t *b, float t) {
    cv_t o;
    o.x = a->x + (b->x - a->x) * t; o.y = a->y + (b->y - a->y) * t; o.z = a->z + (b->z - a->z) * t; o.w = a->w + (b->w - a->w) * t;
    o.u = a->u + (b->u - a->u) * t; o.v = a->v + (b->v - a->v) * t;
    o.r = a->r + (b->r - a->r) * t; o.g = a->g + (b->g - a->g) * t; o.b = a->b + (b->b - a->b) * t; o.a = a->a + (b->a - a->a) * t;
    return o;
}

/* texel fetch; u, v in 16.16 texels (already scaled by the texture size) */
static inline uint32_t fetch_nearest(const canvas_t *t, int32_t u, int32_t v) {
    int x = u >> 16, y = v >> 16;
    x = x < 0 ? 0 : x >= t->w ? t->w - 1 : x; y = y < 0 ? 0 : y >= t->h ? t->h - 1 : y;
    return t->px[y * t->stride + x];
}
static inline uint32_t fetch_bilinear(const canvas_t *t, int32_t u, int32_t v) {
    u -= 0x8000; v -= 0x8000;                                  /* texel centres */
    int x0 = u >> 16, y0 = v >> 16, ax = (u >> 8) & 255, ay = (v >> 8) & 255;
    int x1 = x0 + 1, y1 = y0 + 1;
    x0 = x0 < 0 ? 0 : x0 >= t->w ? t->w - 1 : x0; x1 = x1 < 0 ? 0 : x1 >= t->w ? t->w - 1 : x1;
    y0 = y0 < 0 ? 0 : y0 >= t->h ? t->h - 1 : y0; y1 = y1 < 0 ? 0 : y1 >= t->h ? t->h - 1 : y1;
    const uint32_t *r0 = t->px + y0 * t->stride, *r1 = t->px + y1 * t->stride;
    uint32_t c00 = r0[x0], c10 = r0[x1], c01 = r1[x0], c11 = r1[x1];
    /* two channels at a time: (A,G) and (R,B) */
    uint32_t ag00 = (c00 >> 8) & 0x00FF00FF, ag10 = (c10 >> 8) & 0x00FF00FF, ag01 = (c01 >> 8) & 0x00FF00FF, ag11 = (c11 >> 8) & 0x00FF00FF;
    uint32_t rb00 = c00 & 0x00FF00FF, rb10 = c10 & 0x00FF00FF, rb01 = c01 & 0x00FF00FF, rb11 = c11 & 0x00FF00FF;
    uint32_t agt = (ag00 + (((ag10 - ag00) * ax) >> 8)) & 0x00FF00FF, agb = (ag01 + (((ag11 - ag01) * ax) >> 8)) & 0x00FF00FF;
    uint32_t rbt = (rb00 + (((rb10 - rb00) * ax) >> 8)) & 0x00FF00FF, rbb = (rb01 + (((rb11 - rb01) * ax) >> 8)) & 0x00FF00FF;
    uint32_t ag = (agt + (((agb - agt) * ay) >> 8)) & 0x00FF00FF, rb = (rbt + (((rbb - rbt) * ay) >> 8)) & 0x00FF00FF;
    return (ag << 8) | rb;
}

typedef struct { float sx, sy, iz, uw, vw, rw, gw, bw, aw; } sv_t;   /* screen vertex: attributes divided by w */
#define NATTR 7                                                   /* iz, uw, vw, rw, gw, bw, aw */
#define SPAN 16                                                   /* pixels between perspective divisions */

/* One set-up triangle: the attribute planes, culling and the clipped bounding
 * box are computed once; row bands can then be rasterised by separate workers. */
typedef struct {
    sv_t a, b, c;
    float inv;
    float dx[NATTR], dy[NATTR];
    int y0, y1, cx0, cx1;
} rtri_t;

static bool setup_triangle(r3d_t *r, rect_t cl, const sv_t *a, const sv_t *b, const sv_t *c, rtri_t *out) {
    float area = (b->sx - a->sx) * (c->sy - a->sy) - (b->sy - a->sy) * (c->sx - a->sx);
    if (area > -1e-6f && area < 1e-6f) return false;
    if (r->cull_back && (r->front_cw ? area < 0 : area > 0)) return false;   /* screen y points down: counter-clockwise faces are negative */
    float miny = MIN(a->sy, MIN(b->sy, c->sy)), maxy = MAX(a->sy, MAX(b->sy, c->sy));
    float minx = MIN(a->sx, MIN(b->sx, c->sx)), maxx = MAX(a->sx, MAX(b->sx, c->sx));
    int y0 = MAX(cl.y, (int)miny), y1 = MIN(cl.y + cl.h - 1, (int)maxy + 1);
    int cx0 = MAX(cl.x, (int)minx), cx1 = MIN(cl.x + cl.w - 1, (int)maxx + 1);
    if (y0 > y1 || cx0 > cx1) return false;
    r->triangles++;
    out->a = *a; out->b = *b; out->c = *c;
    out->inv = 1.0f / area;
    out->y0 = y0; out->y1 = y1; out->cx0 = cx0; out->cx1 = cx1;
    /* attribute planes: A(x, y) = A_a + dAdx (x - a.sx) + dAdy (y - a.sy) */
    const float *va = &a->iz, *vb = &b->iz, *vc = &c->iz;
    for (int k = 0; k < NATTR; k++) {
        float e1 = vb[k] - va[k], e2 = vc[k] - va[k];
        out->dx[k] = (e1 * (c->sy - a->sy) - e2 * (b->sy - a->sy)) * out->inv;
        out->dy[k] = (e2 * (b->sx - a->sx) - e1 * (c->sx - a->sx)) * out->inv;
    }
    return true;
}

/* Rasterise rows [row_lo, row_hi) of one set-up triangle. Every attribute is a
 * plane over the screen (attr/w is linear), stepped by adds. The perspective
 * division happens every SPAN pixels, with linear steps between. On x86-64 a
 * block of four depths is rejected together with SSE2 before any texel fetch;
 * the scalar result for the remaining pixels is unchanged. */
static void raster_rows(r3d_t *r, const rtri_t *g, int row_lo, int row_hi, uint32_t *pixels) {
    int y0 = MAX(g->y0, row_lo), y1 = MIN(g->y1, row_hi - 1);
    if (y0 > y1) return;
    const sv_t *a = &g->a, *b = &g->b, *c = &g->c;
    float area = (b->sx - a->sx) * (c->sy - a->sy) - (b->sy - a->sy) * (c->sx - a->sx);
    canvas_t *t = r->target;
    const float *va = &a->iz;
    const float *tx = g->dx, *ty = g->dy;
    /* edges as x-ranges: for edge (p, q) the inside is where E(x) = (q.sx - p.sx)(y - p.sy) - (q.sy - p.sy)(x - p.sx) has the sign of -area */
    const sv_t *E[3][2] = { { a, b }, { b, c }, { c, a } };
    const canvas_t *tex = r->texture;
    float tw = tex ? (float)tex->w * 65536.0f : 0, th = tex ? (float)tex->h * 65536.0f : 0;
    int galpha = r->alpha;
    float sgn = area > 0 ? 1.0f : -1.0f;                         /* E(opposite vertex) = area: inside has its sign */
    int cx0 = g->cx0, cx1 = g->cx1;
    uint32_t np = 0;
    for (int y = y0; y <= y1; y++) {
        float py = y + 0.5f, lo = cx0, hi = cx1 + 1;
        for (int e = 0; e < 3; e++) {
            const sv_t *p = E[e][0], *q = E[e][1];
            /* sgn * E(x) >= 0  <=>  sgn * (A + B x) >= 0 with B = -(q.sy - p.sy) */
            float A = (q->sx - p->sx) * (py - p->sy) + (q->sy - p->sy) * p->sx, B = -(q->sy - p->sy);
            A *= sgn; B *= sgn;
            if (B > 1e-9f) { float xl = -A / B; if (xl > lo) lo = xl; }
            else if (B < -1e-9f) { float xr = -A / B; if (xr < hi) hi = xr; }
            else if (A < 0) { lo = hi; break; }
        }
        float fl = lo - 0.5f, fh = hi - 0.5f;                     /* pixel centres x + 0.5 inside [lo, hi] */
        int xs = (int)fl; if (xs < fl) xs++;                      /* ceil */
        int xe = (int)fh; if (xe > fh) xe--;                      /* floor */
        if (xs < cx0) xs = cx0;
        if (xe > cx1) xe = cx1;
        if (xs > xe) continue;
        uint32_t *row = t->px + (size_t)y * t->stride;
        float *zrow = r->depth + (size_t)(y - r->view.y) * r->view.w - r->view.x;
        float px0 = xs + 0.5f;
        float at[NATTR];
        for (int k = 0; k < NATTR; k++) at[k] = va[k] + tx[k] * (px0 - a->sx) + ty[k] * (py - a->sy);
        int x = xs;
        while (x <= xe) {
            int n = MIN(SPAN, xe - x + 1);
            /* perspective-correct values at both ends of the span */
            float z0 = 1.0f / at[0], iz1 = at[0] + tx[0] * n, z1 = 1.0f / iz1;
            float u0 = at[1] * z0 * tw, v0 = at[2] * z0 * th;
            float u1 = (at[1] + tx[1] * n) * z1 * tw, v1 = (at[2] + tx[2] * n) * z1 * th;
            float r0 = at[3] * z0, g0 = at[4] * z0, b0 = at[5] * z0, a0 = at[6] * z0;
            float r1 = (at[3] + tx[3] * n) * z1, g1 = (at[4] + tx[4] * n) * z1, b1 = (at[5] + tx[5] * n) * z1, a1 = (at[6] + tx[6] * n) * z1;
            int32_t U = (int32_t)u0, V = (int32_t)v0, dU = (int32_t)((u1 - u0) / n), dV = (int32_t)((v1 - v0) / n);
            /* colour factors in 8.8 fixed point (1.0 = 256) */
            int32_t CR = (int32_t)(r0 * 65536), CG = (int32_t)(g0 * 65536), CB = (int32_t)(b0 * 65536), CA = (int32_t)(a0 * 65536);
            int32_t dCR = (int32_t)((r1 - r0) * 65536 / n), dCG = (int32_t)((g1 - g0) * 65536 / n), dCB = (int32_t)((b1 - b0) * 65536 / n), dCA = (int32_t)((a1 - a0) * 65536 / n);
            float iz = at[0], diz = tx[0];
            int i = 0;
            while (i < n) {
                int block = 1;
#ifdef __x86_64__
                if (r->depth_test && i + 4 <= n) {
                    float zb0 = iz, zb1 = zb0 + diz, zb2 = zb1 + diz, zb3 = zb2 + diz;
                    __m128 vz = _mm_set_ps(zb3, zb2, zb1, zb0);
                    __m128 zd = _mm_loadu_ps(zrow + x);
                    if (!_mm_movemask_ps(_mm_cmpgt_ps(vz, zd))) {
                        iz = zb3 + diz; x += 4; i += 4;
                        U += dU * 4; V += dV * 4; CR += dCR * 4; CG += dCG * 4; CB += dCB * 4; CA += dCA * 4;
                        continue;
                    }
                    block = 4;
                }
#endif
                for (int j = 0; j < block; j++, iz += diz, x++, i++, U += dU, V += dV, CR += dCR, CG += dCG, CB += dCB, CA += dCA) {
                    if (r->depth_test && iz <= zrow[x]) continue;
                    uint32_t col = tex ? (r->bilinear ? fetch_bilinear(tex, U, V) : fetch_nearest(tex, U, V)) : 0xFFFFFFFFu;
                    int R_ = (C_R(col) * CR) >> 16, G_ = (C_G(col) * CG) >> 16, B_ = (C_B(col) * CB) >> 16;
                    int A_ = r->blend ? (((C_A(col) * CA) >> 16) * galpha / 255) : 255;
                    R_ = R_ > 255 ? 255 : R_ < 0 ? 0 : R_; G_ = G_ > 255 ? 255 : G_ < 0 ? 0 : G_; B_ = B_ > 255 ? 255 : B_ < 0 ? 0 : B_;
                    if (A_ > 0) {
                        if (A_ >= 255) row[x] = 0xFF000000u | (R_ << 16) | (G_ << 8) | B_;
                        else {
                            uint32_t d = row[x];
                            int ia = 255 - A_;
                            row[x] = 0xFF000000u | (((R_ * A_ + C_R(d) * ia) / 255) << 16) | (((G_ * A_ + C_G(d) * ia) / 255) << 8) | ((B_ * A_ + C_B(d) * ia) / 255);
                        }
                        if (r->depth_write) zrow[x] = iz;
                        np++;
                    }
                }
            }
            for (int k = 0; k < NATTR; k++) at[k] += tx[k] * n;
        }
    }
    *pixels += np;
}
static sv_t to_screen(r3d_t *r, const cv_t *v) {
    sv_t s;
    float iw = 1.0f / v->w;
    s.sx = r->view.x + (v->x * iw * 0.5f + 0.5f) * r->view.w;
    s.sy = r->view.y + (0.5f - v->y * iw * 0.5f) * r->view.h;
    s.iz = iw;
    s.uw = v->u * iw; s.vw = v->v * iw;
    s.rw = v->r * iw; s.gw = v->g * iw; s.bw = v->b * iw; s.aw = v->a * iw;
    return s;
}

/* ---------------- SVGA3D fixed-function offload ---------------- */
/* r3d's software depth buffer stores 1/w (larger is nearer, cleared to 0).
 * SVGA3D/D3D depth is 0..1 (smaller is nearer, cleared to 1). With z_clip =
 * w - 0.1 the hardware interpolates depth = 1 - 0.1/w = 1 - 0.1*iz, which is
 * monotonic in the same direction as 1/w, and its near clip z>=0 is exactly
 * r3d's w >= 0.1 clip. The depth buffer is converted on upload/readback. */
#define R3D_GPU_NEAR 0.1f
#define R3D_GPU_DEPTH_SCALE 10.0f             /* 1 / R3D_GPU_NEAR */
#define R3D_GPU_MIN_TRIS 8
#define R3D_GPU_COVER_DIV 8                   /* estimated covered area >= target area / 8 */
#define R3D_GPU_MAX_BATCH 4096
#define R3D_GPU_STAGING (16u * 1024 * 1024)   /* gpu3d.c's staging GMR size */

enum { SM3_MOV = 1, SM3_MUL = 5, SM3_DCL = 31, SM3_TEX = 66, SM3_DEF = 81 };
enum { SM3_R_TEMP = 0, SM3_R_INPUT = 1, SM3_R_CONST = 2, SM3_R_OUTPUT = 6, SM3_R_COLOR = 8, SM3_R_SAMPLER = 10 };
static uint32_t sm3_reg(int type, int index) {
    return 0x80000000u | ((uint32_t)(type & 7) << 28) | ((uint32_t)(type & 24) << 8) | (uint32_t)index;
}
static uint32_t sm3_dst(int type, int index, int mask, bool sat) {
    return sm3_reg(type, index) | ((uint32_t)mask << 16) | (sat ? 1u << 20 : 0);
}
static uint32_t sm3_src(int type, int index) { return sm3_reg(type, index) | 0x00E40000u; }
static void sm3_emit(uint32_t *w, int *n, int op, int nops, const uint32_t *a) {
    w[(*n)++] = (uint32_t)op | ((uint32_t)nops << 24);
    for (int i = 0; i < nops; i++) w[(*n)++] = a[i];
}
static void sm3_op1(uint32_t *w, int *n, int op, uint32_t d, uint32_t a) { uint32_t x[] = { d, a }; sm3_emit(w, n, op, 2, x); }
static void sm3_op2(uint32_t *w, int *n, int op, uint32_t d, uint32_t a, uint32_t b) { uint32_t x[] = { d, a, b }; sm3_emit(w, n, op, 3, x); }
static void sm3_dcl(uint32_t *w, int *n, uint32_t usage, uint32_t d) { uint32_t x[] = { usage, d }; sm3_emit(w, n, SM3_DCL, 2, x); }

typedef struct { uint32_t words[64]; int nwords; uint64_t serial; } r3d_sm3_t;
static r3d_sm3_t r3d_vs, r3d_ps[4];
static uint64_t r3d_shader_serial = 0x723D0000;

static void build_vs(r3d_sm3_t *s) {
    int n = 0;
    s->words[n++] = 0xFFFE0300u;
    for (int i = 0; i < 3; i++) sm3_dcl(s->words, &n, 0x80000005u | ((uint32_t)i << 16), sm3_dst(SM3_R_INPUT, i, 15, false));
    sm3_dcl(s->words, &n, 0x80000000u, sm3_dst(SM3_R_OUTPUT, 0, 15, false));
    sm3_dcl(s->words, &n, 0x80000005u, sm3_dst(SM3_R_OUTPUT, 1, 15, false));
    sm3_dcl(s->words, &n, 0x80000005u | (1u << 16), sm3_dst(SM3_R_OUTPUT, 2, 15, false));
    for (int i = 0; i < 3; i++) sm3_op1(s->words, &n, SM3_MOV, sm3_dst(SM3_R_OUTPUT, i, 15, false), sm3_src(SM3_R_INPUT, i));
    s->words[n++] = 0xFFFF;
    s->nwords = n; s->serial = ++r3d_shader_serial;
}
/* variant bits: 1 = textured, 2 = alpha blending (otherwise opaque) */
static void build_ps(r3d_sm3_t *s, int variant) {
    bool texture = (variant & 1) != 0, blend = (variant & 2) != 0;
    int n = 0;
    s->words[n++] = 0xFFFF0300u;
    sm3_dcl(s->words, &n, 0x80000005u, sm3_dst(SM3_R_INPUT, 0, 15, false));          /* colour */
    sm3_dcl(s->words, &n, 0x80000005u | (1u << 16), sm3_dst(SM3_R_INPUT, 1, 15, false)); /* uv */
    if (texture) sm3_dcl(s->words, &n, 0x90000000u, sm3_dst(SM3_R_SAMPLER, 0, 15, false));
    if (!blend) {
        uint32_t x[] = { sm3_dst(SM3_R_CONST, 0, 15, false), 0x3F800000u, 0x3F800000u, 0x3F800000u, 0x3F800000u };
        sm3_emit(s->words, &n, SM3_DEF, 5, x);
    }
    if (texture) {
        uint32_t x[] = { sm3_dst(SM3_R_TEMP, 0, 15, false), sm3_src(SM3_R_INPUT, 1), sm3_src(SM3_R_SAMPLER, 0) };
        sm3_emit(s->words, &n, SM3_TEX, 3, x);
        sm3_op2(s->words, &n, SM3_MUL, sm3_dst(SM3_R_COLOR, 0, 15, false), sm3_src(SM3_R_TEMP, 0), sm3_src(SM3_R_INPUT, 0));
    } else {
        sm3_op1(s->words, &n, SM3_MOV, sm3_dst(SM3_R_COLOR, 0, 15, false), sm3_src(SM3_R_INPUT, 0));
    }
    if (!blend) sm3_op1(s->words, &n, SM3_MOV, sm3_dst(SM3_R_COLOR, 0, 8, false), sm3_src(SM3_R_CONST, 0));
    s->words[n++] = 0xFFFF;
    s->nwords = n; s->serial = ++r3d_shader_serial;
}
static void ensure_r3d_shaders(void) {
    if (!r3d_vs.serial) {
        build_vs(&r3d_vs);
        for (int i = 0; i < 4; i++) build_ps(&r3d_ps[i], i);
    }
}

/* Estimate screen coverage from a transformed triangle and count its rough
 * pixel area for the frame statistics. */
static void gpu_coverage(const cv_t *p, int W, int H, int64_t *cov) {
    bool behind = false, front = false;
    for (int k = 0; k < 3; k++) { if (p[k].w < R3D_GPU_NEAR) behind = true; else front = true; }
    if (!front) return;                                          /* entirely in front of/behind the near plane: clipped away */
    if (behind) { *cov += (int64_t)W * H; return; }
    float minx = 1e30f, maxx = -1e30f, miny = 1e30f, maxy = -1e30f;
    for (int k = 0; k < 3; k++) {
        float iw = 1.0f / p[k].w;
        float sx = (p[k].x * iw * 0.5f + 0.5f) * (float)W, sy = (0.5f - p[k].y * iw * 0.5f) * (float)H;
        if (sx < minx) minx = sx; if (sx > maxx) maxx = sx;
        if (sy < miny) miny = sy; if (sy > maxy) maxy = sy;
    }
    if (maxx <= 0 || maxy <= 0 || minx >= (float)W || miny >= (float)H) return;
    if (minx < 0) minx = 0; if (miny < 0) miny = 0;
    if (maxx > (float)W) maxx = (float)W; if (maxy > (float)H) maxy = (float)H;
    int x0 = (int)minx, y0 = (int)miny, x1 = (int)maxx, y1 = (int)maxy;
    if (x1 >= W) x1 = W - 1; if (y1 >= H) y1 = H - 1;
    if (x1 >= x0 && y1 >= y0) *cov += (int64_t)(x1 - x0 + 1) * (y1 - y0 + 1);
}

static void gpu_put_triangle(const cv_t *p, float *vb, uint32_t *verts, int W, int H, bool blend, float gmul, int64_t *cov) {
    gpu_coverage(p, W, H, cov);
    float invW = 1.0f / (float)W, invH = 1.0f / (float)H;
    for (int j = 0; j < 3; j++) {
        float *o = vb + (size_t)(*verts) * 12;
        float w = p[j].w;
        o[0] = p[j].x - w * invW;                                /* half-pixel shift to SVGA3D integer pixel centres */
        o[1] = p[j].y + w * invH;
        o[2] = w - R3D_GPU_NEAR;                                 /* z >= 0 <=> w >= 0.1 */
        o[3] = w;
        o[4] = p[j].r; o[5] = p[j].g; o[6] = p[j].b; o[7] = p[j].a * (blend ? gmul : 1.0f);
        o[8] = p[j].u; o[9] = p[j].v; o[10] = 0.0f; o[11] = 1.0f;
        (*verts)++;
    }
}

/* Draw as much of a large fixed-function batch as SVGA3D accepts. Returns the
 * number of leading input triangles rendered on the GPU; 0 means the caller
 * should keep all of them on the CPU. A partial return is possible only after
 * earlier batches succeeded, and both colour and depth are brought back to the
 * CPU conventions before returning. */
static int r3d_gpu_triangles(r3d_t *r, const r3d_vertex_t *v, int ntri) {
    static bool warned;
    if (!gpu3d_available() || ntri < R3D_GPU_MIN_TRIS) return 0;
    canvas_t *t = r->target;
    if (!t || !t->px || t->w <= 0 || t->h <= 0 || t->w > 2048 || t->h > 2048) return 0;
    if (r->view.x != 0 || r->view.y != 0 || r->view.w != t->w || r->view.h != t->h) return 0;
    rect_t cl = rect_intersect(r->view, t->clip);
    if (cl.x != r->view.x || cl.y != r->view.y || cl.w != r->view.w || cl.h != r->view.h) return 0;
    if (!r->depth) return 0;
    canvas_t *tex = r->texture;
    if (tex && (!tex->px || tex == t || tex->px == t->px || tex->w <= 0 || tex->h <= 0 || tex->w > 2048 || tex->h > 2048)) return 0;
    int W = t->w, H = t->h;
    bool need_depth = r->depth_test || r->depth_write;
    uint32_t texbytes = tex ? (uint32_t)tex->w * (uint32_t)tex->h * 4u : 0u;
    uint32_t fixed = (uint32_t)W * (uint32_t)H * 4u * (need_depth ? 2u : 1u) + texbytes + 512u;
    if (fixed >= R3D_GPU_STAGING || fixed >= 0x7FFFFFFFu) return 0;
    uint32_t avail = R3D_GPU_STAGING - fixed;
    uint32_t batch = avail / 150u;
    if (batch > R3D_GPU_MAX_BATCH) batch = R3D_GPU_MAX_BATCH;
    if (batch > 21845u) batch = 21845u;                         /* 3 vertices * 16-bit indices */
    if (batch > (uint32_t)ntri) batch = (uint32_t)ntri;
    if (batch < 4u) return 0;
    float *vb = kmalloc((size_t)batch * 3u * 12u * sizeof(float));
    uint16_t *ib = kmalloc((size_t)batch * 3u * sizeof(uint16_t));
    if (!vb || !ib) { kfree(vb); kfree(ib); return 0; }
    for (uint32_t i = 0; i < batch * 3u; i++) ib[i] = (uint16_t)i;
    ensure_r3d_shaders();
    bool blend = r->blend;
    float gmul = (float)r->alpha / 255.0f;
    if (gmul < 0) gmul = 0; if (gmul > 1) gmul = 1;
    mat4 mvp = m4_mul(r->proj, m4_mul(r->view_m, r->model));
    float *gdepth = NULL;
    int handled = 0;
    bool first = true;
    while (handled < ntri) {
        uint32_t btris = MIN(batch, (uint32_t)(ntri - handled));
        int64_t cov = 0;
        uint32_t verts = 0, q = 0;
        while (q < btris) {
            uint32_t g = MIN(4u, btris - q);
            if (g == 4) {
                cv_t cv[12];
                const r3d_vertex_t *src = &v[(size_t)(handled + (int)q) * 3];
#ifdef __x86_64__
                transform4(r, &mvp, src, cv);
                transform4(r, &mvp, src + 4, cv + 4);
                transform4(r, &mvp, src + 8, cv + 8);
#else
                for (int k = 0; k < 12; k++) cv[k] = transform(r, &mvp, src + k);
#endif
                for (int j = 0; j < 4; j++) gpu_put_triangle(&cv[j * 3], vb, &verts, W, H, blend, gmul, &cov);
            } else {
                for (uint32_t j = 0; j < g; j++) {
                    const r3d_vertex_t *src = &v[(size_t)(handled + (int)(q + j)) * 3];
                    cv_t cv[3] = { transform(r, &mvp, src), transform(r, &mvp, src + 1), transform(r, &mvp, src + 2) };
                    gpu_put_triangle(cv, vb, &verts, W, H, blend, gmul, &cov);
                }
            }
            q += g;
        }
        if (first) {
            if (cov * R3D_GPU_COVER_DIV < (int64_t)W * H) { kfree(vb); kfree(ib); return 0; }
            if (need_depth) {
                gdepth = kmalloc(sizeof(float) * (size_t)W * (size_t)H);
                if (!gdepth) { kfree(vb); kfree(ib); return 0; }
                for (int i = 0; i < W * H; i++) {
                    float gz = 1.0f - R3D_GPU_NEAR * r->depth[i];
                    if (gz < 0) gz = 0; else if (gz > 1) gz = 1;
                    gdepth[i] = gz;
                }
            }
            first = false;
        }
        gpu3d_draw_t d;
        memset(&d, 0, sizeof d);
        d.width = (uint32_t)W; d.height = (uint32_t)H;
        d.color_pitch = (uint32_t)t->stride * 4u; d.color = (uint8_t *)t->px; d.bgra = true;
        if (need_depth) { d.depth = gdepth; d.depth_pitch = (uint32_t)W * 4u; }
        d.vertices = vb; d.nvertices = btris * 3u; d.input_slots = 3; d.input_mask = 7;
        d.indices = ib; d.nindices = btris * 3u; d.strip = false;
        d.vx = 0; d.vy = 0; d.vw = (uint32_t)W; d.vh = (uint32_t)H;
        d.minz = 0.0f; d.maxz = 1.0f;
        d.depth_test = need_depth;
        d.depth_write = need_depth && r->depth_write;
        d.depth_func = r->depth_test ? 2u : 8u;                  /* LESS, or ALWAYS for depth-write-only */
        d.cull = r->cull_back ? 3u : 1u;                         /* SVGA3D_CULL_BACK / NONE */
        d.front_ccw = !r->front_cw;
        d.color_mask = 15; d.blend = blend;
        if (blend) {
            d.src_blend = 5; d.dst_blend = 6; d.blend_op = 1;    /* SRCALPHA, INVSRCALPHA, ADD */
            d.src_alpha = 1; d.dst_alpha = 2; d.alpha_op = 1;    /* keep the opaque destination alpha */
        } else {
            d.src_blend = 2; d.dst_blend = 1; d.blend_op = 1;
            d.src_alpha = 2; d.dst_alpha = 1; d.alpha_op = 1;
        }
        int variant = (tex ? 1 : 0) | (blend ? 2 : 0);
        d.vs = (gpu3d_stage_t){ r3d_vs.words, (uint32_t)r3d_vs.nwords, r3d_vs.serial, NULL, 0 };
        d.ps = (gpu3d_stage_t){ r3d_ps[variant].words, (uint32_t)r3d_ps[variant].nwords, r3d_ps[variant].serial, NULL, 0 };
        if (tex) {
            d.ntextures = 1;
            d.texture[0] = (gpu3d_texture_t){ (const uint8_t *)tex->px, (uint32_t)tex->w, (uint32_t)tex->h, (uint32_t)tex->stride * 4u,
                true, r->bilinear, 3, 3, 0 };                    /* clamp to edge, as the software sampler does */
        }
        bool ok = gpu3d_draw(&d);
        if (!ok) {
            if (!warned && gpu3d_available()) {
                warned = true;
                klog("gpu: SVGA3D fixed-function draw rejected; software rasterizer retained");
            }
            if (handled > 0 && gdepth) {
                for (int i = 0; i < W * H; i++) {
                    float gz = gdepth[i], iz;
                    if (gz <= 0.0f) iz = R3D_GPU_DEPTH_SCALE;
                    else if (gz >= 1.0f) iz = 0.0f;
                    else iz = (1.0f - gz) * R3D_GPU_DEPTH_SCALE;
                    r->depth[i] = iz;
                }
            }
            kfree(gdepth); kfree(vb); kfree(ib);
            return handled;
        }
        r->triangles += btris;
        int64_t capped = cov > (int64_t)0x7FFFFFFF ? (int64_t)0x7FFFFFFF : cov;
        r->pixels += (uint32_t)capped;
        handled += (int)btris;
    }
    if (gdepth) {
        for (int i = 0; i < W * H; i++) {
            float gz = gdepth[i], iz;
            if (gz <= 0.0f) iz = R3D_GPU_DEPTH_SCALE;
            else if (gz >= 1.0f) iz = 0.0f;
            else iz = (1.0f - gz) * R3D_GPU_DEPTH_SCALE;
            r->depth[i] = iz;
        }
        kfree(gdepth);
    }
    kfree(vb); kfree(ib);
    return handled;
}

/* ---------------- software rasteriser job ---------------- */
#define R3D_CHUNK_TRIS 512
typedef struct {
    r3d_t *r;
    const rtri_t *list;
    int nlist;
    int ystart, yend;                          /* [ystart, yend) rows covered by this chunk */
    uint32_t pixels[SMP_MAX];
} raster_job_t;

static void raster_job(void *arg, int worker, int nworkers) {
    raster_job_t *J = arg;
    int rows = J->yend - J->ystart;
    int ya = J->ystart + (int)((int64_t)rows * worker / nworkers);
    int yb = J->ystart + (int)((int64_t)rows * (worker + 1) / nworkers);
    uint32_t pix = 0;
    if (ya < yb)
        for (int i = 0; i < J->nlist; i++) raster_rows(J->r, &J->list[i], ya, yb, &pix);
    J->pixels[worker] = pix;
}

/* near-plane clip and screen mapping for one transformed triangle; appends the
 * one or two visible screen triangles to list[]. */
static void add_triangle(r3d_t *r, rect_t cl, const cv_t in[3], rtri_t *list, int *nlist, int64_t *work) {
    bool out_l = true, out_r = true, out_t = true, out_b = true;
    for (int k = 0; k < 3; k++) {
        if (in[k].x >= -in[k].w) out_l = false;
        if (in[k].x <= in[k].w) out_r = false;
        if (in[k].y >= -in[k].w) out_b = false;
        if (in[k].y <= in[k].w) out_t = false;
    }
    if (out_l || out_r || out_t || out_b) return;
    cv_t poly[4]; int n = 0;
    const float NEAR = 0.1f;
    for (int k = 0; k < 3; k++) {
        const cv_t *p = &in[k], *q = &in[(k + 1) % 3];
        bool pin = p->w >= NEAR, qin = q->w >= NEAR;
        if (pin) poly[n++] = *p;
        if (pin != qin && n < 4) poly[n++] = lerp(p, q, (NEAR - p->w) / (q->w - p->w));
    }
    if (n < 3) return;
    sv_t s[4];
    for (int k = 0; k < n; k++) s[k] = to_screen(r, &poly[k]);
    if (setup_triangle(r, cl, &s[0], &s[1], &s[2], &list[*nlist])) {
        *work += (int64_t)(list[*nlist].y1 - list[*nlist].y0 + 1) * (list[*nlist].cx1 - list[*nlist].cx0 + 1);
        (*nlist)++;
    }
    if (n == 4 && setup_triangle(r, cl, &s[0], &s[2], &s[3], &list[*nlist])) {
        *work += (int64_t)(list[*nlist].y1 - list[*nlist].y0 + 1) * (list[*nlist].cx1 - list[*nlist].cx0 + 1);
        (*nlist)++;
    }
}

void r3d_triangles(r3d_t *r, const r3d_vertex_t *v, int count) {
    if (!r || !r->target || !v || count < 3) return;
    int total = count / 3;
    int start_tri = 0;
    if (gpu3d_available()) {
        start_tri = r3d_gpu_triangles(r, v, total);
        if (start_tri >= total) return;
    }
    mat4 mvp = m4_mul(r->proj, m4_mul(r->view_m, r->model));
    rect_t cl = rect_intersect(r->view, r->target->clip);
    rtri_t *list = kmalloc(sizeof(rtri_t) * (2 * R3D_CHUNK_TRIS + 2));
    if (!list) {                                                 /* allocation-free fallback: one triangle at a time */
        for (int t = start_tri; t < total; t++) {
            const r3d_vertex_t *s = &v[(size_t)t * 3];
            cv_t in[3] = { transform(r, &mvp, s), transform(r, &mvp, s + 1), transform(r, &mvp, s + 2) };
            rtri_t one[2]; int nlist = 0; int64_t work = 0;
            add_triangle(r, cl, in, one, &nlist, &work);
            for (int i = 0; i < nlist; i++) {
                uint32_t pix = 0;
                raster_rows(r, &one[i], one[i].y0, one[i].y1 + 1, &pix);
                r->pixels += pix;
            }
        }
        return;
    }
    for (int t0 = start_tri; t0 < total; t0 += R3D_CHUNK_TRIS) {
        int nt = MIN(R3D_CHUNK_TRIS, total - t0);
        int nlist = 0;
        int64_t work = 0;
        int q = 0;
        while (q < nt) {
            if (q + 4 <= nt) {
                cv_t cv[12];
                const r3d_vertex_t *src = &v[(size_t)(t0 + q) * 3];
#ifdef __x86_64__
                transform4(r, &mvp, src, cv);
                transform4(r, &mvp, src + 4, cv + 4);
                transform4(r, &mvp, src + 8, cv + 8);
#else
                for (int k = 0; k < 12; k++) cv[k] = transform(r, &mvp, src + k);
#endif
                for (int j = 0; j < 4; j++) add_triangle(r, cl, &cv[j * 3], list, &nlist, &work);
                q += 4;
            } else {
                const r3d_vertex_t *src = &v[(size_t)(t0 + q) * 3];
                cv_t cv[3] = { transform(r, &mvp, src), transform(r, &mvp, src + 1), transform(r, &mvp, src + 2) };
                add_triangle(r, cl, cv, list, &nlist, &work);
                q++;
            }
        }
        if (nlist) {
            raster_job_t J;
            memset(&J, 0, sizeof J);
            J.r = r; J.list = list; J.nlist = nlist;
            int miny = list[0].y0, maxy = list[0].y1;
            for (int i = 1; i < nlist; i++) {
                if (list[i].y0 < miny) miny = list[i].y0;
                if (list[i].y1 > maxy) maxy = list[i].y1;
            }
            J.ystart = miny; J.yend = maxy + 1;
            if (smp_workers_n > 1 && work >= 32768) {
                int want = (int)(work / 32768);            /* one worker per ~32k pixel-ops */
                if (want < 2) want = 2;
                if (want > smp_workers_n) want = smp_workers_n;
                smp_run_n(raster_job, &J, want);
            } else raster_job(&J, 0, 1);
            for (int k = 0; k < SMP_MAX; k++) r->pixels += J.pixels[k];
        }
    }
    kfree(list);
}
void r3d_quad(r3d_t *r, const r3d_vertex_t q[4]) {
    r3d_vertex_t t[6] = { q[0], q[1], q[2], q[0], q[2], q[3] };
    r3d_triangles(r, t, 6);
}
