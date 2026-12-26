/* Native software composition for window snapshots. Kept independent of the
 * framebuffer/font code so clipping and alpha can also be checked on the host. */
#include "gfx.h"

/* Bilinear filtered scale used by the HD arcade renderers; spatial only, with
 * no temporal/subpixel accumulation so there is no ghosting. */
void blit_scaled_bilinear(canvas_t *dst, rect_t r, canvas_t *src, int alpha) {
    if (!src || !src->px || src->w <= 0 || src->h <= 0 || r.w <= 0 || r.h <= 0 || alpha <= 0) return;
    alpha = MIN(alpha, 255);
    int x0 = MAX(r.x, dst->clip.x), y0 = MAX(r.y, dst->clip.y);
    int x1 = MIN(r.x + r.w, dst->clip.x + dst->clip.w), y1 = MIN(r.y + r.h, dst->clip.y + dst->clip.h);
    if (x1 <= x0 || y1 <= y0) return;
    float sxscale = r.w > 1 ? (float)(src->w - 1) / (float)(r.w - 1) : 0.0f;
    float syscale = r.h > 1 ? (float)(src->h - 1) / (float)(r.h - 1) : 0.0f;
    for (int y = y0; y < y1; y++) {
        float sy = (float)(y - r.y) * syscale;
        int sy0 = (int)sy; if (sy0 < 0) sy0 = 0; if (sy0 > src->h - 1) sy0 = src->h - 1;
        int sy1 = sy0 + 1; if (sy1 > src->h - 1) sy1 = src->h - 1;
        float fy = sy - sy0; if (fy < 0) fy = 0; if (fy > 1) fy = 1;
        const uint32_t *s0 = src->px + (size_t)sy0 * src->stride;
        const uint32_t *s1 = src->px + (size_t)sy1 * src->stride;
        uint32_t *d = dst->px + y * dst->stride;
        for (int x = x0; x < x1; x++) {
            if (dst->clip_rgn && dst->clip_rgn_n > 0 && !canvas_in_clip(dst, x, y)) continue;
            float sx = (float)(x - r.x) * sxscale;
            int sx0 = (int)sx; if (sx0 < 0) sx0 = 0; if (sx0 > src->w - 1) sx0 = src->w - 1;
            int sx1 = sx0 + 1; if (sx1 > src->w - 1) sx1 = src->w - 1;
            float fx = sx - sx0; if (fx < 0) fx = 0; if (fx > 1) fx = 1;
            uint32_t c00 = s0[sx0], c10 = s0[sx1], c01 = s1[sx0], c11 = s1[sx1];
            float w00 = (1 - fx) * (1 - fy), w10 = fx * (1 - fy), w01 = (1 - fx) * fy, w11 = fx * fy;
            int cr = (int)(C_R(c00) * w00 + C_R(c10) * w10 + C_R(c01) * w01 + C_R(c11) * w11 + .5f);
            int cg = (int)(C_G(c00) * w00 + C_G(c10) * w10 + C_G(c01) * w01 + C_G(c11) * w11 + .5f);
            int cb = (int)(C_B(c00) * w00 + C_B(c10) * w10 + C_B(c01) * w01 + C_B(c11) * w11 + .5f);
            int ca = (int)((C_A(c00) * w00 + C_A(c10) * w10 + C_A(c01) * w01 + C_A(c11) * w11) + .5f);
            int a = MIN(255, ca) * alpha / 255;
            if (a >= 255) d[x] = RGB(cr, cg, cb);
            else if (a > 0) {
                uint32_t old = d[x];
                d[x] = RGB((cr * a + C_R(old) * (255 - a)) / 255, (cg * a + C_G(old) * (255 - a)) / 255,
                           (cb * a + C_B(old) * (255 - a)) / 255);
            }
        }
    }
}
void blit_scaled_alpha(canvas_t *dst, rect_t r, canvas_t *src, int alpha) {
    if (!src || !src->px || src->w <= 0 || src->h <= 0 || r.w <= 0 || r.h <= 0 || alpha <= 0) return;
    alpha = MIN(alpha, 255);
    int x0 = MAX(r.x, dst->clip.x), y0 = MAX(r.y, dst->clip.y);
    int x1 = MIN(r.x + r.w, dst->clip.x + dst->clip.w), y1 = MIN(r.y + r.h, dst->clip.y + dst->clip.h);
    if (x1 <= x0 || y1 <= y0) return;
    /* Quotient/remainder stepping is exact even after left-edge clipping.
     * Rounded fixed-point steps can sample the wrong column at integer edges. */
    int step = src->w / r.w, rem = src->w % r.w;
    int64_t first = (int64_t)(x0 - r.x) * src->w;
    int sx0 = (int)(first / r.w), error0 = (int)(first % r.w);
    for (int y = y0; y < y1; y++) {
        const uint32_t *s = src->px + (int)((int64_t)(y - r.y) * src->h / r.h) * src->stride;
        uint32_t *d = dst->px + y * dst->stride;
        int sx = sx0, error = error0;
        for (int x = x0; x < x1; x++) {
            if (dst->clip_rgn && dst->clip_rgn_n > 0 && !canvas_in_clip(dst, x, y)) continue;
            uint32_t col = s[sx];
            sx += step; error += rem;
            if (error >= r.w) { sx++; error -= r.w; }
            int a = (C_A(col) * alpha + 127) / 255;
            if (a >= 255) d[x] = col;
            else if (a) {
                uint32_t rb = ((col & 0xFF00FF) * a + (d[x] & 0xFF00FF) * (255 - a)) >> 8;
                uint32_t g = ((col & 0x00FF00) * a + (d[x] & 0x00FF00) * (255 - a)) >> 8;
                d[x] = 0xFF000000u | (rb & 0xFF00FF) | (g & 0x00FF00);
            }
        }
    }
}
