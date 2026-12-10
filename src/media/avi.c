/* Native uncompressed AVI playback (24/32-bit DIB + PCM 8/16-bit).
 * Movie Maker exports this format directly; common uncompressed captures work
 * too. Streams and chunks are bounds-checked before being indexed. */
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include "mediadec.h"

static uint16_t r16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t r32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t *index_append(uint32_t **a, uint32_t **b, uint32_t *n, uint32_t *cap, uint32_t off, uint32_t size) {
    if (*n == *cap) {
        uint32_t nc = *cap ? *cap * 2 : 32;
        uint32_t *na = realloc(*a, (size_t)nc * 4), *nb;
        if (!na) return NULL;
        *a = na; nb = realloc(*b, (size_t)nc * 4);
        if (!nb) return NULL;
        *b = nb; *cap = nc;
    }
    (*a)[*n] = off; (*b)[*n] = size; (*n)++;
    return *a;
}

typedef struct {
    const uint8_t *d; uint32_t n;
    uint32_t *off, *size, count, cap, cur, pos;
    int rate, channels, bits;
    uint32_t silent;
    int16_t last[2]; bool have_last;
} avi_audio_t;

static int avi_parse(const uint8_t *d, uint32_t n, uint32_t *movi, uint32_t *movi_end,
                     int *vw, int *vh, int *bpp, int *arate, int *ach, int *abits, float *fps) {
    if (!d || n < 12 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "AVI ", 4)) return 0;
    *movi = *movi_end = 0; *vw = *vh = *bpp = *arate = *ach = *abits = 0; *fps = 0;
    for (uint32_t p = 12; p + 12 <= n;) {
        uint32_t sz = r32(d + p + 4);
        if (sz > n - p - 8) return 0;
        if (!memcmp(d + p, "LIST", 4) && sz >= 4 && !memcmp(d + p + 8, "movi", 4)) { *movi = p + 12; *movi_end = p + 8 + sz; }
        p += 8 + sz + (sz & 1u);
    }
    /* Headers are small and never nested more than a handful of LIST levels.
     * A signature scan also accepts harmless JUNK padding and writer variants. */
    for (uint32_t p = 12; p + 48 <= n; p++) {
        if (!memcmp(d + p, "strf", 4)) {
            uint32_t sz = r32(d + p + 4), at = p + 8;
            if (sz > n - at) continue;
            if (sz >= 40 && r32(d + at) == 40 && r16(d + at + 12) == 1) {
                *vw = (int)r32(d + at + 4); *vh = (int)r32(d + at + 8); *bpp = r16(d + at + 14);
            } else if (sz >= 16 && r16(d + at) == 1) {
                *ach = r16(d + at + 2); *arate = (int)r32(d + at + 4); *abits = r16(d + at + 14);
            }
        } else if (!memcmp(d + p, "vids", 4)) {
            uint32_t scale = r32(d + p + 20), rate = r32(d + p + 24);
            if (scale && rate) *fps = (float)rate / (float)scale;
        }
    }
    return *movi && *movi_end >= *movi && *movi_end <= n;
}

mfmt_t *avi_open(const uint8_t *d, uint32_t n, mdec_info_t *info, char *err, int errcap) {
    uint32_t movi, mend; int w, h, bpp, rate, ch, bits; float fps;
    if (!avi_parse(d, n, &movi, &mend, &w, &h, &bpp, &rate, &ch, &bits, &fps)) {
        snprintf(err, errcap, "not a valid RIFF AVI file"); return NULL;
    }
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || (bpp != 24 && bpp != 32)) {
        snprintf(err, errcap, "this AVI codec is not uncompressed 24/32-bit DIB video"); return NULL;
    }
    avi_audio_t *f = calloc(1, sizeof *f); if (!f) return NULL;
    f->d = d; f->n = n; f->rate = rate; f->channels = ch; f->bits = bits;
    for (uint32_t p = movi; p + 8 <= mend;) {
        uint32_t sz = r32(d + p + 4), at = p + 8;
        if (sz > mend - at) { free(f); snprintf(err, errcap, "damaged AVI chunk table"); return NULL; }
        /* Accept the stream number used by two-stream AVI writers. */
        if (d[p + 1] == '1' && d[p + 2] == 'w' && d[p + 3] == 'b' && ch && bits)
            if (!index_append(&f->off, &f->size, &f->count, &f->cap, at, sz)) { free(f->off); free(f->size); free(f); return NULL; }
        p = at + sz + (sz & 1u);
    }
    info->video = 1; info->width = w; info->height = h; info->fps = fps > 0 ? fps : 25;
    info->rate = rate >= 4000 && rate <= 192000 && (ch == 1 || ch == 2) && (bits == 8 || bits == 16) ? rate : 44100;
    info->channels = 2;
    uint32_t nv = 0;
    for (uint32_t p = movi; p + 8 <= mend;) {
        uint32_t sz = r32(d + p + 4), at = p + 8;
        if (d[p] == '0' && d[p + 1] == '0' && d[p + 2] == 'd' && (d[p + 3] == 'b' || d[p + 3] == 'c')) nv++;
        p = at + sz + (sz & 1u);
    }
    info->ms = (uint32_t)((double)nv * 1000.0 / info->fps);
    if (!f->count) f->silent = (uint32_t)((uint64_t)info->ms * info->rate / 1000);
    if (info->rate != rate) f->count = 0;
    info->kbps = info->ms ? (int)((uint64_t)n * 8 / info->ms) : 0;
    snprintf(info->format, sizeof info->format, "%s%s", "AVI (uncompressed DIB", f->count ? " + PCM)" : ")");
    return (mfmt_t *)f;
}

int avi_read(mfmt_t *h, int16_t *pcm, int max) {
    avi_audio_t *f = (avi_audio_t *)h;
    if (f->silent) {
        int n = f->silent < (uint32_t)max ? (int)f->silent : max;
        memset(pcm, 0, (size_t)n * 4); f->silent -= (uint32_t)n; return n;
    }
    int out = 0;
    while (out < max && f->cur < f->count) {
        uint32_t off = f->off[f->cur], left = f->size[f->cur] - f->pos;
        if (!left) { f->cur++; f->pos = 0; continue; }
        int block = f->channels * (f->bits / 8);
        uint32_t frames_left = left / (uint32_t)block;
        int take = (int)((uint32_t)(max - out) < frames_left ? (uint32_t)(max - out) : frames_left);
        for (int i = 0; i < take; i++) {
            const uint8_t *s = f->d + off + f->pos + (uint32_t)i * block;
            for (int c = 0; c < 2; c++) {
                const uint8_t *q = s + (f->channels == 2 ? c : 0) * (f->bits / 8);
                int16_t v = f->bits == 8 ? (int16_t)(((int)*q - 128) << 8) : (int16_t)r16(q);
                pcm[(out + i) * 2 + c] = v;
            }
        }
        f->pos += (uint32_t)take * block; out += take;
    }
    return out;
}
void avi_close(mfmt_t *h) {
    avi_audio_t *f = (avi_audio_t *)h; if (!f) return;
    free(f->off); free(f->size); free(f);
}

/* ---------------- DIB pictures ---------------- */
typedef struct {
    const uint8_t *d; uint32_t n;
    uint32_t *off, *size, count, cap;
    int w, h, bpp; float fps; double shown;
} avi_video_t;
void *avi_video_open(const uint8_t *d, uint32_t n, int *w, int *h, float *fps) {
    uint32_t movi, mend; int bpp, ar, ac, ab; float parsed_fps = 0;
    if (!avi_parse(d, n, &movi, &mend, w, h, &bpp, &ar, &ac, &ab, &parsed_fps)) return NULL;
    if (fps) *fps = parsed_fps;
    if (*w <= 0 || *h <= 0 || (bpp != 24 && bpp != 32) || (size_t)*w * *h > 16777216) return NULL;
    avi_video_t *v = calloc(1, sizeof *v); if (!v) return NULL;
    v->d = d; v->n = n; v->w = *w; v->h = *h; v->bpp = bpp; v->fps = *fps > 0 ? *fps : 25; v->shown = -1;
    for (uint32_t p = movi; p + 8 <= mend;) {
        uint32_t sz = r32(d + p + 4), at = p + 8;
        if (sz > mend - at) { free(v->off); free(v->size); free(v); return NULL; }
        if (d[p] == '0' && d[p + 1] == '0' && d[p + 2] == 'd' && (d[p + 3] == 'b' || d[p + 3] == 'c'))
            if (!index_append(&v->off, &v->size, &v->count, &v->cap, at, sz)) { free(v->off); free(v->size); free(v); return NULL; }
        p = at + sz + (sz & 1u);
    }
    if (!v->count) { free(v->off); free(v->size); free(v); return NULL; }
    *fps = v->fps;
    return v;
}
int avi_video_frame(void *h, double t, uint32_t *px, int stride) {
    avi_video_t *v = h;
    int frame = (int)(t * v->fps); if (frame < 0) frame = 0;
    if ((uint32_t)frame >= v->count) frame = (int)v->count - 1;
    if (v->shown == (double)frame) return 0;
    uint32_t off = v->off[frame], sz = v->size[frame], row = ((uint32_t)v->w * (v->bpp / 8) + 3) & ~3u;
    if (off > v->n || sz > v->n - off || (uint64_t)row * v->h > sz || stride < v->w) return 0;
    const uint8_t *s = v->d + off;
    for (int y = 0; y < v->h; y++) {
        const uint8_t *line = s + (size_t)(v->h - 1 - y) * row;
        for (int x = 0; x < v->w; x++) {
            const uint8_t *q = line + x * (v->bpp / 8);
            px[(size_t)y * stride + x] = 0xFF000000u | (uint32_t)q[2] << 16 | (uint32_t)q[1] << 8 | q[0];
        }
    }
    v->shown = frame; return 1;
}
void avi_video_close(void *h) {
    avi_video_t *v = h; if (!v) return;
    free(v->off); free(v->size); free(v);
}
