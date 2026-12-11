/* Project model, timeline, media IO and output for WRLD Movie Maker.
 * The project owns every asset, canvas, sound, clip and keyframe in it.  In
 * particular, the add_canvas/add_sound functions take ownership on success.
 * Project files are deliberately plain text; embedded media is hexadecimal so
 * that generated and imported in-memory assets also survive a round trip. */
#include "wmm.h"

#include <limits.h>
#include <stdarg.h>
#ifndef SIZE_MAX
#define SIZE_MAX ((size_t)-1)
#endif
#ifndef INT32_MAX
#define INT32_MAX 2147483647
#define INT32_MIN (-2147483647 - 1)
#endif
#ifndef UINT32_MAX
#define UINT32_MAX 4294967295u
#endif

#define WMM_MAX_PIXELS (16u * 1024u * 1024u)
#define WMM_MAX_DIMENSION 16384
#define WMM_DEFAULT_IMAGE_MS 5000

const char *const wmm_exp_names[WMM_EXP_COUNT] = {
    "Uncompressed AVI (video + PCM audio)", "PCM WAV (audio)", "Animated GIF (256 colours)",
    "Current frame as PNG", "MP4 (H.264 video + PCM audio)", "WMV / ASF (encoder unavailable)",
    "MKV (uncompressed video + PCM audio)", "MP3 audio (192 kbps)", "Ogg Vorbis audio (VBR)"
};
const char *const wmm_exp_exts[WMM_EXP_COUNT] = {
    "avi", "wav", "gif", "png", "mp4", "wmv", "mkv", "mp3", "ogg"
};

static void wmm_set_err(char *err, int cap, const char *s) {
    if (err && cap > 0) snprintf(err, (size_t)cap, "%s", s ? s : "");
}

static bool wmm_size_mul(size_t a, size_t b, size_t *out) {
    if (a && b > SIZE_MAX / a) return false;
    *out = a * b;
    return true;
}

static bool wmm_pixels_ok(int w, int h) {
    return w > 0 && h > 0 && w <= WMM_MAX_DIMENSION && h <= WMM_MAX_DIMENSION &&
           (uint64_t)(unsigned)w * (unsigned)h <= WMM_MAX_PIXELS;
}

/* ---------------- Lifetime and dynamically-sized arrays ---------------- */

static bool wmm_grow(void **data, int *cap, int need, size_t elem) {
    int nc;
    void *np;
    size_t bytes;
    if (need <= *cap) return true;
    if (need < 0 || (size_t)need > SIZE_MAX / elem) return false;
    nc = *cap > 0 ? *cap : 4;
    while (nc < need) {
        if (nc > INT_MAX / 2) { nc = need; break; }
        nc *= 2;
    }
    if (!wmm_size_mul((size_t)nc, elem, &bytes)) return false;
    np = krealloc(*data, bytes);
    if (!np) return false;
    memset((uint8_t *)np + (size_t)*cap * elem, 0, (size_t)(nc - *cap) * elem);
    *data = np;
    *cap = nc;
    return true;
}

static void wmm_clip_clear(wmm_clip_t *c) {
    int i;
    if (!c) return;
    kfree(c->pc_kfs);
    for (i = 0; i < c->nfx; i++) kfree(c->fx[i].kfs);
    kfree(c->fx);
    memset(c, 0, sizeof *c);
}

static void wmm_track_clear(wmm_track_t *t) {
    int i;
    if (!t) return;
    for (i = 0; i < t->nclips; i++) wmm_clip_clear(&t->clips[i]);
    kfree(t->clips);
    memset(t, 0, sizeof *t);
}

static void wmm_sound_dispose(sound_t *s) {
    if (!s) return;
#ifdef WMM_HOST_TEST
    kfree(s->pcm);
    kfree(s);
#else
    sound_free(s);
#endif
}

static void wmm_asset_clear(wmm_asset_t *a) {
    if (!a) return;
    canvas_free(a->img);
    wmm_sound_dispose(a->snd);
    kfree(a->raw_vid);
    kfree(a->avi_offsets);
    kfree(a->avi_sizes);
#ifndef WMM_HOST_TEST
    if (a->mvid) mvid_close(a->mvid);
#endif
    memset(a, 0, sizeof *a);
}

static void wmm_proj_basics(wmm_proj_t *p, int audio_hz) {
    memset(p, 0, sizeof *p);
    strlcpy(p->name, "Untitled Movie", sizeof p->name);
    p->width = 640;
    p->height = 360;
    p->fps = 30;
    p->audio_hz = audio_hz >= 4000 && audio_hz <= 192000 ? audio_hz : 44100;
    p->next_id = 1;
    p->next_group_id = 1;
}

void wmm_proj_init(wmm_proj_t *p, int audio_hz) {
    if (!p) return;
    wmm_proj_basics(p, audio_hz);
    /* Allocation failure is represented by an empty, still valid project. */
    wmm_track_add(p, WMM_TRACK_VIDEO, "Video 1");
    wmm_track_add(p, WMM_TRACK_AUDIO, "Audio 1");
}

void wmm_proj_free(wmm_proj_t *p) {
    int i;
    if (!p) return;
    for (i = 0; i < p->ntracks; i++) wmm_track_clear(&p->tracks[i]);
    for (i = 0; i < p->nassets; i++) wmm_asset_clear(&p->assets[i]);
    kfree(p->tracks);
    kfree(p->assets);
    wmm_scratch_free(&p->scratch);
    memset(p, 0, sizeof *p);
}

void wmm_proj_reset_default(wmm_proj_t *p) {
    int rate;
    if (!p) return;
    rate = p->audio_hz;
    wmm_proj_free(p);
    wmm_proj_init(p, rate);
}

int wmm_track_add(wmm_proj_t *p, int kind, const char *name) {
    wmm_track_t *t;
    int n;
    if (!p || (kind != WMM_TRACK_VIDEO && kind != WMM_TRACK_AUDIO) || p->ntracks == INT_MAX) return -1;
    if (p->next_id <= 0 || p->next_id == INT_MAX) return -1;
    if (!wmm_grow((void **)&p->tracks, &p->cap_tracks, p->ntracks + 1, sizeof *p->tracks)) return -1;
    n = p->ntracks++;
    t = &p->tracks[n];
    memset(t, 0, sizeof *t);
    t->id = p->next_id++;
    t->kind = kind;
    t->blend = WMM_BLEND_NORMAL;
    t->opacity = 255;
    t->volume = 100;
    if (name && *name) strlcpy(t->name, name, sizeof t->name);
    else snprintf(t->name, sizeof t->name, "%s %d", kind == WMM_TRACK_VIDEO ? "Video" : "Audio",
                  wmm_track_count_kind(p, kind));
    return n;
}

bool wmm_track_remove(wmm_proj_t *p, int track_idx) {
    if (!p || track_idx < 0 || track_idx >= p->ntracks) return false;
    wmm_track_clear(&p->tracks[track_idx]);
    if (track_idx + 1 < p->ntracks)
        memmove(&p->tracks[track_idx], &p->tracks[track_idx + 1],
                (size_t)(p->ntracks - track_idx - 1) * sizeof *p->tracks);
    p->ntracks--;
    memset(&p->tracks[p->ntracks], 0, sizeof *p->tracks);
    return true;
}

int wmm_track_count_kind(const wmm_proj_t *p, int kind) {
    int i, n = 0;
    if (!p) return 0;
    for (i = 0; i < p->ntracks; i++) if (p->tracks[i].kind == kind) n++;
    return n;
}

wmm_clip_t *wmm_clip_add(wmm_proj_t *p, int track_idx, int kind, const char *name,
                         int32_t start_ms, int32_t dur_ms) {
    wmm_track_t *t;
    wmm_clip_t *c;
    if (!p || track_idx < 0 || track_idx >= p->ntracks || kind < WMM_CLIP_MEDIA ||
        kind > WMM_CLIP_TEXT || start_ms < 0 || dur_ms <= 0 ||
        (int64_t)start_ms + dur_ms > INT32_MAX || p->next_id <= 0 || p->next_id == INT_MAX) return NULL;
    t = &p->tracks[track_idx];
    if (t->nclips == INT_MAX || !wmm_grow((void **)&t->clips, &t->cap_clips, t->nclips + 1, sizeof *t->clips)) return NULL;
    c = &t->clips[t->nclips++];
    memset(c, 0, sizeof *c);
    c->id = p->next_id++;
    c->kind = kind;
    c->start_ms = start_ms;
    c->duration_ms = dur_ms;
    c->gen_kind = WMM_GEN_GRADIENT;
    c->gen_col1 = RGB(32, 64, 160);
    c->gen_col2 = RGB(8, 8, 24);
    c->gen_speed = 250;
    c->blend = WMM_BLEND_NORMAL;
    c->opacity = 255;
    c->volume = 100;
    c->tr_color = RGB(0, 0, 0);
    c->text.anim = WMM_TANIM_NONE;
    c->text.font_size = 32;
    c->text.align = 1;
    c->text.pos_y = 500;
    c->text.color1 = RGB(255, 255, 255);
    c->text.color2 = RGB(220, 230, 255);
    c->text.outline_col = RGB(0, 0, 0);
    c->text.inner_shadow_col = RGB(0, 0, 0);
    c->text.inner_glow_col = RGB(255, 255, 255);
    c->text.outer_glow_col = RGB(255, 255, 255);
    c->text.outer_shadow_col = RGB(0, 0, 0);
    c->text.bg_bar_col = RGBA(0, 0, 0, 160);
    if (name && *name) strlcpy(c->name, name, sizeof c->name);
    else strlcpy(c->name, kind == WMM_CLIP_TEXT ? "Text" : kind == WMM_CLIP_GENERATOR ? "Generated Media" : "Media Clip", sizeof c->name);
    return c;
}

bool wmm_clip_remove(wmm_proj_t *p, int track_idx, int clip_idx) {
    wmm_track_t *t;
    if (!p || track_idx < 0 || track_idx >= p->ntracks) return false;
    t = &p->tracks[track_idx];
    if (clip_idx < 0 || clip_idx >= t->nclips) return false;
    wmm_clip_clear(&t->clips[clip_idx]);
    if (clip_idx + 1 < t->nclips)
        memmove(&t->clips[clip_idx], &t->clips[clip_idx + 1],
                (size_t)(t->nclips - clip_idx - 1) * sizeof *t->clips);
    t->nclips--;
    memset(&t->clips[t->nclips], 0, sizeof *t->clips);
    return true;
}

wmm_clip_t *wmm_clip_find(wmm_proj_t *p, int clip_id, int *out_ti, int *out_ci) {
    int ti, ci;
    if (out_ti) *out_ti = -1;
    if (out_ci) *out_ci = -1;
    if (!p || clip_id <= 0) return NULL;
    for (ti = 0; ti < p->ntracks; ti++) for (ci = 0; ci < p->tracks[ti].nclips; ci++) {
        if (p->tracks[ti].clips[ci].id == clip_id) {
            if (out_ti) *out_ti = ti;
            if (out_ci) *out_ci = ci;
            return &p->tracks[ti].clips[ci];
        }
    }
    return NULL;
}

static bool wmm_clip_copy_deep(wmm_clip_t *dst, const wmm_clip_t *src) {
    int i;
    *dst = *src;
    dst->pc_kfs = NULL;
    dst->npc_kfs = dst->cap_pc_kfs = 0;
    dst->fx = NULL;
    dst->nfx = dst->cap_fx = 0;
    if (src->npc_kfs > 0) {
        size_t bytes;
        if (!wmm_size_mul((size_t)src->npc_kfs, sizeof *src->pc_kfs, &bytes)) return false;
        dst->pc_kfs = (wmm_pc_kf_t *)kmalloc(bytes);
        if (!dst->pc_kfs) return false;
        memcpy(dst->pc_kfs, src->pc_kfs, bytes);
        dst->npc_kfs = dst->cap_pc_kfs = src->npc_kfs;
    }
    if (src->nfx > 0) {
        if (!wmm_grow((void **)&dst->fx, &dst->cap_fx, src->nfx, sizeof *dst->fx)) { wmm_clip_clear(dst); return false; }
        dst->nfx = src->nfx;
        for (i = 0; i < src->nfx; i++) {
            dst->fx[i] = src->fx[i];
            dst->fx[i].kfs = NULL;
            dst->fx[i].nkfs = dst->fx[i].cap_kfs = 0;
            if (src->fx[i].nkfs > 0) {
                size_t bytes = (size_t)src->fx[i].nkfs * sizeof *src->fx[i].kfs;
                dst->fx[i].kfs = (wmm_fx_kf_t *)kmalloc(bytes);
                if (!dst->fx[i].kfs) { wmm_clip_clear(dst); return false; }
                memcpy(dst->fx[i].kfs, src->fx[i].kfs, bytes);
                dst->fx[i].nkfs = dst->fx[i].cap_kfs = src->fx[i].nkfs;
            }
        }
    }
    return true;
}

bool wmm_clip_split(wmm_proj_t *p, int track_idx, int clip_idx, int32_t split_ms) {
    wmm_track_t *t;
    wmm_clip_t right, *left;
    int32_t old_dur, local;
    int i, nr;
    if (!p || track_idx < 0 || track_idx >= p->ntracks) return false;
    t = &p->tracks[track_idx];
    if (clip_idx < 0 || clip_idx >= t->nclips) return false;
    left = &t->clips[clip_idx];
    local = split_ms - left->start_ms;
    if (local <= 0 || local >= left->duration_ms || p->next_id <= 0 || p->next_id == INT_MAX) return false;
    memset(&right, 0, sizeof right);
    if (!wmm_clip_copy_deep(&right, left)) return false;
    if (!wmm_grow((void **)&t->clips, &t->cap_clips, t->nclips + 1, sizeof *t->clips)) {
        wmm_clip_clear(&right);
        return false;
    }
    left = &t->clips[clip_idx]; /* grow may have moved the array */
    old_dur = left->duration_ms;
    right.id = p->next_id++;
    right.start_ms = split_ms;
    right.duration_ms = old_dur - local;
    if (right.kind == WMM_CLIP_MEDIA) right.trim_in_ms = left->trim_in_ms + local;
    right.tr_in = WMM_TR_NONE;
    right.tr_in_ms = 0;
    left->tr_out = WMM_TR_NONE;
    left->tr_out_ms = 0;
    left->duration_ms = local;
    nr = 0;
    for (i = 0; i < right.npc_kfs; i++) {
        if (right.pc_kfs[i].time_ms >= local) {
            right.pc_kfs[nr] = right.pc_kfs[i];
            right.pc_kfs[nr++].time_ms -= local;
        }
    }
    right.npc_kfs = nr;
    /* Both sides own independent copies.  The old source values in left are
     * compacted in place; right's values were already shifted above. */
    {
        int old_n = right.cap_pc_kfs;
        int nleft = 0;
        for (i = 0; i < old_n; i++) {
            wmm_pc_kf_t k = left->pc_kfs[i];
            if (k.time_ms <= local) left->pc_kfs[nleft++] = k;
        }
        left->npc_kfs = nleft;
    }
    for (i = 0; i < right.nfx; i++) {
        int j, nl = 0;
        wmm_fx_inst_t *lf = &left->fx[i];
        wmm_fx_inst_t *rf = &right.fx[i];
        int old_n = lf->nkfs;
        nr = 0;
        for (j = 0; j < old_n; j++) {
            wmm_fx_kf_t k = lf->kfs[j];
            if (k.time_ms <= local) lf->kfs[nl++] = k;
            if (k.time_ms >= local) {
                k.time_ms -= local;
                rf->kfs[nr++] = k;
            }
        }
        lf->nkfs = nl;
        rf->nkfs = nr;
    }
    memmove(&t->clips[clip_idx + 2], &t->clips[clip_idx + 1],
            (size_t)(t->nclips - clip_idx - 1) * sizeof *t->clips);
    t->clips[clip_idx + 1] = right;
    t->nclips++;
    return true;
}

bool wmm_clip_move_track(wmm_proj_t *p, int from_ti, int ci, int to_ti) {
    wmm_track_t *a, *b;
    wmm_clip_t moving;
    if (!p || from_ti < 0 || from_ti >= p->ntracks || to_ti < 0 || to_ti >= p->ntracks) return false;
    if (from_ti == to_ti) return ci >= 0 && ci < p->tracks[from_ti].nclips;
    a = &p->tracks[from_ti];
    b = &p->tracks[to_ti];
    if (ci < 0 || ci >= a->nclips || a->kind != b->kind) return false;
    if (!wmm_grow((void **)&b->clips, &b->cap_clips, b->nclips + 1, sizeof *b->clips)) return false;
    a = &p->tracks[from_ti];
    b = &p->tracks[to_ti];
    moving = a->clips[ci];
    memset(&a->clips[ci], 0, sizeof a->clips[ci]);
    if (ci + 1 < a->nclips)
        memmove(&a->clips[ci], &a->clips[ci + 1], (size_t)(a->nclips - ci - 1) * sizeof *a->clips);
    a->nclips--;
    memset(&a->clips[a->nclips], 0, sizeof *a->clips);
    b->clips[b->nclips++] = moving;
    return true;
}

bool wmm_clip_separate_audio(wmm_proj_t *p, int track_idx, int clip_idx, int *out_audio_track, int *out_audio_clip) {
    wmm_clip_t *c, *a;
    wmm_asset_t *asset;
    int id, ti, ci, group;
    int32_t start, dur, trim;
    int volume, pan;
    char name[80];
    if (out_audio_track) *out_audio_track = -1;
    if (out_audio_clip) *out_audio_clip = -1;
    if (!p || track_idx < 0 || track_idx >= p->ntracks) return false;
    if (clip_idx < 0 || clip_idx >= p->tracks[track_idx].nclips) return false;
    c = &p->tracks[track_idx].clips[clip_idx];
    if (c->kind != WMM_CLIP_MEDIA || c->audio_muted) return false;
    asset = wmm_asset_find(p, c->asset_id);
    if (!asset || asset->kind != WMM_ASSET_VIDEO || !asset->snd) return false;
    id = c->id;
    group = c->group_id;
    start = c->start_ms; dur = c->duration_ms; trim = c->trim_in_ms;
    volume = c->volume; pan = c->pan;
    strlcpy(name, c->name, sizeof name);
    ti = wmm_track_add(p, WMM_TRACK_AUDIO, NULL);
    if (ti < 0) return false;
    a = wmm_clip_add(p, ti, WMM_CLIP_MEDIA, name, start, dur);
    if (!a) { wmm_track_remove(p, ti); return false; }
    a->asset_id = asset->id;
    a->trim_in_ms = trim;
    a->volume = volume;
    a->pan = pan;
    if (!group) {
        if (p->next_group_id <= 0 || p->next_group_id == INT_MAX) {
            wmm_clip_remove(p, ti, p->tracks[ti].nclips - 1);
            wmm_track_remove(p, ti);
            return false;
        }
        group = p->next_group_id++;
    }
    a->group_id = group;
    c = wmm_clip_find(p, id, NULL, NULL);
    if (!c) { /* impossible unless the project was corrupt; roll back safely */
        wmm_clip_remove(p, ti, p->tracks[ti].nclips - 1);
        wmm_track_remove(p, ti);
        return false;
    }
    c->group_id = group;
    c->audio_muted = true;
    ci = p->tracks[ti].nclips - 1;
    if (out_audio_track) *out_audio_track = ti;
    if (out_audio_clip) *out_audio_clip = ci;
    return true;
}

wmm_clip_t *wmm_clip_duplicate(wmm_proj_t *p, int track_idx, int clip_idx) {
    wmm_track_t *t;
    wmm_clip_t copy;
    int64_t next_start;
    if (!p || track_idx < 0 || track_idx >= p->ntracks || p->next_id <= 0 || p->next_id == INT_MAX) return NULL;
    t = &p->tracks[track_idx];
    if (clip_idx < 0 || clip_idx >= t->nclips || t->nclips == INT_MAX) return NULL;
    next_start = (int64_t)t->clips[clip_idx].start_ms + t->clips[clip_idx].duration_ms;
    if (next_start < 0 || next_start + t->clips[clip_idx].duration_ms > INT32_MAX) return NULL;
    if (!wmm_clip_copy_deep(&copy, &t->clips[clip_idx])) return NULL;
    if (!wmm_grow((void **)&t->clips, &t->cap_clips, t->nclips + 1, sizeof *t->clips)) {
        wmm_clip_clear(&copy);
        return NULL;
    }
    copy.id = p->next_id++;
    copy.group_id = 0;
    copy.start_ms = (int32_t)next_start;
    t->clips[t->nclips] = copy;
    return &t->clips[t->nclips++];
}

/* ---------------- Keyframes and effects ---------------- */

bool wmm_clip_add_pc_kf(wmm_clip_t *c, int32_t time_ms, int32_t x, int32_t y, int32_t zoom, int32_t rot_deg) {
    int i, at;
    wmm_pc_kf_t k;
    if (!c || time_ms < 0 || (c->duration_ms > 0 && time_ms > c->duration_ms) || zoom <= 0) return false;
    k.time_ms = time_ms;
    k.x = CLAMP(x, -1000, 1000); k.y = CLAMP(y, -1000, 1000);
    k.zoom = MIN(zoom, 10000); k.rot_deg = CLAMP(rot_deg, -3600, 3600);
    for (i = 0; i < c->npc_kfs; i++) if (c->pc_kfs[i].time_ms == time_ms) { c->pc_kfs[i] = k; return true; }
    if (!wmm_grow((void **)&c->pc_kfs, &c->cap_pc_kfs, c->npc_kfs + 1, sizeof *c->pc_kfs)) return false;
    at = c->npc_kfs;
    while (at > 0 && c->pc_kfs[at - 1].time_ms > time_ms) {
        c->pc_kfs[at] = c->pc_kfs[at - 1];
        at--;
    }
    c->pc_kfs[at] = k;
    c->npc_kfs++;
    return true;
}

bool wmm_clip_del_pc_kf(wmm_clip_t *c, int kf_idx) {
    if (!c || kf_idx < 0 || kf_idx >= c->npc_kfs) return false;
    if (kf_idx + 1 < c->npc_kfs) memmove(&c->pc_kfs[kf_idx], &c->pc_kfs[kf_idx + 1], (size_t)(c->npc_kfs - kf_idx - 1) * sizeof *c->pc_kfs);
    c->npc_kfs--;
    return true;
}

wmm_fx_inst_t *wmm_clip_add_fx(wmm_clip_t *c, int fx_kind) {
    wmm_fx_inst_t *f;
    if (!c || fx_kind < 0 || fx_kind >= WMM_FX_COUNT) return NULL;
    if (!wmm_grow((void **)&c->fx, &c->cap_fx, c->nfx + 1, sizeof *c->fx)) return NULL;
    f = &c->fx[c->nfx++];
    memset(f, 0, sizeof *f);
    f->kind = fx_kind;
    f->enabled = true;
    wmm_fx_defaults(fx_kind, &f->p1, &f->p2, &f->p3, &f->color);
    return f;
}

bool wmm_clip_del_fx(wmm_clip_t *c, int fx_idx) {
    if (!c || fx_idx < 0 || fx_idx >= c->nfx) return false;
    kfree(c->fx[fx_idx].kfs);
    if (fx_idx + 1 < c->nfx) memmove(&c->fx[fx_idx], &c->fx[fx_idx + 1], (size_t)(c->nfx - fx_idx - 1) * sizeof *c->fx);
    c->nfx--;
    memset(&c->fx[c->nfx], 0, sizeof *c->fx);
    return true;
}

bool wmm_fx_add_kf(wmm_fx_inst_t *fx, int32_t time_ms, int32_t p1, int32_t p2, int32_t p3) {
    int i, at;
    wmm_fx_kf_t k;
    if (!fx || time_ms < 0) return false;
    k.time_ms = time_ms; k.p1 = p1; k.p2 = p2; k.p3 = p3;
    for (i = 0; i < fx->nkfs; i++) if (fx->kfs[i].time_ms == time_ms) { fx->kfs[i] = k; return true; }
    if (!wmm_grow((void **)&fx->kfs, &fx->cap_kfs, fx->nkfs + 1, sizeof *fx->kfs)) return false;
    at = fx->nkfs;
    while (at > 0 && fx->kfs[at - 1].time_ms > time_ms) { fx->kfs[at] = fx->kfs[at - 1]; at--; }
    fx->kfs[at] = k;
    fx->nkfs++;
    return true;
}

bool wmm_fx_del_kf(wmm_fx_inst_t *fx, int kf_idx) {
    if (!fx || kf_idx < 0 || kf_idx >= fx->nkfs) return false;
    if (kf_idx + 1 < fx->nkfs) memmove(&fx->kfs[kf_idx], &fx->kfs[kf_idx + 1], (size_t)(fx->nkfs - kf_idx - 1) * sizeof *fx->kfs);
    fx->nkfs--;
    return true;
}

/* ---------------- Assets and decoders ---------------- */

static void wmm_make_peaks(wmm_asset_t *a) {
    int i;
    if (!a || !a->snd || !a->snd->pcm || !a->snd->frames) return;
    for (i = 0; i < 128; i++) {
        uint64_t first = (uint64_t)i * a->snd->frames / 128;
        uint64_t last = (uint64_t)(i + 1) * a->snd->frames / 128;
        uint64_t j, sum = 0, count = 0;
        if (last <= first) last = first + 1;
        if (last > a->snd->frames) last = a->snd->frames;
        for (j = first; j < last; j++) {
            unsigned v = (unsigned)(a->snd->pcm[j * 2] < 0 ? -(int)a->snd->pcm[j * 2] : a->snd->pcm[j * 2]);
            sum += v; count++;
        }
        a->peaks[i] = count ? (uint8_t)MIN(255u, (unsigned)(sum / count * 255u / 32768u)) : 0;
    }
}

static wmm_asset_t *wmm_asset_new(wmm_proj_t *p, const char *name) {
    wmm_asset_t *a;
    if (!p || p->next_id <= 0 || p->next_id == INT_MAX) return NULL;
    if (!wmm_grow((void **)&p->assets, &p->cap_assets, p->nassets + 1, sizeof *p->assets)) return NULL;
    a = &p->assets[p->nassets++];
    memset(a, 0, sizeof *a);
    a->id = p->next_id++;
    if (name && *name) strlcpy(a->name, name, sizeof a->name);
    else strlcpy(a->name, "Untitled Asset", sizeof a->name);
    return a;
}

wmm_asset_t *wmm_asset_find(wmm_proj_t *p, int id) {
    int i;
    if (!p || id <= 0) return NULL;
    for (i = 0; i < p->nassets; i++) if (p->assets[i].id == id) return &p->assets[i];
    return NULL;
}

wmm_asset_t *wmm_asset_add_canvas(wmm_proj_t *p, const char *name, canvas_t *img, int32_t dur_ms) {
    wmm_asset_t *a;
    if (!p || !img || !img->px || !wmm_pixels_ok(img->w, img->h) || img->stride < img->w) return NULL;
    a = wmm_asset_new(p, name);
    if (!a) return NULL;
    a->kind = WMM_ASSET_IMAGE;
    a->img = img;
    a->width = img->w; a->height = img->h;
    a->duration_ms = dur_ms > 0 ? dur_ms : WMM_DEFAULT_IMAGE_MS;
    a->fps = 0;
    return a;
}

wmm_asset_t *wmm_asset_add_sound(wmm_proj_t *p, const char *name, sound_t *snd, int rate) {
    wmm_asset_t *a;
    uint64_t duration;
    if (!p || !snd || !snd->pcm || !snd->frames || rate < 4000 || rate > 192000) return NULL;
    a = wmm_asset_new(p, name);
    if (!a) return NULL;
    a->kind = WMM_ASSET_AUDIO;
    a->snd = snd;
    a->snd_rate = rate;
    duration = (uint64_t)snd->frames * 1000u / (unsigned)rate;
    a->duration_ms = (int32_t)MIN(duration, (uint64_t)INT32_MAX);
    wmm_make_peaks(a);
    return a;
}

static uint16_t wmm_rd16(const uint8_t *p) { return (uint16_t)(p[0] | (uint16_t)p[1] << 8); }
static uint32_t wmm_rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void wmm_wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wmm_wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

/* A small, strict baseline TIFF reader for the one common image format not
 * handled by image_decode: uncompressed, chunky 8-bit gray/RGB/RGBA. */
static uint32_t wmm_tiff16(const uint8_t *p, bool be) { return be ? (uint32_t)p[0] << 8 | p[1] : (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t wmm_tiff32(const uint8_t *p, bool be) {
    return be ? (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]
              : (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static bool wmm_tiff_values(const uint8_t *d, uint32_t n, bool be, const uint8_t *e,
                            uint32_t *type, uint32_t *count, const uint8_t **values) {
    uint32_t sz, off;
    *type = wmm_tiff16(e + 2, be);
    *count = wmm_tiff32(e + 4, be);
    switch (*type) { case 1: case 2: sz = 1; break; case 3: sz = 2; break; case 4: sz = 4; break; default: return false; }
    if (*count && sz > UINT32_MAX / *count) return false;
    sz *= *count;
    if (sz <= 4) *values = e + 8;
    else {
        off = wmm_tiff32(e + 8, be);
        if (off > n || sz > n - off) return false;
        *values = d + off;
    }
    return true;
}

static uint32_t wmm_tiff_number(const uint8_t *v, uint32_t type, uint32_t i, bool be) {
    if (type == 1 || type == 2) return v[i];
    if (type == 3) return wmm_tiff16(v + i * 2, be);
    return wmm_tiff32(v + i * 4, be);
}

canvas_t *wmm_decode_tiff(const uint8_t *d, uint32_t n) {
    bool be;
    uint32_t ifd, entries, i, w = 0, h = 0, spp = 0, photo = 1, rows;
    uint32_t compression = 1, planar = 1, bits = 0, strip_off = 0, strip_bytes = 0;
    const uint8_t *v;
    uint32_t type, count;
    canvas_t *c = NULL;
    if (!d || n < 8 || !((d[0] == 'I' && d[1] == 'I') || (d[0] == 'M' && d[1] == 'M'))) return NULL;
    be = d[0] == 'M';
    if (wmm_tiff16(d + 2, be) != 42) return NULL;
    ifd = wmm_tiff32(d + 4, be);
    if (ifd > n || n - ifd < 2) return NULL;
    entries = wmm_tiff16(d + ifd, be);
    if (entries > (n - ifd - 2) / 12) return NULL;
    rows = 0;
    for (i = 0; i < entries; i++) {
        const uint8_t *e = d + ifd + 2 + i * 12;
        uint32_t tag = wmm_tiff16(e, be), num;
        if (!wmm_tiff_values(d, n, be, e, &type, &count, &v) || !count) return NULL;
        num = wmm_tiff_number(v, type, 0, be);
        switch (tag) {
        case 256: w = num; break;
        case 257: h = num; break;
        case 258: bits = num; break;
        case 259: compression = num; break;
        case 262: photo = num; break;
        case 273: strip_off = num; break;
        case 277: spp = num; break;
        case 278: rows = num; break;
        case 279: strip_bytes = num; break;
        case 284: planar = num; break;
        default: break;
        }
    }
    if (!wmm_pixels_ok((int)w, (int)h) || compression != 1 || planar != 1 || bits != 8 ||
        (spp != 1 && spp != 3 && spp != 4) || (photo != 0 && photo != 1 && photo != 2)) return NULL;
    if (spp == 1 && photo == 2) return NULL;
    if (!rows) rows = h;
    /* This intentionally accepts the common single-strip representation only. */
    if (rows < h || strip_off > n) return NULL;
    {
        uint64_t need = (uint64_t)w * h * spp;
        if (!strip_bytes) strip_bytes = (uint32_t)MIN(need, UINT32_MAX);
        if (need > UINT32_MAX || strip_bytes < need || need > n - strip_off) return NULL;
    }
    c = canvas_new((int)w, (int)h);
    if (!c) return NULL;
    for (i = 0; i < h; i++) {
        uint32_t x;
        const uint8_t *s = d + strip_off + (size_t)i * w * spp;
        for (x = 0; x < w; x++, s += spp) {
            uint32_t r, g, b, a = 255;
            if (spp == 1) { r = g = b = photo == 0 ? 255u - s[0] : s[0]; }
            else { r = s[0]; g = s[1]; b = s[2]; if (spp == 4) a = s[3]; }
            c->px[(size_t)i * c->stride + x] = RGBA(r, g, b, a);
        }
    }
    return c;
}

static sound_t *wmm_sound_alloc(uint32_t frames) {
    sound_t *s;
    size_t bytes;
    if (!frames || !wmm_size_mul((size_t)frames, 2 * sizeof(int16_t), &bytes)) return NULL;
    s = (sound_t *)kzalloc(sizeof *s);
    if (!s) return NULL;
    s->pcm = (int16_t *)kzalloc(bytes);
    if (!s->pcm) { kfree(s); return NULL; }
    s->frames = frames;
    return s;
}

/* PCM WAV is also useful to host tests; other formats use the WRLD decoders. */
static sound_t *wmm_decode_pcm_wav(const uint8_t *d, uint32_t n, int *rate) {
    uint32_t pos = 12, fmt = 0, channels = 0, hz = 0, bits = 0, block = 0;
    const uint8_t *pcm = NULL;
    uint32_t pcm_len = 0;
    sound_t *s = NULL;
    uint32_t frames, i;
    if (!d || n < 12 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "WAVE", 4)) return NULL;
    while (pos + 8 <= n) {
        uint32_t sz = wmm_rd32(d + pos + 4), at = pos + 8;
        if (sz > n - at) return NULL;
        if (!memcmp(d + pos, "fmt ", 4) && sz >= 16) {
            fmt = wmm_rd16(d + at); channels = wmm_rd16(d + at + 2); hz = wmm_rd32(d + at + 4);
            block = wmm_rd16(d + at + 12); bits = wmm_rd16(d + at + 14);
        } else if (!memcmp(d + pos, "data", 4)) { pcm = d + at; pcm_len = sz; }
        pos = at + sz + (sz & 1u);
    }
    if (fmt != 1 || (channels != 1 && channels != 2) || hz < 4000 || hz > 192000 ||
        (bits != 8 && bits != 16 && bits != 24 && bits != 32) || !pcm || !block || block != channels * (bits / 8)) return NULL;
    frames = pcm_len / block;
    s = wmm_sound_alloc(frames);
    if (!s) return NULL;
    for (i = 0; i < frames; i++) {
        int ch;
        for (ch = 0; ch < 2; ch++) {
            const uint8_t *p = pcm + (size_t)i * block + (channels == 2 ? ch : 0) * (bits / 8);
            int v;
            if (bits == 8) v = ((int)*p - 128) << 8;
            else if (bits == 16) v = (int16_t)wmm_rd16(p);
            else if (bits == 24) { v = (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24); v >>= 16; }
            else v = (int32_t)wmm_rd32(p) >> 16;
            s->pcm[i * 2 + ch] = (int16_t)v;
        }
    }
    *rate = (int)hz;
    return s;
}

static const char *wmm_extension(const char *path) {
    const char *dot, *slash1, *slash2;
    if (!path) return "";
    dot = strrchr(path, '.'); slash1 = strrchr(path, '/'); slash2 = strrchr(path, '\\');
    return dot && (!slash1 || dot > slash1) && (!slash2 || dot > slash2) ? dot + 1 : "";
}

static bool wmm_ext(const char *e, const char *s) { return e && s && !strcasecmp(e, s); }

static bool wmm_avi_decode_frame(const wmm_asset_t *a, int frame, canvas_t *c) {
    const uint8_t *s;
    int x, y;
    uint32_t row;
    if (!a || !a->raw_vid || !a->avi_offsets || !a->avi_sizes || frame < 0 || frame >= a->avi_frames ||
        (a->avi_bpp != 24 && a->avi_bpp != 32) || !c || !c->px || c->w != a->width || c->h != a->height || c->stride < c->w) return false;
    if (a->avi_offsets[frame] > a->raw_vid_len || a->avi_sizes[frame] > a->raw_vid_len - a->avi_offsets[frame]) return false;
    s = a->raw_vid + a->avi_offsets[frame];
    row = ((uint32_t)a->width * (unsigned)(a->avi_bpp / 8) + 3u) & ~3u;
    if ((uint64_t)row * a->height > a->avi_sizes[frame]) return false;
    for (y = 0; y < a->height; y++) {
        const uint8_t *line = s + (size_t)(a->height - 1 - y) * row;
        for (x = 0; x < a->width; x++) {
            const uint8_t *p = line + x * (a->avi_bpp / 8);
            c->px[(size_t)y * c->stride + x] = RGB(p[2], p[1], p[0]);
        }
    }
    return true;
}

static canvas_t *wmm_avi_frame_canvas(const wmm_asset_t *a, int frame) {
    canvas_t *c;
    if (!a || !wmm_pixels_ok(a->width, a->height)) return NULL;
    c = canvas_new(a->width, a->height);
    if (!c) return NULL;
    if (!wmm_avi_decode_frame(a, frame, c)) { canvas_free(c); return NULL; }
    return c;
}

/* Locate an uncompressed DIB video stream and (optionally) PCM stereo audio in
 * a RIFF AVI. Unknown/other streams are skipped with checked arithmetic. */
static wmm_asset_t *wmm_import_avi(wmm_proj_t *p, const char *name, const char *path,
                                   const uint8_t *d, uint32_t n, char *err, int errcap) {
    uint32_t pos, movi = 0, movi_end = 0, vw = 0, vh = 0, bpp = 0, arate = 0, ach = 0, abits = 0;
    uint32_t nf = 0, cap = 0, *offs = NULL, *sizes = NULL;
    wmm_asset_t *a = NULL;
    if (!d || n < 12 || memcmp(d, "RIFF", 4) || memcmp(d + 8, "AVI ", 4)) return NULL;
    for (pos = 12; pos + 12 <= n;) {
        uint32_t sz = wmm_rd32(d + pos + 4);
        if (!memcmp(d + pos, "LIST", 4) && sz >= 4 && sz <= n - pos - 8) {
            uint32_t end = pos + 8 + sz, q = pos + 12;
            if (!memcmp(d + pos + 8, "movi", 4)) { movi = q; movi_end = end; }
            while (q + 8 <= end) {
                uint32_t cs = wmm_rd32(d + q + 4), at = q + 8;
                if (cs > end - at) break;
                if (!memcmp(d + q, "strf", 4) && cs >= 16) {
                    if (cs >= 40 && wmm_rd32(d + at) == 40 && wmm_rd16(d + at + 12) == 1) {
                        vw = wmm_rd32(d + at + 4); vh = wmm_rd32(d + at + 8); bpp = wmm_rd16(d + at + 14);
                    } else if (wmm_rd16(d + at) == 1) {
                        ach = wmm_rd16(d + at + 2); arate = wmm_rd32(d + at + 4); abits = wmm_rd16(d + at + 14);
                    }
                }
                q = at + cs + (cs & 1u);
            }
            pos = end + (sz & 1u);
        } else {
            if (sz > n - pos - 8) break;
            pos += 8 + sz + (sz & 1u);
        }
    }
    /* Stream lists are nested inside hdrl.  A checked chunk-signature scan is
     * sufficient here and also accepts AVI writers with extra JUNK chunks. */
    for (pos = 12; pos + 8 <= n; pos++) {
        if (!memcmp(d + pos, "strf", 4)) {
            uint32_t cs = wmm_rd32(d + pos + 4), at = pos + 8;
            if (cs > n - at) continue;
            if (cs >= 40 && wmm_rd32(d + at) == 40 && wmm_rd16(d + at + 12) == 1) {
                vw = wmm_rd32(d + at + 4); vh = wmm_rd32(d + at + 8); bpp = wmm_rd16(d + at + 14);
            } else if (cs >= 16 && wmm_rd16(d + at) == 1) {
                ach = wmm_rd16(d + at + 2); arate = wmm_rd32(d + at + 4); abits = wmm_rd16(d + at + 14);
            }
        }
    }
    if (!movi || !wmm_pixels_ok((int)vw, (int)vh) || (bpp != 24 && bpp != 32)) {
        wmm_set_err(err, errcap, "only uncompressed 24/32-bit AVI video is supported");
        return NULL;
    }
    for (pos = movi; pos + 8 <= movi_end;) {
        uint32_t sz = wmm_rd32(d + pos + 4), at = pos + 8;
        if (sz > movi_end - at) goto bad;
        if (!memcmp(d + pos, "00db", 4) || !memcmp(d + pos, "00dc", 4)) {
            if (nf == INT_MAX) goto bad;
            if (nf == cap) {
                uint32_t nc = cap ? cap * 2 : 16;
                uint32_t *no, *ns;
                if (nc < nf + 1 || !wmm_size_mul(nc, sizeof *no, &(size_t){0})) goto bad;
                no = (uint32_t *)krealloc(offs, (size_t)nc * sizeof *no);
                if (!no) goto nomem;
                offs = no;
                ns = (uint32_t *)krealloc(sizes, (size_t)nc * sizeof *ns);
                if (!ns) goto nomem;
                sizes = ns; cap = nc;
            }
            offs[nf] = at; sizes[nf] = sz; nf++;
        }
        pos = at + sz + (sz & 1u);
    }
    if (!nf) goto bad;
    a = wmm_asset_new(p, name);
    if (!a) goto nomem;
    a->kind = WMM_ASSET_VIDEO; a->width = (int)vw; a->height = (int)vh; a->is_avi = true;
    a->avi_bpp = (int)bpp; a->avi_frames = (int)nf; a->avi_offsets = offs; a->avi_sizes = sizes;
    offs = sizes = NULL;
    a->raw_vid = (uint8_t *)kmalloc(n);
    if (!a->raw_vid) goto nomem_asset;
    memcpy(a->raw_vid, d, n); a->raw_vid_len = n;
    if (path) strlcpy(a->path, path, sizeof a->path);
    a->img = wmm_avi_frame_canvas(a, 0);
    if (!a->img) goto bad_asset;
    /* Use stream rate if present, otherwise derive a stable nominal duration. */
    a->fps = 30.0f;
    for (pos = 12; pos + 16 <= n; pos++) if (!memcmp(d + pos, "vids", 4) && pos + 40 <= n) {
        uint32_t scale = wmm_rd32(d + pos + 20), rate = wmm_rd32(d + pos + 24);
        if (scale && rate) { a->fps = (float)rate / (float)scale; break; }
    }
    if (a->fps <= 0 || a->fps > 240) a->fps = 30.0f;
    a->duration_ms = (int32_t)MIN((uint64_t)INT32_MAX, (uint64_t)(nf * 1000.0f / a->fps));
    if (arate >= 4000 && arate <= 192000 && (ach == 1 || ach == 2) && (abits == 8 || abits == 16)) {
        const uint8_t *pcm = NULL; uint32_t plen = 0;
        for (pos = movi; pos + 8 <= movi_end;) {
            uint32_t sz = wmm_rd32(d + pos + 4), at = pos + 8;
            if (sz > movi_end - at) break;
            if (!memcmp(d + pos, "01wb", 4)) { pcm = d + at; plen = sz; break; }
            pos = at + sz + (sz & 1u);
        }
        if (pcm) {
            uint32_t block = ach * (abits / 8), frames = plen / block;
            sound_t *s = wmm_sound_alloc(frames);
            if (s) {
                uint32_t f; int ch;
                for (f = 0; f < frames; f++) for (ch = 0; ch < 2; ch++) {
                    const uint8_t *q = pcm + (size_t)f * block + (ach == 2 ? ch : 0) * (abits / 8);
                    s->pcm[f * 2 + ch] = abits == 8 ? (int16_t)(((int)*q - 128) << 8) : (int16_t)wmm_rd16(q);
                }
                a->snd = s; a->snd_rate = (int)arate; wmm_make_peaks(a);
            }
        }
    }
    return a;
nomem_asset:
    wmm_asset_clear(a); p->nassets--;
    memset(&p->assets[p->nassets], 0, sizeof *a);
    a = NULL;
nomem:
    wmm_set_err(err, errcap, "not enough memory");
    kfree(offs); kfree(sizes);
    return NULL;
bad_asset:
    wmm_asset_clear(a); p->nassets--;
    memset(&p->assets[p->nassets], 0, sizeof *a);
    a = NULL;
bad:
    wmm_set_err(err, errcap, "damaged or unsupported AVI");
    kfree(offs); kfree(sizes);
    if (a) wmm_asset_clear(a);
    return NULL;
}

wmm_asset_t *wmm_import_memory(wmm_proj_t *p, const char *name, const char *path,
                               const uint8_t *data, uint32_t len, char *err, int errcap) {
    const char *ext = wmm_extension(path ? path : name);
    wmm_set_err(err, errcap, "");
    if (!p || !data || !len) { wmm_set_err(err, errcap, "empty or invalid media"); return NULL; }
    if (len >= 4 && ((data[0] == 'I' && data[1] == 'I') || (data[0] == 'M' && data[1] == 'M'))) {
        canvas_t *c = wmm_decode_tiff(data, len);
        wmm_asset_t *a;
        if (!c) { wmm_set_err(err, errcap, "unsupported or damaged TIFF (uncompressed 8-bit TIFF only)"); return NULL; }
        a = wmm_asset_add_canvas(p, name, c, WMM_DEFAULT_IMAGE_MS);
        if (!a) { canvas_free(c); wmm_set_err(err, errcap, "not enough memory"); return NULL; }
        if (path) strlcpy(a->path, path, sizeof a->path);
        return a;
    }
    if (len >= 12 && !memcmp(data, "RIFF", 4) && !memcmp(data + 8, "AVI ", 4))
        return wmm_import_avi(p, name, path, data, len, err, errcap);
    if (len >= 12 && !memcmp(data, "RIFF", 4) && !memcmp(data + 8, "WAVE", 4)) {
        int rate = 0;
        sound_t *s = wmm_decode_pcm_wav(data, len, &rate);
        wmm_asset_t *a;
#ifndef WMM_HOST_TEST
        if (!s) { s = sound_load(data, len, "wav", err, errcap); rate = audio_rate(); }
#endif
        if (!s) { wmm_set_err(err, errcap, "unsupported or damaged WAV audio"); return NULL; }
        a = wmm_asset_add_sound(p, name, s, rate);
        if (!a) { wmm_sound_dispose(s); wmm_set_err(err, errcap, "not enough memory"); return NULL; }
        if (path) strlcpy(a->path, path, sizeof a->path);
        return a;
    }
#ifdef WMM_HOST_TEST
    (void)ext;
    wmm_set_err(err, errcap, "image format unavailable in host test; use generated assets");
    return NULL;
#else
    if ((len >= 8 && !memcmp(data, "\x89PNG\r\n\x1a\n", 8)) ||
        (len >= 6 && (!memcmp(data, "GIF87a", 6) || !memcmp(data, "GIF89a", 6))) ||
        (len >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) ||
        (len >= 2 && data[0] == 'B' && data[1] == 'M') || wmm_ext(ext, "svg")) {
        canvas_t *c = image_decode(data, len, err, errcap);
        wmm_asset_t *a;
        if (!c) { if (err && errcap && !err[0]) wmm_set_err(err, errcap, "unsupported image"); return NULL; }
        a = wmm_asset_add_canvas(p, name, c, WMM_DEFAULT_IMAGE_MS);
        if (!a) { canvas_free(c); wmm_set_err(err, errcap, "not enough memory"); return NULL; }
        if (path) strlcpy(a->path, path, sizeof a->path);
        return a;
    }
    if (mdec_known_ext(ext) || (len >= 4 && (!memcmp(data, "OggS", 4) || !memcmp(data, "fLaC", 4)))) {
        mdec_info_t info;
        mdec_t *probe = mdec_open(data, len, ext, &info, err, errcap);
        sound_t *s;
        wmm_asset_t *a;
        if (!probe) return NULL;
        mdec_close(probe);
        if (info.video) {
            int w = 0, h = 0; float fps = 0;
            a = wmm_asset_new(p, name);
            if (!a) { wmm_set_err(err, errcap, "not enough memory"); return NULL; }
            /* pl_mpeg keeps pointers into its input. Own the bytes before opening
             * it, so returning from import never leaves a decoder into freed data. */
            a->raw_vid = (uint8_t *)kmalloc(len);
            if (!a->raw_vid) goto video_nomem;
            memcpy(a->raw_vid, data, len); a->raw_vid_len = len;
            a->mvid = mvid_open(a->raw_vid, len, &w, &h, &fps);
            if (!a->mvid || !wmm_pixels_ok(w, h)) {
                wmm_set_err(err, errcap, "unsupported or damaged MPEG-1 video");
                goto video_bad;
            }
            a->img = canvas_new(w, h);
            if (!a->img) goto video_nomem;
            a->kind = WMM_ASSET_VIDEO; a->width = w; a->height = h; a->fps = fps;
            a->duration_ms = info.ms > 0 ? (int32_t)MIN(info.ms, INT32_MAX) : WMM_DEFAULT_IMAGE_MS;
            mvid_frame(a->mvid, 0, a->img->px, a->img->stride);
            /* Silent MPEG video is valid. Attach decoded audio when it exists,
             * but never reject the pictures just because there is no soundtrack. */
            s = sound_load(a->raw_vid, len, ext, NULL, 0);
            if (s) {
                a->snd = s; a->snd_rate = audio_rate();
                if (info.ms == 0) a->duration_ms = (int32_t)MIN((uint64_t)s->frames * 1000u / (unsigned)a->snd_rate, (uint64_t)INT32_MAX);
                wmm_make_peaks(a);
            }
            if (path) strlcpy(a->path, path, sizeof a->path);
            return a;
video_nomem:
            wmm_set_err(err, errcap, "not enough memory");
video_bad:
            wmm_asset_clear(a); p->nassets--;
            memset(&p->assets[p->nassets], 0, sizeof *a);
            return NULL;
        }
        s = sound_load(data, len, ext, err, errcap);
        if (!s) return NULL;
        a = wmm_asset_add_sound(p, name, s, audio_rate());
        if (!a) { sound_free(s); wmm_set_err(err, errcap, "not enough memory"); return NULL; }
        if (path) strlcpy(a->path, path, sizeof a->path);
        return a;
    }
    wmm_set_err(err, errcap, "unsupported media format");
    return NULL;
#endif
}

int32_t wmm_proj_duration_ms(const wmm_proj_t *p) {
    int ti, ci;
    int64_t end = 0;
    if (!p) return 0;
    for (ti = 0; ti < p->ntracks; ti++) for (ci = 0; ci < p->tracks[ti].nclips; ci++) {
        const wmm_clip_t *c = &p->tracks[ti].clips[ci];
        int64_t e = (int64_t)c->start_ms + c->duration_ms;
        if (e > end) end = e;
    }
    return (int32_t)MIN(end, (int64_t)INT32_MAX);
}

/* ---------------- Frame compositor ---------------- */

static void wmm_scale_image(uint32_t *dst, int dw, int dh, const canvas_t *img) {
    int x, y;
    if (!dst || !img || !img->px || img->w <= 0 || img->h <= 0 || img->stride < img->w) return;
    for (y = 0; y < dh; y++) {
        int sy = (int)((uint64_t)(unsigned)y * img->h / (unsigned)dh);
        for (x = 0; x < dw; x++) {
            int sx = (int)((uint64_t)(unsigned)x * img->w / (unsigned)dw);
            dst[(size_t)y * dw + x] = img->px[(size_t)sy * img->stride + sx];
        }
    }
}

static bool wmm_any_solo(const wmm_proj_t *p, int kind) {
    int i;
    for (i = 0; p && i < p->ntracks; i++) if (p->tracks[i].kind == kind && !p->tracks[i].muted && p->tracks[i].solo) return true;
    return false;
}

void wmm_render_frame(wmm_proj_t *p, uint32_t *out, int w, int h, int32_t time_ms) {
    int ti, ci, i;
    size_t np;
    bool solo;
    if (!out || w <= 0 || h <= 0 || !wmm_pixels_ok(w, h)) return;
    np = (size_t)w * h;
    for (i = 0; i < (int)np; i++) out[i] = RGB(0, 0, 0);
    if (!p || time_ms < 0 || !wmm_scratch_ensure(&p->scratch, w, h)) return;
    solo = wmm_any_solo(p, WMM_TRACK_VIDEO);
    for (ti = 0; ti < p->ntracks; ti++) {
        wmm_track_t *t = &p->tracks[ti];
        if (t->kind != WMM_TRACK_VIDEO || t->muted || (solo && !t->solo)) continue;
        for (ci = 0; ci < t->nclips; ci++) {
            wmm_clip_t *c = &t->clips[ci];
            int64_t end = (int64_t)c->start_ms + c->duration_ms;
            int32_t local;
            uint32_t *layer;
            int x = 0, y = 0, zoom = 1000, rot = 0, opacity, blend;
            if (c->duration_ms <= 0 || time_ms < c->start_ms || (int64_t)time_ms >= end) continue;
            local = time_ms - c->start_ms;
            if (c->kind == WMM_CLIP_GENERATOR) {
                wmm_gen_render(p->scratch.buf_a, w, h, c->gen_kind, c->gen_col1, c->gen_col2, local, c->gen_speed);
            } else if (c->kind == WMM_CLIP_TEXT) {
                memset(p->scratch.buf_a, 0, np * sizeof(uint32_t));
                wmm_text_render(p->scratch.buf_a, p->scratch.buf_b, w, h, &c->text, local, c->duration_ms);
            } else {
                wmm_asset_t *a = wmm_asset_find(p, c->asset_id);
                int64_t source_ms = (int64_t)c->trim_in_ms + local;
                if (!a || a->kind == WMM_ASSET_AUDIO) continue;
                memset(p->scratch.buf_a, 0, np * sizeof(uint32_t));
                if (a->is_avi && a->avi_frames > 0 && a->fps > 0 && a->fps <= 240) {
                    int frame = (int)MIN((uint64_t)(a->avi_frames - 1), (uint64_t)(source_ms * a->fps / 1000.0));
                    if (a->img && wmm_avi_decode_frame(a, frame, a->img)) wmm_scale_image(p->scratch.buf_a, w, h, a->img);
                } else {
#ifndef WMM_HOST_TEST
                    if (a->mvid && a->img && a->img->px && source_ms >= 0) {
                        if (source_ms / 1000.0 < a->mvid_t) a->mvid_t = 0;
                        mvid_frame(a->mvid, source_ms / 1000.0, a->img->px, a->img->stride);
                        a->mvid_t = source_ms / 1000.0;
                    }
#endif
                    if (a->img) wmm_scale_image(p->scratch.buf_a, w, h, a->img);
                }
            }
            wmm_pancrop_eval(c, local, &x, &y, &zoom, &rot);
            wmm_pancrop_apply(p->scratch.buf_b, p->scratch.buf_a, w, h, x, y, zoom, rot);
            for (i = 0; i < c->nfx; i++) if (c->fx[i].enabled)
                wmm_fx_apply(p->scratch.buf_b, p->scratch.buf_c, w, h, &c->fx[i], local);
            layer = p->scratch.buf_b;
            opacity = CLAMP(c->opacity, 0, 255) * CLAMP(t->opacity, 0, 255) / 255;
            blend = t->blend != WMM_BLEND_NORMAL ? t->blend : c->blend;
            if (c->tr_in != WMM_TR_NONE && c->tr_in_ms > 0 && local < c->tr_in_ms) {
                memcpy(p->scratch.buf_a, out, np * sizeof(uint32_t));
                wmm_transition_apply(p->scratch.buf_c, p->scratch.buf_a, layer, w, h, c->tr_in,
                                     (int)((int64_t)local * 4096 / c->tr_in_ms), c->tr_color);
                layer = p->scratch.buf_c;
            } else if (c->tr_out != WMM_TR_NONE && c->tr_out_ms > 0 && end - time_ms <= c->tr_out_ms) {
                int32_t left = (int32_t)(end - time_ms);
                memcpy(p->scratch.buf_a, out, np * sizeof(uint32_t));
                wmm_transition_apply(p->scratch.buf_c, p->scratch.buf_a, layer, w, h, c->tr_out,
                                     (int)((int64_t)left * 4096 / c->tr_out_ms), c->tr_color);
                layer = p->scratch.buf_c;
            }
            wmm_composite_layer(out, layer, w, h, blend, opacity);
        }
    }
}

/* ---------------- Stereo audio mixer ---------------- */

/* Mix from an exact project-frame position. Keeping the fractional millisecond
 * between samples is essential: the old whole-millisecond timeline reused one
 * sample for up to `audio_hz / 1000` output frames, which sounded muffled and
 * made block-based export drift. */
void wmm_mix_audio_frames(wmm_proj_t *p, int16_t *out_stereo, int frames, int64_t start_frame) {
    int f, ti, ci;
    int hz;
    bool video_solo, audio_solo;
    if (!out_stereo || frames <= 0) return;
    memset(out_stereo, 0, (size_t)frames * 2 * sizeof *out_stereo);
    if (!p) return;
    hz = p->audio_hz >= 4000 && p->audio_hz <= 192000 ? p->audio_hz : 44100;
    video_solo = wmm_any_solo(p, WMM_TRACK_VIDEO);
    audio_solo = wmm_any_solo(p, WMM_TRACK_AUDIO);
    for (ti = 0; ti < p->ntracks; ti++) {
        wmm_track_t *t = &p->tracks[ti];
        bool is_video = t->kind == WMM_TRACK_VIDEO;
        if (t->muted || (is_video && video_solo && !t->solo) || (!is_video && audio_solo && !t->solo)) continue;
        for (ci = 0; ci < t->nclips; ci++) {
            wmm_clip_t *c = &t->clips[ci];
            wmm_asset_t *a;
            int vol, pan, lg, rg;
            if (c->kind != WMM_CLIP_MEDIA || c->audio_muted || c->duration_ms <= 0) continue;
            a = wmm_asset_find(p, c->asset_id);
            if (!a || !a->snd || !a->snd->pcm || a->snd_rate <= 0) continue;
            vol = CLAMP(c->volume, 0, 200) * CLAMP(t->volume, 0, 200);
            pan = CLAMP(c->pan + t->pan, -100, 100);
            lg = pan > 0 ? 100 - pan : 100;
            rg = pan < 0 ? 100 + pan : 100;
            for (f = 0; f < frames; f++) {
                /* tnum is the timeline in 1/1000 project-frame units. */
                int64_t tnum = start_frame * 1000 + (int64_t)f * 1000;
                int64_t clip_start = (int64_t)c->start_ms * hz;
                int64_t clip_end = (int64_t)(c->start_ms + c->duration_ms) * hz;
                int64_t source_num, source_ms, ms_frac, src_frame_num;
                uint32_t sf, sf2;
                int64_t rem, l, r;
                if (tnum < clip_start || tnum >= clip_end) continue;
                source_num = (int64_t)c->trim_in_ms * hz + (tnum - clip_start);
                if (source_num < 0) continue;
                source_ms = source_num / hz;
                ms_frac = source_num % hz;
                /* src_frame_num remains in 1/1000 source-sample units, with
                 * the fractional source frame preserved for interpolation. */
                src_frame_num = source_ms * a->snd_rate + ms_frac * a->snd_rate / hz;
                if (src_frame_num < 0 || (uint64_t)(src_frame_num / 1000) >= a->snd->frames) continue;
                sf = (uint32_t)(src_frame_num / 1000);
                sf2 = sf + 1 < a->snd->frames ? sf + 1 : sf;
                rem = src_frame_num % 1000;
                l = a->snd->pcm[sf * 2] + ((int64_t)(a->snd->pcm[sf2 * 2] - a->snd->pcm[sf * 2]) * rem) / 1000;
                r = a->snd->pcm[sf * 2 + 1] + ((int64_t)(a->snd->pcm[sf2 * 2 + 1] - a->snd->pcm[sf * 2 + 1]) * rem) / 1000;
                l = l * vol * lg / 1000000;
                r = r * vol * rg / 1000000;
                {
                    int32_t ol = out_stereo[f * 2], orr = out_stereo[f * 2 + 1];
                    int64_t ml = ol + l, mr = orr + r;
                    out_stereo[f * 2] = (int16_t)CLAMP(ml, -32768, 32767);
                    out_stereo[f * 2 + 1] = (int16_t)CLAMP(mr, -32768, 32767);
                }
            }
        }
    }
}

void wmm_mix_audio(wmm_proj_t *p, int16_t *out_stereo, int frames, int32_t start_ms) {
    int hz = p && p->audio_hz >= 4000 && p->audio_hz <= 192000 ? p->audio_hz : 44100;
    wmm_mix_audio_frames(p, out_stereo, frames, (int64_t)start_ms * hz / 1000);
}

/* ---------------- Transcript to subtitle clips ---------------- */

typedef struct { char *s; int len; } wmm_caption_t;

static char *wmm_strdup_n(const char *s, int n) {
    char *p;
    if (n < 0) return NULL;
    p = (char *)kmalloc((size_t)n + 1);
    if (!p) return NULL;
    memcpy(p, s, (size_t)n); p[n] = 0;
    return p;
}

static int wmm_captions(const char *transcript, wmm_caption_t **out) {
    wmm_caption_t *v = NULL;
    int n = 0, cap = 0, at;
    int len;
    if (!transcript) return 0;
    if (strlen(transcript) > 16u * 1024u * 1024u) return -1;
    len = (int)strlen(transcript);
    at = 0;
    while (at < len) {
        int begin, end, take;
        while (at < len && (transcript[at] == ' ' || transcript[at] == '\t' || transcript[at] == '\r' || transcript[at] == '\n')) at++;
        if (at >= len) break;
        begin = at;
        /* Newlines are explicit caption boundaries.  Otherwise gather words up
         * to a readable 64 columns, preferring a sentence boundary. */
        while (at < len && transcript[at] != '\n' && transcript[at] != '\r') {
            if ((transcript[at] == '.' || transcript[at] == '!' || transcript[at] == '?') &&
                (at + 1 == len || transcript[at + 1] == ' ' || transcript[at + 1] == '\n')) { at++; break; }
            if (at - begin >= 64) break;
            at++;
        }
        if (at - begin >= 64 && at < len && transcript[at] != '\n') {
            int word = at;
            while (word > begin && transcript[word] != ' ') word--;
            if (word > begin + 16) at = word;
        }
        end = at;
        while (end > begin && (transcript[end - 1] == ' ' || transcript[end - 1] == '\t')) end--;
        take = MIN(end - begin, 255);
        if (take > 0) {
            char *s = wmm_strdup_n(transcript + begin, take);
            if (!s || !wmm_grow((void **)&v, &cap, n + 1, sizeof *v)) { kfree(s); goto fail; }
            v[n].s = s; v[n].len = take; n++;
        }
    }
    *out = v;
    return n;
fail:
    while (n > 0) kfree(v[--n].s);
    kfree(v); *out = NULL;
    return -1;
}

int wmm_autodub_run(wmm_proj_t *p, const char *transcript, int sensitivity, char *status, int scap) {
    wmm_caption_t *caps = NULL;
    wmm_clip_t *source = NULL;
    wmm_asset_t *a = NULL;
    int ti, ci, nc, sub_ti, i, made = 0;
    int64_t range_start = 0, range_end = 0;
    bool energy = false;
    const char *method = "deterministic timing";
    if (status && scap > 0) status[0] = 0;
    if (!p || !transcript || !*transcript) { wmm_set_err(status, scap, "No transcript"); return -1; }
    nc = wmm_captions(transcript, &caps);
    if (nc <= 0) { wmm_set_err(status, scap, nc < 0 ? "Not enough memory" : "No transcript text"); return nc < 0 ? -1 : 0; }
    for (ti = 0; ti < p->ntracks && !source; ti++) for (ci = 0; ci < p->tracks[ti].nclips; ci++) {
        wmm_clip_t *c = &p->tracks[ti].clips[ci];
        wmm_asset_t *ca = c->kind == WMM_CLIP_MEDIA ? wmm_asset_find(p, c->asset_id) : NULL;
        if (ca && ca->snd && ca->snd->frames) { source = c; a = ca; break; }
    }
    if (source && a && a->snd_rate >= 4000 && a->snd_rate <= 192000) {
        uint32_t sr = (uint32_t)a->snd_rate;
        uint32_t win = MAX(1u, sr / 25u);
        uint64_t nw64 = ((uint64_t)a->snd->frames + win - 1) / win;
        uint32_t nw = nw64 <= INT_MAX ? (uint32_t)nw64 : 0;
        uint64_t total = 0, samples = 0;
        uint32_t wi;
        for (wi = 0; wi < nw; wi++) {
            uint32_t first = (uint32_t)MIN((uint64_t)wi * win, a->snd->frames);
            uint32_t last = (uint32_t)MIN((uint64_t)first + win, a->snd->frames), j;
            uint64_t sum = 0;
            for (j = first; j < last; j++) {
                int v = a->snd->pcm[j * 2];
                sum += (unsigned)(v < 0 ? -v : v);
            }
            total += sum; samples += last - first;
        }
        if (samples) {
            uint64_t average = total / samples;
            uint64_t threshold = average * (unsigned)(140 - CLAMP(sensitivity, 0, 100)) / 100;
            int first_active = -1, last_active = -1, silence = 0;
            if (threshold < 80) threshold = 80;
            for (wi = 0; wi < nw; wi++) {
                uint32_t first = (uint32_t)MIN((uint64_t)wi * win, a->snd->frames);
                uint32_t last = (uint32_t)MIN((uint64_t)first + win, a->snd->frames), j;
                uint64_t sum = 0;
                for (j = first; j < last; j++) { int v = a->snd->pcm[j * 2]; sum += (unsigned)(v < 0 ? -v : v); }
                if (last > first && sum / (last - first) > threshold) {
                    if (first_active < 0) first_active = (int)wi;
                    last_active = (int)wi; silence = 0;
                } else if (first_active >= 0 && ++silence >= 4 && wi - (uint32_t)last_active >= 4) {
                    /* Keep the overall spoken range, including short pauses. */
                    silence = 4;
                }
            }
            if (first_active >= 0) {
                int64_t first_ms = (int64_t)first_active * win * 1000 / sr;
                int64_t last_ms = (int64_t)MIN((uint64_t)a->snd->frames, ((uint64_t)last_active + 1) * win) * 1000 / sr;
                range_start = (int64_t)source->start_ms + first_ms - source->trim_in_ms;
                range_end = (int64_t)source->start_ms + last_ms - source->trim_in_ms;
                range_start = MAX(range_start, source->start_ms);
                range_end = MIN(range_end, (int64_t)source->start_ms + source->duration_ms);
                energy = range_end > range_start;
            }
        }
        if (energy) method = "audio energy timing";
        else { range_start = source->start_ms; range_end = (int64_t)source->start_ms + source->duration_ms; }
    } else {
        range_start = 0;
        range_end = MAX(wmm_proj_duration_ms(p), nc * 2000);
    }
    if (range_end <= range_start) range_end = range_start + (int64_t)nc * 2000;
    sub_ti = wmm_track_add(p, WMM_TRACK_VIDEO, "Subtitles");
    if (sub_ti < 0) goto nomem;
    {
        int total_weight = 0, used_weight = 0;
        int64_t prev = range_start;
        for (i = 0; i < nc; i++) total_weight += MAX(1, caps[i].len);
        for (i = 0; i < nc; i++) {
            int64_t next = i + 1 == nc ? range_end : range_start + (range_end - range_start) * (used_weight + caps[i].len) / total_weight;
            wmm_clip_t *c;
            if (next <= prev) next = prev + 1;
            if (prev < 0 || next > INT32_MAX || next - prev > INT32_MAX) goto rollback;
            c = wmm_clip_add(p, sub_ti, WMM_CLIP_TEXT, "Subtitle", (int32_t)prev, (int32_t)(next - prev));
            if (!c) goto rollback;
            strlcpy(c->text.text, caps[i].s, sizeof c->text.text);
            wmm_text_apply_template(&c->text, WMM_TPL_SUBTITLE_BAR);
            used_weight += caps[i].len; prev = next; made++;
        }
    }
    for (i = 0; i < nc; i++) kfree(caps[i].s);
    kfree(caps);
    if (status && scap > 0) snprintf(status, (size_t)scap, "%d subtitle clips (%s)", made, method);
    return made;
rollback:
    wmm_track_remove(p, sub_ti);
nomem:
    for (i = 0; i < nc; i++) kfree(caps[i].s);
    kfree(caps);
    wmm_set_err(status, scap, "Could not create subtitle clips");
    return -1;
}

/* ---------------- RIFF/WAV and uncompressed AVI output ---------------- */

typedef struct { uint8_t *d; size_t n, cap; bool ok; } wmm_bytes_t;

static bool wmm_bytes_reserve(wmm_bytes_t *b, size_t extra) {
    size_t need, nc;
    uint8_t *p;
    if (!b->ok) return false;
    if (extra > SIZE_MAX - b->n) { b->ok = false; return false; }
    need = b->n + extra;
    if (need > UINT32_MAX) { b->ok = false; return false; } /* RIFF is 32-bit */
    if (need <= b->cap) return true;
    nc = b->cap ? b->cap : 4096;
    while (nc < need) {
        size_t next = nc + nc / 2 + 1024;
        if (next <= nc || next > UINT32_MAX) { nc = need; break; }
        nc = next;
    }
    p = (uint8_t *)krealloc(b->d, nc);
    if (!p) { b->ok = false; return false; }
    b->d = p; b->cap = nc;
    return true;
}

static size_t wmm_bytes_at(wmm_bytes_t *b, size_t extra) {
    size_t at = b->n;
    if (!wmm_bytes_reserve(b, extra)) return SIZE_MAX;
    memset(b->d + at, 0, extra); b->n += extra;
    return at;
}

static void wmm_bytes_put(wmm_bytes_t *b, const void *p, size_t n) {
    size_t at = wmm_bytes_at(b, n);
    if (at != SIZE_MAX && n) memcpy(b->d + at, p, n);
}

static void wmm_bytes_fourcc(wmm_bytes_t *b, const char s[4]) { wmm_bytes_put(b, s, 4); }
static void wmm_bytes_u16(wmm_bytes_t *b, uint16_t v) { uint8_t p[2]; wmm_wr16(p, v); wmm_bytes_put(b, p, 2); }
static void wmm_bytes_u32(wmm_bytes_t *b, uint32_t v) { uint8_t p[4]; wmm_wr32(p, v); wmm_bytes_put(b, p, 4); }
static void wmm_bytes_patch32(wmm_bytes_t *b, size_t at, uint32_t v) { if (b->ok && at <= b->n && b->n - at >= 4) wmm_wr32(b->d + at, v); else b->ok = false; }
static void wmm_chunk_begin(wmm_bytes_t *b, const char id[4], size_t *size_at) { wmm_bytes_fourcc(b, id); *size_at = wmm_bytes_at(b, 4); }
static void wmm_chunk_end(wmm_bytes_t *b, size_t begin, size_t size_at) {
    if (b->ok) {
        wmm_bytes_patch32(b, size_at, (uint32_t)(b->n - begin - 8));
        if (b->n & 1) wmm_bytes_put(b, "\0", 1);
    }
}
static void wmm_list_begin(wmm_bytes_t *b, const char type[4], size_t *begin, size_t *size_at) {
    *begin = b->n; wmm_chunk_begin(b, "LIST", size_at); wmm_bytes_fourcc(b, type);
}
static void wmm_list_end(wmm_bytes_t *b, size_t begin, size_t size_at) { wmm_chunk_end(b, begin, size_at); }

uint8_t *wmm_export_wav(wmm_proj_t *p, uint32_t *out_size) {
    uint64_t frames64;
    uint32_t frames, data;
    uint8_t *w;
    if (out_size) *out_size = 0;
    if (!p || p->audio_hz < 4000 || p->audio_hz > 192000) return NULL;
    frames64 = (uint64_t)(uint32_t)wmm_proj_duration_ms(p) * (unsigned)p->audio_hz / 1000;
    if (frames64 > (UINT32_MAX - 44u) / 4u) return NULL;
    frames = (uint32_t)frames64; data = frames * 4;
    w = (uint8_t *)kzalloc((size_t)data + 44);
    if (!w) return NULL;
    memcpy(w, "RIFF", 4); wmm_wr32(w + 4, 36 + data); memcpy(w + 8, "WAVEfmt ", 8);
    wmm_wr32(w + 16, 16); wmm_wr16(w + 20, 1); wmm_wr16(w + 22, 2);
    wmm_wr32(w + 24, (uint32_t)p->audio_hz); wmm_wr32(w + 28, (uint32_t)p->audio_hz * 4);
    wmm_wr16(w + 32, 4); wmm_wr16(w + 34, 16); memcpy(w + 36, "data", 4); wmm_wr32(w + 40, data);
    if (frames) wmm_mix_audio(p, (int16_t *)(void *)(w + 44), (int)frames, 0);
    if (out_size) *out_size = data + 44;
    return w;
}

static void wmm_avih(wmm_bytes_t *b, int w, int h, int fps, uint32_t frames, uint32_t audio_frames, int hz, uint32_t frame_bytes) {
    size_t begin = b->n, sz;
    wmm_chunk_begin(b, "avih", &sz);
    wmm_bytes_u32(b, (uint32_t)(1000000 / fps)); wmm_bytes_u32(b, frame_bytes * (uint32_t)fps + (uint32_t)hz * 4);
    wmm_bytes_u32(b, 0); wmm_bytes_u32(b, 0x10); wmm_bytes_u32(b, frames); wmm_bytes_u32(b, 0);
    wmm_bytes_u32(b, audio_frames ? 2 : 1); wmm_bytes_u32(b, frame_bytes); wmm_bytes_u32(b, (uint32_t)w); wmm_bytes_u32(b, (uint32_t)h);
    wmm_bytes_u32(b, 0); wmm_bytes_u32(b, 0); wmm_bytes_u32(b, 0); wmm_bytes_u32(b, 0);
    wmm_chunk_end(b, begin, sz);
}

static void wmm_video_stream(wmm_bytes_t *b, int w, int h, int fps, uint32_t frames, uint32_t frame_bytes) {
    size_t list, lsz, begin, sz;
    wmm_list_begin(b, "strl", &list, &lsz);
    begin = b->n; wmm_chunk_begin(b, "strh", &sz);
    wmm_bytes_fourcc(b, "vids"); wmm_bytes_fourcc(b, "DIB "); wmm_bytes_u32(b, 0); wmm_bytes_u32(b, 0);
    wmm_bytes_u32(b, 0); wmm_bytes_u32(b, 1); wmm_bytes_u32(b, (uint32_t)fps); wmm_bytes_u32(b, 0);
    wmm_bytes_u32(b, frames); wmm_bytes_u32(b, frame_bytes); wmm_bytes_u32(b, 0xFFFFFFFFu); wmm_bytes_u32(b, 0);
    wmm_bytes_u16(b, 0); wmm_bytes_u16(b, 0); wmm_bytes_u16(b, (uint16_t)w); wmm_bytes_u16(b, (uint16_t)h);
    wmm_chunk_end(b, begin, sz);
    begin = b->n; wmm_chunk_begin(b, "strf", &sz);
    wmm_bytes_u32(b, 40); wmm_bytes_u32(b, (uint32_t)w); wmm_bytes_u32(b, (uint32_t)h);
    wmm_bytes_u16(b, 1); wmm_bytes_u16(b, 24); wmm_bytes_u32(b, 0); wmm_bytes_u32(b, frame_bytes);
    wmm_bytes_u32(b, 2835); wmm_bytes_u32(b, 2835); wmm_bytes_u32(b, 0); wmm_bytes_u32(b, 0);
    wmm_chunk_end(b, begin, sz); wmm_list_end(b, list, lsz);
}

static void wmm_audio_stream(wmm_bytes_t *b, int hz, uint32_t frames) {
    size_t list, lsz, begin, sz;
    wmm_list_begin(b, "strl", &list, &lsz);
    begin = b->n; wmm_chunk_begin(b, "strh", &sz);
    wmm_bytes_fourcc(b, "auds"); wmm_bytes_u32(b, 0); wmm_bytes_u32(b, 0); wmm_bytes_u32(b, 0);
    wmm_bytes_u32(b, 0); wmm_bytes_u32(b, 1); wmm_bytes_u32(b, (uint32_t)hz); wmm_bytes_u32(b, 0);
    wmm_bytes_u32(b, frames); wmm_bytes_u32(b, 4096); wmm_bytes_u32(b, 0xFFFFFFFFu); wmm_bytes_u32(b, 4);
    wmm_bytes_u32(b, 0);
    wmm_chunk_end(b, begin, sz);
    begin = b->n; wmm_chunk_begin(b, "strf", &sz);
    wmm_bytes_u16(b, 1); wmm_bytes_u16(b, 2); wmm_bytes_u32(b, (uint32_t)hz); wmm_bytes_u32(b, (uint32_t)hz * 4);
    wmm_bytes_u16(b, 4); wmm_bytes_u16(b, 16); wmm_chunk_end(b, begin, sz); wmm_list_end(b, list, lsz);
}

uint8_t *wmm_export_avi(wmm_proj_t *p, int w, int h, int fps, uint32_t *out_size,
                        void (*prog)(int pct, void *ctx), void *ctx) {
    wmm_bytes_t b;
    uint64_t frames64, audio64;
    uint32_t frames, audio_frames = 0, row, frame_bytes, i;
    size_t riff, riffsz, hdrl, hdrlsz, movi, movisz, idx, idzsz;
    uint32_t *index = NULL, ni = 0;
    uint32_t *pixels = NULL;
    int16_t *audio = NULL;
    if (out_size) *out_size = 0;
    memset(&b, 0, sizeof b); b.ok = true;
    if (!p || !wmm_pixels_ok(w, h) || w > 32767 || h > 32767 || fps <= 0 || fps > 120 ||
        p->audio_hz < 4000 || p->audio_hz > 192000) return NULL;
    frames64 = ((uint64_t)(uint32_t)wmm_proj_duration_ms(p) * (unsigned)fps + 999) / 1000;
    audio64 = (uint64_t)(uint32_t)wmm_proj_duration_ms(p) * (unsigned)p->audio_hz / 1000;
    if (!frames64 || frames64 > INT_MAX || audio64 > (UINT32_MAX - 44u) / 4u) return NULL;
    frames = (uint32_t)frames64; audio_frames = (uint32_t)audio64;
    row = ((uint32_t)w * 3u + 3u) & ~3u;
    if ((uint64_t)row * h > UINT32_MAX || (uint64_t)(row * (uint32_t)h) * fps > UINT32_MAX - (uint32_t)p->audio_hz * 4) return NULL;
    frame_bytes = row * (uint32_t)h;
    if (!wmm_size_mul((size_t)frames + (audio_frames ? 1 : 0), 4 * sizeof(uint32_t), &(size_t){0})) return NULL;
    index = (uint32_t *)kmalloc((size_t)(frames + (audio_frames ? 1 : 0)) * 4 * sizeof(uint32_t));
    pixels = (uint32_t *)kmalloc((size_t)w * h * sizeof *pixels);
    if (audio_frames) audio = (int16_t *)kmalloc((size_t)audio_frames * 4);
    if (!index || !pixels || (audio_frames && !audio)) goto fail;
    if (prog) prog(0, ctx);
    riff = b.n; wmm_chunk_begin(&b, "RIFF", &riffsz); wmm_bytes_fourcc(&b, "AVI ");
    wmm_list_begin(&b, "hdrl", &hdrl, &hdrlsz);
    wmm_avih(&b, w, h, fps, frames, audio_frames, p->audio_hz, frame_bytes);
    wmm_video_stream(&b, w, h, fps, frames, frame_bytes);
    if (audio_frames) wmm_audio_stream(&b, p->audio_hz, audio_frames);
    wmm_list_end(&b, hdrl, hdrlsz);
    wmm_list_begin(&b, "movi", &movi, &movisz);
    for (i = 0; i < frames && b.ok; i++) {
        size_t chunk = b.n, sz;
        int x, y;
        wmm_chunk_begin(&b, "00db", &sz);
        wmm_render_frame(p, pixels, w, h, (int32_t)MIN((int64_t)INT32_MAX, (int64_t)i * 1000 / fps));
        for (y = h - 1; y >= 0; y--) {
            for (x = 0; x < w; x++) {
                uint32_t c = pixels[(size_t)y * w + x]; uint8_t rgb[3];
                rgb[0] = (uint8_t)C_B(c); rgb[1] = (uint8_t)C_G(c); rgb[2] = (uint8_t)C_R(c);
                wmm_bytes_put(&b, rgb, 3);
            }
            wmm_bytes_put(&b, "\0\0\0", row - (uint32_t)w * 3u);
        }
        wmm_chunk_end(&b, chunk, sz);
        index[ni * 4] = 0; index[ni * 4 + 1] = (uint32_t)(chunk - movi - 8);
        index[ni * 4 + 2] = frame_bytes; index[ni * 4 + 3] = 0x10; ni++;
        if (prog) prog((int)((uint64_t)i * 95 / frames), ctx);
    }
    if (audio_frames && b.ok) {
        size_t chunk = b.n, sz;
        uint32_t f;
        wmm_chunk_begin(&b, "01wb", &sz);
        wmm_mix_audio(p, audio, (int)audio_frames, 0);
        for (f = 0; f < audio_frames * 2; f++) wmm_bytes_u16(&b, (uint16_t)audio[f]);
        wmm_chunk_end(&b, chunk, sz);
        index[ni * 4] = 0; index[ni * 4 + 1] = (uint32_t)(chunk - movi - 8);
        index[ni * 4 + 2] = audio_frames * 4; index[ni * 4 + 3] = 0; ni++;
    }
    wmm_list_end(&b, movi, movisz);
    idx = b.n; wmm_chunk_begin(&b, "idx1", &idzsz);
    for (i = 0; i < ni; i++) {
        char id[4] = { '0', (char)(i < frames ? '0' : '1'), (char)(i < frames ? 'd' : 'w'), (char)(i < frames ? 'b' : 'b') };
        wmm_bytes_fourcc(&b, id); wmm_bytes_u32(&b, index[i * 4]); wmm_bytes_u32(&b, index[i * 4 + 1]);
        wmm_bytes_u32(&b, index[i * 4 + 2]); wmm_bytes_u32(&b, index[i * 4 + 3]);
    }
    wmm_chunk_end(&b, idx, idzsz); wmm_chunk_end(&b, riff, riffsz);
    if (!b.ok) goto fail;
    kfree(index); kfree(pixels); kfree(audio);
    if (prog) prog(100, ctx);
    if (out_size) *out_size = (uint32_t)b.n;
    return b.d;
fail:
    kfree(index); kfree(pixels); kfree(audio); kfree(b.d);
    return NULL;
}

/* Compressed/container exporters live in wmm_export.c. */

/* ---------------- Text project serialization ---------------- */

static void wmm_text_put(wmm_bytes_t *b, const char *s) { size_t n = strlen(s); wmm_bytes_put(b, s, n); }
static void wmm_text_fmt(wmm_bytes_t *b, const char *fmt, ...) {
    char tmp[2048];
    va_list ap;
    int n;
    va_start(ap, fmt); n = vsnprintf(tmp, sizeof tmp, fmt, ap); va_end(ap);
    if (n < 0 || (size_t)n >= sizeof tmp) { b->ok = false; return; }
    wmm_bytes_put(b, tmp, (size_t)n);
}

static void wmm_hex_string(wmm_bytes_t *b, const char *s) {
    static const char hex[] = "0123456789ABCDEF";
    size_t n = strlen(s), i, at;
    if (!n) { wmm_text_put(b, "-"); return; }
    if (n > (SIZE_MAX - b->n) / 2) { b->ok = false; return; }
    at = wmm_bytes_at(b, n * 2);
    if (at == SIZE_MAX) return;
    for (i = 0; i < n; i++) { b->d[at + i * 2] = hex[(uint8_t)s[i] >> 4]; b->d[at + i * 2 + 1] = hex[(uint8_t)s[i] & 15]; }
}

static void wmm_hex_bytes(wmm_bytes_t *b, const uint8_t *p, size_t n, int unit) {
    static const char hex[] = "0123456789ABCDEF";
    size_t i, at;
    if (!n) { wmm_text_put(b, "-"); return; }
    if (n > SIZE_MAX / (size_t)(unit * 2)) { b->ok = false; return; }
    at = wmm_bytes_at(b, n * (size_t)unit * 2);
    if (at == SIZE_MAX) return;
    for (i = 0; i < n; i++) {
        int j;
        for (j = 0; j < unit; j++) {
            uint8_t v = p[i * (size_t)unit + j];
            b->d[at + (i * (size_t)unit + j) * 2] = hex[v >> 4];
            b->d[at + (i * (size_t)unit + j) * 2 + 1] = hex[v & 15];
        }
    }
}

char *wmm_proj_serialize(const wmm_proj_t *p, uint32_t *out_size) {
    wmm_bytes_t b;
    int ti, ci, i, j;
    if (out_size) *out_size = 0;
    if (!p) return NULL;
    memset(&b, 0, sizeof b); b.ok = true;
    wmm_text_put(&b, "WMM_PROJECT 1\nP ");
    wmm_text_fmt(&b, "%d %d %d %d ", p->width, p->height, p->fps, p->audio_hz);
    wmm_hex_string(&b, p->name); wmm_text_put(&b, " "); wmm_hex_string(&b, p->path); wmm_text_put(&b, "\n");
    for (i = 0; i < p->nassets; i++) {
        const wmm_asset_t *a = &p->assets[i];
        wmm_text_fmt(&b, "A %d %d %d %d %d %d %d %u %d %d %d ", a->id, a->kind, a->width, a->height,
                     a->duration_ms, a->fps > 0 && a->fps <= 240 ? (int)(a->fps * 1000.0f) : 0, a->snd_rate, a->raw_vid_len, a->is_avi ? 1 : 0,
                     a->avi_frames, a->avi_bpp);
        wmm_hex_string(&b, a->name); wmm_text_put(&b, " "); wmm_hex_string(&b, a->path); wmm_text_put(&b, "\n");
        if (a->img && a->img->px && wmm_pixels_ok(a->img->w, a->img->h) && a->img->stride >= a->img->w) {
            int y, x;
            wmm_text_fmt(&b, "I %d %d ", a->id, a->img->w * a->img->h);
            for (y = 0; y < a->img->h; y++) for (x = 0; x < a->img->w; x++) {
                uint32_t v = a->img->px[(size_t)y * a->img->stride + x];
                uint8_t le[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
                wmm_hex_bytes(&b, le, 1, 4);
            }
            wmm_text_put(&b, "\n");
        }
        if (a->snd && a->snd->pcm && a->snd->frames) {
            wmm_text_fmt(&b, "S %d %u ", a->id, a->snd->frames);
            wmm_hex_bytes(&b, (const uint8_t *)a->snd->pcm, a->snd->frames, 4); wmm_text_put(&b, "\n");
        }
        if (a->raw_vid && a->raw_vid_len) {
            wmm_text_fmt(&b, "V %d ", a->id); wmm_hex_bytes(&b, a->raw_vid, a->raw_vid_len, 1); wmm_text_put(&b, "\n");
        }
        for (j = 0; j < a->avi_frames; j++) wmm_text_fmt(&b, "N %d %u %u\n", a->id, a->avi_offsets[j], a->avi_sizes[j]);
    }
    for (ti = 0; ti < p->ntracks; ti++) {
        const wmm_track_t *t = &p->tracks[ti];
        wmm_text_fmt(&b, "T %d %d %d %d %d %d %d %d %d ", t->id, t->kind, t->muted, t->solo, t->locked,
                     t->blend, t->opacity, t->volume, t->pan);
        wmm_hex_string(&b, t->name); wmm_text_put(&b, "\n");
        for (ci = 0; ci < t->nclips; ci++) {
            const wmm_clip_t *c = &t->clips[ci];
            wmm_text_fmt(&b, "C %d %d %d %d %d %d %d %d %d %u %u %d %d %d %d %d %u %d %d %d %d ",
                         c->id, c->group_id, c->kind, c->asset_id, c->audio_muted, c->start_ms, c->duration_ms,
                         c->trim_in_ms, c->gen_kind, c->gen_col1, c->gen_col2, c->gen_speed, c->tr_in, c->tr_out,
                         c->tr_in_ms, c->tr_out_ms, c->tr_color, c->blend, c->opacity, c->volume, c->pan);
            wmm_hex_string(&b, c->name); wmm_text_put(&b, "\nX ");
            wmm_text_fmt(&b, "%d %d %d %d %d %d %d %u %u %u %d %u %d %u %d %u %d %u %d %u ",
                         c->text.anim, c->text.font_size, c->text.bold, c->text.align, c->text.pos_y, c->text.fill_mode,
                         c->text.outline_px, c->text.color1, c->text.color2, c->text.outline_col, c->text.inner_shadow,
                         c->text.inner_shadow_col, c->text.inner_glow, c->text.inner_glow_col, c->text.outer_glow_px,
                         c->text.outer_glow_col, c->text.outer_shadow_px, c->text.outer_shadow_col, c->text.bg_bar,
                         c->text.bg_bar_col);
            wmm_hex_string(&b, c->text.text); wmm_text_put(&b, " "); wmm_hex_string(&b, c->text.subtext); wmm_text_put(&b, "\n");
            for (j = 0; j < c->npc_kfs; j++) {
                const wmm_pc_kf_t *k = &c->pc_kfs[j];
                wmm_text_fmt(&b, "K %d %d %d %d %d %d\n", c->id, k->time_ms, k->x, k->y, k->zoom, k->rot_deg);
            }
            for (j = 0; j < c->nfx; j++) {
                const wmm_fx_inst_t *f = &c->fx[j];
                int k;
                wmm_text_fmt(&b, "F %d %d %d %u %d %d %d\n", c->id, f->kind, f->enabled, f->color, f->p1, f->p2, f->p3);
                for (k = 0; k < f->nkfs; k++) wmm_text_fmt(&b, "E %d %d %d %d %d %d\n", c->id, j, f->kfs[k].time_ms,
                                                             f->kfs[k].p1, f->kfs[k].p2, f->kfs[k].p3);
            }
        }
    }
    wmm_text_put(&b, "END\n");
    if (!b.ok || b.n >= UINT32_MAX || !wmm_bytes_reserve(&b, 1)) { kfree(b.d); return NULL; }
    b.d[b.n] = 0;
    if (out_size) *out_size = (uint32_t)b.n;
    return (char *)b.d;
}

/* Strict token readers. No locale, scanf, floating point or signed overflow. */
static char *wmm_token(char **s) {
    char *p = *s, *r;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) { *s = p; return NULL; }
    r = p;
    while (*p && *p != ' ' && *p != '\t') p++;
    if (*p) *p++ = 0;
    *s = p;
    return r;
}

static bool wmm_int(const char *s, int32_t *out) {
    bool neg = false;
    uint32_t v = 0, limit;
    if (!s || !*s) return false;
    if (*s == '-') { neg = true; s++; }
    if (!*s) return false;
    limit = neg ? 2147483648u : 2147483647u;
    for (; *s; s++) {
        unsigned d;
        if (*s < '0' || *s > '9') return false;
        d = (unsigned)(*s - '0');
        if (v > (limit - d) / 10) return false;
        v = v * 10 + d;
    }
    *out = neg ? (v == 2147483648u ? INT32_MIN : -(int32_t)v) : (int32_t)v;
    return true;
}

static bool wmm_uint(const char *s, uint32_t *out) {
    uint32_t v = 0;
    if (!s || !*s) return false;
    for (; *s; s++) {
        unsigned d;
        if (*s < '0' || *s > '9') return false;
        d = (unsigned)(*s - '0');
        if (v > (UINT32_MAX - d) / 10) return false;
        v = v * 10 + d;
    }
    *out = v; return true;
}

static int wmm_hexval(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

static bool wmm_unhex_string(char *dst, size_t cap, const char *s) {
    size_t n, i;
    if (!s || !dst || !cap) return false;
    if (!strcmp(s, "-")) { dst[0] = 0; return true; }
    n = strlen(s);
    if ((n & 1) || n / 2 >= cap) return false;
    for (i = 0; i < n / 2; i++) {
        int a = wmm_hexval((uint8_t)s[i * 2]), b = wmm_hexval((uint8_t)s[i * 2 + 1]);
        if (a < 0 || b < 0 || (!a && !b)) return false;
        dst[i] = (char)(a << 4 | b);
    }
    dst[n / 2] = 0; return true;
}

static bool wmm_unhex_bytes(const char *s, uint8_t *dst, size_t bytes) {
    size_t i;
    if (bytes == 0) return s && !strcmp(s, "-");
    if (!s || bytes > SIZE_MAX / 2 || strlen(s) != bytes * 2) return false;
    for (i = 0; i < bytes; i++) {
        int a = wmm_hexval((uint8_t)s[i * 2]), b = wmm_hexval((uint8_t)s[i * 2 + 1]);
        if (a < 0 || b < 0) return false;
        dst[i] = (uint8_t)(a << 4 | b);
    }
    return true;
}

static bool wmm_next_i(char **s, int32_t *v) { return wmm_int(wmm_token(s), v); }
static bool wmm_next_u(char **s, uint32_t *v) { return wmm_uint(wmm_token(s), v); }
static bool wmm_bool_value(int32_t v) { return v == 0 || v == 1; }

static bool wmm_id_used(const wmm_proj_t *p, int id) {
    int i;
    if (id <= 0) return true;
    for (i = 0; i < p->nassets; i++) if (p->assets[i].id == id) return true;
    for (i = 0; i < p->ntracks; i++) {
        int j;
        if (p->tracks[i].id == id) return true;
        for (j = 0; j < p->tracks[i].nclips; j++) if (p->tracks[i].clips[j].id == id) return true;
    }
    return false;
}

bool wmm_proj_deserialize(wmm_proj_t *p, const char *txt, uint32_t len) {
    wmm_proj_t q = { 0 };
    char *copy = NULL, *line;
    uint32_t at = 0;
    bool project = false, header = false, ended = false, ok = false;
    int max_id = 0, max_group = 0, i;
    if (!p || !txt || len == 0 || len > 256u * 1024u * 1024u) return false;
    copy = (char *)kmalloc((size_t)len + 1);
    if (!copy) return false;
    memcpy(copy, txt, len); copy[len] = 0;
    if (strlen(copy) != len) goto done; /* embedded NUL */
    wmm_proj_basics(&q, 44100);
    while (at < len) {
        uint32_t start = at;
        char *s, *tag;
        while (at < len && copy[at] != '\n') at++;
        line = copy + start;
        if (at < len) copy[at++] = 0;
        if (*line && line[strlen(line) - 1] == '\r') line[strlen(line) - 1] = 0;
        s = line; tag = wmm_token(&s);
        if (!tag || tag[0] == '#') continue;
        if (ended || (!project && strcmp(tag, "WMM_PROJECT")) ||
            (strcmp(tag, "WMM_PROJECT") && strcmp(tag, "P") && !header)) goto done;
        if (!strcmp(tag, "WMM_PROJECT")) {
            char *v = wmm_token(&s);
            if (project || !v || strcmp(v, "1") || wmm_token(&s)) goto done;
            project = true;
        } else if (!strcmp(tag, "P")) {
            int32_t w, h, fps, hz;
            char *name, *path;
            if (!project || header || q.ntracks || q.nassets || !wmm_next_i(&s, &w) || !wmm_next_i(&s, &h) ||
                !wmm_next_i(&s, &fps) || !wmm_next_i(&s, &hz) || !wmm_pixels_ok(w, h) || fps < 1 || fps > 240 ||
                hz < 4000 || hz > 192000) goto done;
            name = wmm_token(&s); path = wmm_token(&s);
            if (!wmm_unhex_string(q.name, sizeof q.name, name) || !wmm_unhex_string(q.path, sizeof q.path, path) || wmm_token(&s)) goto done;
            q.width = w; q.height = h; q.fps = fps; q.audio_hz = hz; header = true;
        } else if (!strcmp(tag, "A")) {
            int32_t id, kind, w, h, dur, fps_m, rate, avi, nfr, bpp;
            uint32_t raw;
            char *name, *path;
            wmm_asset_t *a;
            if (!wmm_next_i(&s, &id) || !wmm_next_i(&s, &kind) || !wmm_next_i(&s, &w) || !wmm_next_i(&s, &h) ||
                !wmm_next_i(&s, &dur) || !wmm_next_i(&s, &fps_m) || !wmm_next_i(&s, &rate) || !wmm_next_u(&s, &raw) ||
                !wmm_next_i(&s, &avi) || !wmm_next_i(&s, &nfr) || !wmm_next_i(&s, &bpp) || wmm_id_used(&q, id) ||
                kind < 0 || kind > 2 || dur < 0 || raw > len / 2 || fps_m < 0 || fps_m > 240000 || (rate && (rate < 4000 || rate > 192000)) ||
                !wmm_bool_value(avi) || nfr < 0 || nfr > 10000000 || (bpp != 0 && bpp != 24 && bpp != 32) ||
                (w && h && !wmm_pixels_ok(w, h))) goto done;
            name = wmm_token(&s); path = wmm_token(&s);
            a = wmm_asset_new(&q, name);
            if (!a) goto done;
            a->id = id; q.next_id--; /* metadata ID replaces the temporary one */
            if (!wmm_unhex_string(a->name, sizeof a->name, name) || !wmm_unhex_string(a->path, sizeof a->path, path) || wmm_token(&s)) goto done;
            a->kind = kind; a->width = w; a->height = h; a->duration_ms = dur; a->fps = fps_m / 1000.0f;
            a->snd_rate = rate; a->raw_vid_len = raw; a->is_avi = avi != 0; a->avi_frames = nfr; a->avi_bpp = bpp;
            if (nfr) {
                size_t bytes = (size_t)nfr * sizeof(uint32_t);
                a->avi_offsets = (uint32_t *)kzalloc(bytes); a->avi_sizes = (uint32_t *)kzalloc(bytes);
                if (!a->avi_offsets || !a->avi_sizes) goto done;
                /* Until N records fill them, zero is a valid count marker in a
                 * parallel convention kept in avi_sizes; V validates raw size. */
            }
            if (id > max_id) max_id = id;
        } else if (!strcmp(tag, "I")) {
            int32_t id, count; wmm_asset_t *a; char *hex; int x, y; size_t bytes;
            if (!wmm_next_i(&s, &id) || !wmm_next_i(&s, &count) || count <= 0 || !(a = wmm_asset_find(&q, id)) || a->img ||
                !wmm_pixels_ok(a->width, a->height) || count != a->width * a->height) goto done;
            hex = wmm_token(&s); a->img = canvas_new(a->width, a->height);
            if (!a->img || !wmm_size_mul((size_t)count, 4, &bytes) || !wmm_unhex_bytes(hex, (uint8_t *)a->img->px, bytes) || wmm_token(&s)) goto done;
            for (y = 0; y < a->height; y++) for (x = 0; x < a->width; x++) {
                uint32_t v = wmm_rd32((uint8_t *)a->img->px + ((size_t)y * a->width + x) * 4);
                a->img->px[(size_t)y * a->img->stride + x] = v;
            }
        } else if (!strcmp(tag, "S")) {
            int32_t id; uint32_t frames; wmm_asset_t *a; char *hex; uint32_t f;
            if (!wmm_next_i(&s, &id) || !wmm_next_u(&s, &frames) || !frames || frames > len / 4 ||
                !(a = wmm_asset_find(&q, id)) || a->snd || !a->snd_rate) goto done;
            hex = wmm_token(&s); a->snd = wmm_sound_alloc(frames);
            if (!a->snd || !wmm_unhex_bytes(hex, (uint8_t *)a->snd->pcm, (size_t)frames * 4) || wmm_token(&s)) goto done;
            for (f = 0; f < frames * 2; f++) a->snd->pcm[f] = (int16_t)wmm_rd16((uint8_t *)a->snd->pcm + f * 2);
            wmm_make_peaks(a);
        } else if (!strcmp(tag, "V")) {
            int32_t id; wmm_asset_t *a; char *hex;
            if (!wmm_next_i(&s, &id) || !(a = wmm_asset_find(&q, id)) || a->raw_vid || !a->raw_vid_len) goto done;
            hex = wmm_token(&s); a->raw_vid = (uint8_t *)kmalloc(a->raw_vid_len);
            if (!a->raw_vid || !wmm_unhex_bytes(hex, a->raw_vid, a->raw_vid_len) || wmm_token(&s)) goto done;
        } else if (!strcmp(tag, "N")) {
            int32_t id; uint32_t off, size; wmm_asset_t *a; int n = 0;
            if (!wmm_next_i(&s, &id) || !wmm_next_u(&s, &off) || !wmm_next_u(&s, &size) || wmm_token(&s) ||
                !(a = wmm_asset_find(&q, id)) || !a->avi_offsets || !a->avi_sizes) goto done;
            /* Offset zero is possible, so use a nonzero size as the fill marker;
             * malformed zero-sized frames are rejected. */
            if (!size) goto done;
            while (n < a->avi_frames && a->avi_sizes[n]) n++;
            if (n >= a->avi_frames || (a->raw_vid && (off > a->raw_vid_len || size > a->raw_vid_len - off))) goto done;
            a->avi_offsets[n] = off; a->avi_sizes[n] = size;
        } else if (!strcmp(tag, "T")) {
            int32_t id, kind, mute, solo, locked, blend, opacity, volume, pan, idx; char *name; wmm_track_t *t;
            if (!wmm_next_i(&s, &id) || !wmm_next_i(&s, &kind) || !wmm_next_i(&s, &mute) || !wmm_next_i(&s, &solo) ||
                !wmm_next_i(&s, &locked) || !wmm_next_i(&s, &blend) || !wmm_next_i(&s, &opacity) || !wmm_next_i(&s, &volume) ||
                !wmm_next_i(&s, &pan) || wmm_id_used(&q, id) || (kind != 0 && kind != 1) || !wmm_bool_value(mute) ||
                !wmm_bool_value(solo) || !wmm_bool_value(locked) || blend < 0 || blend >= WMM_BLEND_COUNT ||
                opacity < 0 || opacity > 255 || volume < 0 || volume > 200 || pan < -100 || pan > 100) goto done;
            name = wmm_token(&s); idx = wmm_track_add(&q, kind, name);
            if (idx < 0) goto done;
            t = &q.tracks[idx]; t->id = id; q.next_id--;
            if (!wmm_unhex_string(t->name, sizeof t->name, name) || wmm_token(&s)) goto done;
            t->muted = mute; t->solo = solo; t->locked = locked; t->blend = blend; t->opacity = opacity; t->volume = volume; t->pan = pan;
            if (id > max_id) max_id = id;
        } else if (!strcmp(tag, "C")) {
            int32_t v[21], id; char *name; wmm_clip_t *c; int ti = q.ntracks - 1;
            for (i = 0; i < 21; i++) {
                if (i == 9 || i == 10 || i == 16) {
                    uint32_t u;
                    if (!wmm_next_u(&s, &u)) goto done;
                    v[i] = (int32_t)u;
                } else if (!wmm_next_i(&s, &v[i])) goto done;
            }
            id = v[0];
            if (ti < 0 || wmm_id_used(&q, id) || v[1] < 0 || v[2] < 0 || v[2] > 2 || v[3] < 0 || !wmm_bool_value(v[4]) ||
                v[5] < 0 || v[6] <= 0 || (int64_t)v[5] + v[6] > INT32_MAX || v[7] < 0 || v[8] < 0 || v[8] >= WMM_GEN_COUNT ||
                v[11] < 0 || v[11] > 1000 || v[12] < 0 || v[12] >= WMM_TR_COUNT || v[13] < 0 || v[13] >= WMM_TR_COUNT ||
                v[14] < 0 || v[15] < 0 || v[17] < 0 || v[17] >= WMM_BLEND_COUNT || v[18] < 0 || v[18] > 255 ||
                v[19] < 0 || v[19] > 200 || v[20] < -100 || v[20] > 100 || (v[3] && !wmm_asset_find(&q, v[3]))) goto done;
            name = wmm_token(&s); c = wmm_clip_add(&q, ti, v[2], name, v[5], v[6]);
            if (!c) goto done;
            c->id = id; q.next_id--;
            if (!wmm_unhex_string(c->name, sizeof c->name, name) || wmm_token(&s)) goto done;
            c->group_id = v[1]; c->asset_id = v[3]; c->audio_muted = v[4]; c->trim_in_ms = v[7]; c->gen_kind = v[8];
            c->gen_col1 = (uint32_t)v[9]; c->gen_col2 = (uint32_t)v[10]; c->gen_speed = v[11]; c->tr_in = v[12]; c->tr_out = v[13];
            c->tr_in_ms = v[14]; c->tr_out_ms = v[15]; c->tr_color = (uint32_t)v[16]; c->blend = v[17];
            c->opacity = v[18]; c->volume = v[19]; c->pan = v[20];
            if (v[1] > max_group) max_group = v[1]; if (id > max_id) max_id = id;
        } else if (!strcmp(tag, "X")) {
            wmm_clip_t *c; int32_t v[20]; char *text, *sub;
            if (q.ntracks <= 0 || q.tracks[q.ntracks - 1].nclips <= 0) goto done;
            c = &q.tracks[q.ntracks - 1].clips[q.tracks[q.ntracks - 1].nclips - 1];
            for (i = 0; i < 20; i++) {
                if (i == 7 || i == 8 || i == 9 || i == 11 || i == 13 || i == 15 || i == 17 || i == 19) {
                    uint32_t u;
                    if (!wmm_next_u(&s, &u)) goto done;
                    v[i] = (int32_t)u;
                } else if (!wmm_next_i(&s, &v[i])) goto done;
            }
            text = wmm_token(&s); sub = wmm_token(&s);
            if (v[0] < 0 || v[0] >= WMM_TANIM_COUNT || v[1] < 1 || v[1] > 512 || !wmm_bool_value(v[2]) || v[3] < 0 || v[3] > 2 ||
                v[4] < 0 || v[4] > 1000 || v[5] < 0 || v[5] > 2 || v[6] < 0 || v[6] > 64 || !wmm_bool_value(v[10]) ||
                !wmm_bool_value(v[12]) || v[14] < 0 || v[14] > 64 || v[16] < 0 || v[16] > 64 || !wmm_bool_value(v[18]) ||
                !wmm_unhex_string(c->text.text, sizeof c->text.text, text) || !wmm_unhex_string(c->text.subtext, sizeof c->text.subtext, sub) || wmm_token(&s)) goto done;
            c->text.anim = v[0]; c->text.font_size = v[1]; c->text.bold = v[2]; c->text.align = v[3]; c->text.pos_y = v[4]; c->text.fill_mode = v[5];
            c->text.outline_px = v[6]; c->text.color1 = (uint32_t)v[7]; c->text.color2 = (uint32_t)v[8]; c->text.outline_col = (uint32_t)v[9]; c->text.inner_shadow = v[10];
            c->text.inner_shadow_col = (uint32_t)v[11]; c->text.inner_glow = v[12]; c->text.inner_glow_col = (uint32_t)v[13]; c->text.outer_glow_px = v[14];
            c->text.outer_glow_col = (uint32_t)v[15]; c->text.outer_shadow_px = v[16]; c->text.outer_shadow_col = (uint32_t)v[17]; c->text.bg_bar = v[18]; c->text.bg_bar_col = (uint32_t)v[19];
        } else if (!strcmp(tag, "K")) {
            int32_t id, tm, x, y, zoom, rot; wmm_clip_t *c;
            if (!wmm_next_i(&s, &id) || !wmm_next_i(&s, &tm) || !wmm_next_i(&s, &x) || !wmm_next_i(&s, &y) ||
                !wmm_next_i(&s, &zoom) || !wmm_next_i(&s, &rot) || wmm_token(&s) || !(c = wmm_clip_find(&q, id, NULL, NULL)) ||
                !wmm_clip_add_pc_kf(c, tm, x, y, zoom, rot)) goto done;
        } else if (!strcmp(tag, "F")) {
            int32_t id, kind, enabled, p1, p2, p3; uint32_t color; wmm_clip_t *c; wmm_fx_inst_t *f;
            if (!wmm_next_i(&s, &id) || !wmm_next_i(&s, &kind) || !wmm_next_i(&s, &enabled) || !wmm_next_u(&s, &color) ||
                !wmm_next_i(&s, &p1) || !wmm_next_i(&s, &p2) || !wmm_next_i(&s, &p3) || wmm_token(&s) || !wmm_bool_value(enabled) ||
                !(c = wmm_clip_find(&q, id, NULL, NULL)) || !(f = wmm_clip_add_fx(c, kind))) goto done;
            f->enabled = enabled; f->color = color; f->p1 = p1; f->p2 = p2; f->p3 = p3;
        } else if (!strcmp(tag, "E")) {
            int32_t id, fi, tm, p1, p2, p3; wmm_clip_t *c;
            if (!wmm_next_i(&s, &id) || !wmm_next_i(&s, &fi) || !wmm_next_i(&s, &tm) || !wmm_next_i(&s, &p1) ||
                !wmm_next_i(&s, &p2) || !wmm_next_i(&s, &p3) || wmm_token(&s) || !(c = wmm_clip_find(&q, id, NULL, NULL)) ||
                fi < 0 || fi >= c->nfx || !wmm_fx_add_kf(&c->fx[fi], tm, p1, p2, p3)) goto done;
        } else if (!strcmp(tag, "END")) {
            if (wmm_token(&s)) goto done;
            ended = true;
        } else goto done;
    }
    if (!project || !header || !ended) goto done;
    for (i = 0; i < q.nassets; i++) {
        wmm_asset_t *a = &q.assets[i];
        if (a->raw_vid_len && !a->raw_vid) goto done;
        if (a->avi_frames) {
            int j;
            if (!a->raw_vid || !a->avi_offsets || !a->avi_sizes) goto done;
            for (j = 0; j < a->avi_frames; j++) if (!a->avi_sizes[j] || a->avi_offsets[j] > a->raw_vid_len ||
                a->avi_sizes[j] > a->raw_vid_len - a->avi_offsets[j]) goto done;
        }
#ifndef WMM_HOST_TEST
        if (a->kind == WMM_ASSET_VIDEO && a->raw_vid && !a->is_avi) {
            int w = 0, h = 0; float fps = 0;
            a->mvid = mvid_open(a->raw_vid, a->raw_vid_len, &w, &h, &fps);
            if (!a->mvid || w != a->width || h != a->height) goto done;
            if (a->fps <= 0) a->fps = fps;
        }
#endif
    }
    q.next_id = max_id == INT_MAX ? INT_MAX : max_id + 1;
    q.next_group_id = max_group == INT_MAX ? INT_MAX : max_group + 1;
    if (q.next_id <= 1) q.next_id = 1;
    wmm_proj_free(p); *p = q; memset(&q, 0, sizeof q);
    ok = true;
done:
    if (!ok) wmm_proj_free(&q);
    kfree(copy);
    return ok;
}

/* ---------------- Deterministic synthetic capture sources ---------------- */

wmm_asset_t *wmm_record_synthetic_voice(wmm_proj_t *p, int32_t dur_ms, const char *name) {
    sound_t *s;
    wmm_asset_t *a;
    uint64_t frames64;
    uint32_t f;
    int hz;
    if (!p || dur_ms <= 0 || dur_ms > 600000) return NULL;
    hz = p->audio_hz >= 4000 && p->audio_hz <= 192000 ? p->audio_hz : 44100;
    frames64 = (uint64_t)(unsigned)dur_ms * (unsigned)hz / 1000;
    if (!frames64 || frames64 > UINT32_MAX) return NULL;
    s = wmm_sound_alloc((uint32_t)frames64);
    if (!s) return NULL;
    for (f = 0; f < s->frames; f++) {
        uint32_t phase = (f * 173u) % (unsigned)hz;
        uint32_t tri = phase < (unsigned)hz / 2 ? phase : (unsigned)hz - phase;
        uint32_t syllable = (f / ((unsigned)hz / 7)) & 7;
        int env = syllable == 0 || syllable == 7 ? 0 : 3000 + (int)(syllable * 1300);
        int sample = ((int)(tri * 4u / (unsigned)hz) - 1) * env;
        int noise = (int)((f * 1103515245u + 12345u) >> 28) - 7;
        sample += noise * (180 + (syllable & 1) * 70);
        s->pcm[f * 2] = (int16_t)CLAMP(sample, -32768, 32767);
        s->pcm[f * 2 + 1] = (int16_t)CLAMP(sample * 9 / 10, -32768, 32767);
    }
    a = wmm_asset_add_sound(p, name ? name : "Synthetic Voice", s, hz);
    if (!a) wmm_sound_dispose(s);
    return a;
}

wmm_asset_t *wmm_record_synthetic_cam(wmm_proj_t *p, int w, int h, int fps, int32_t dur_ms, const char *name) {
    canvas_t *c;
    wmm_asset_t *a;
    int x, y;
    static const uint32_t bars[] = { 0xFFC0C0C0, 0xFFC0C000, 0xFF00C0C0, 0xFF00C000, 0xFFC000C0, 0xFFC00000, 0xFF0000C0 };
    if (!p || !wmm_pixels_ok(w, h) || fps <= 0 || fps > 120 || dur_ms <= 0 || dur_ms > 600000) return NULL;
    c = canvas_new(w, h);
    if (!c) return NULL;
    for (y = 0; y < h; y++) for (x = 0; x < w; x++) {
        uint32_t col = bars[MIN(6, x * 7 / w)];
        if (y > h * 3 / 4) {
            int checker = ((x * 16 / w) + (y * 12 / h)) & 1;
            col = checker ? RGB(20, 24, 32) : RGB(220, 225, 230);
            if ((x + y) % MAX(1, MIN(w, h) / 12) == 0) col = RGB(40, 160, 255);
        }
        c->px[(size_t)y * c->stride + x] = col;
    }
    a = wmm_asset_add_canvas(p, name ? name : "Synthetic Camera", c, dur_ms);
    if (!a) { canvas_free(c); return NULL; }
    a->kind = WMM_ASSET_VIDEO; a->fps = (float)fps;
    return a;
}
