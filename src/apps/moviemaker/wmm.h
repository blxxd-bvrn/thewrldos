/* WRLD Movie Maker: Vegas-inspired non-linear video & audio editor with
 * Windows XP Luna (and OS Dark Mode) styling.
 *
 * Modules:
 *   wmm_fx.c   - generators, Pan/Crop + keyframes, 26 effects, 25 transitions,
 *                7 blend modes, animated & styled text renderer
 *   wmm_proj.c - unlimited tracks/clips, separate audio from video, compositor,
 *                audio mixer, autodubbing subtitle detector, import/export
 *   wmm_ui.c   - Vegas layout, XP Luna / Dark Mode UI, first-start guided tour,
 *                Pan/Crop/FX/Text/Autodub/Record/Export dialogs */
#ifndef WMM_H
#define WMM_H

#ifdef WMM_HOST_TEST
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#ifndef MIN
#define MIN(a,b) ((a)<(b)?(a):(b))
#endif
#ifndef MAX
#define MAX(a,b) ((a)>(b)?(a):(b))
#endif
#ifndef CLAMP
#define CLAMP(v,lo,hi) ((v)<(lo)?(lo):(v)>(hi)?(hi):(v))
#endif
#ifndef ARRAY_LEN
#define ARRAY_LEN(a) (sizeof(a)/sizeof((a)[0]))
#endif
#define RGB(r,g,b)    (0xFF000000u | ((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b))
#define RGBA(r,g,b,a) (((uint32_t)(a) << 24) | ((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b))
#define C_R(c) (((c) >> 16) & 0xFF)
#define C_G(c) (((c) >> 8) & 0xFF)
#define C_B(c) ((c) & 0xFF)
#define C_A(c) ((c) >> 24)
typedef struct { int x, y, w, h; } rect_t;
typedef struct canvas { uint32_t *px; int w, h, stride; rect_t clip; } canvas_t;
typedef struct { int16_t *pcm; uint32_t frames; } sound_t;
static inline void *kmalloc(size_t n) { return malloc(n ? n : 1); }
static inline void *kzalloc(size_t n) { return calloc(1, n ? n : 1); }
static inline void *krealloc(void *p, size_t n) { return realloc(p, n ? n : 1); }
static inline void kfree(void *p) { free(p); }
static inline canvas_t *canvas_new(int w, int h) {
    if (w <= 0 || h <= 0) return NULL;
    canvas_t *c = (canvas_t *)calloc(1, sizeof *c);
    if (!c) return NULL;
    c->px = (uint32_t *)calloc((size_t)w * (size_t)h, 4);
    if (!c->px) { free(c); return NULL; }
    c->w = w; c->h = h; c->stride = w;
    c->clip.x = 0; c->clip.y = 0; c->clip.w = w; c->clip.h = h;
    return c;
}
static inline void canvas_free(canvas_t *c) { if (c) { free(c->px); free(c); } }
static inline size_t strlcpy(char *d, const char *s, size_t cap) {
    size_t n = strlen(s);
    if (cap) { size_t c = n < cap - 1 ? n : cap - 1; memcpy(d, s, c); d[c] = 0; }
    return n;
}
#ifdef _MSC_VER
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
#endif
#else
#include "kernel.h"
#include "gfx.h"
#include "theme.h"
#include "wm.h"
#include "apps.h"
#include "audio.h"
#include "fs.h"
#include "mediadec.h"
#endif

/* ---------------- Blend / Composite Modes ---------------- */
enum {
    WMM_BLEND_NORMAL = 0,
    WMM_BLEND_ADD,
    WMM_BLEND_OVERLAY,
    WMM_BLEND_SCREEN,
    WMM_BLEND_NEGATIVE,
    WMM_BLEND_MULTIPLY,
    WMM_BLEND_SRC_ALPHA,
    WMM_BLEND_COUNT
};
extern const char *const wmm_blend_names[WMM_BLEND_COUNT];

/* ---------------- Video Effects (32) ---------------- */
enum {
    WMM_FX_BLOOM = 0,
    WMM_FX_BLEACH,
    WMM_FX_BRIGHT_CONTRAST,
    WMM_FX_COLOR_CORR,
    WMM_FX_CHROMATIC,
    WMM_FX_INVERT,
    WMM_FX_MIRROR,
    WMM_FX_LENS_FLARE,
    WMM_FX_LIGHT_RAYS,
    WMM_FX_LEVELS,
    WMM_FX_SEPIA,
    WMM_FX_CRT,
    WMM_FX_LCD,
    WMM_FX_VHS,
    WMM_FX_GRAIN,
    WMM_FX_BW,
    WMM_FX_OLD_FILM,
    WMM_FX_DISTORTION,
    WMM_FX_SWIRL,
    WMM_FX_SHAKE,
    WMM_FX_DEFORM,
    WMM_FX_VIGNETTE,
    WMM_FX_BUMP_MAP,
    WMM_FX_CHROMA_KEY,
    WMM_FX_COOKIE,
    WMM_FX_SHARPEN,
    WMM_FX_POSTERIZE,
    WMM_FX_WATERCOLOR,
    WMM_FX_BLUR,
    WMM_FX_PIXELATE,
    WMM_FX_GLOW_DREAM,
    WMM_FX_DUOTONE,
    WMM_FX_COUNT
};
extern const char *const wmm_fx_names[WMM_FX_COUNT];
extern const char *const wmm_fx_p1_names[WMM_FX_COUNT];
extern const char *const wmm_fx_p2_names[WMM_FX_COUNT];
extern const char *const wmm_fx_p3_names[WMM_FX_COUNT];

/* ---------------- Transitions (25) ---------------- */
enum {
    WMM_TR_NONE = 0,
    WMM_TR_CROSSFADE,
    WMM_TR_DUST,
    WMM_TR_SHATTER,
    WMM_TR_WIPE,
    WMM_TR_FLASH,
    WMM_TR_DISSOLVE,
    WMM_TR_COLOR_DISSOLVE,
    WMM_TR_3D_BLINDS,
    WMM_TR_3D_CASCADES,
    WMM_TR_3D_FLY,
    WMM_TR_CASCADES,
    WMM_TR_FLY,
    WMM_TR_SHUFFLE,
    WMM_TR_BARN_DOOR,
    WMM_TR_CLOCK_WIPE,
    WMM_TR_GRADIENT_WIPE,
    WMM_TR_PAGE_PEEL,
    WMM_TR_PORTALS,
    WMM_TR_SLIDES,
    WMM_TR_SPIRALS,
    WMM_TR_SPLITS,
    WMM_TR_SQUEEZES,
    WMM_TR_STAR_WIPE,
    WMM_TR_VENETIAN,
    WMM_TR_ZOOMS,
    WMM_TR_COUNT
};
extern const char *const wmm_tr_names[WMM_TR_COUNT];

/* ---------------- Media Generators (9) ---------------- */
enum {
    WMM_GEN_SOLID = 0,
    WMM_GEN_GRADIENT,
    WMM_GEN_NOISE,
    WMM_GEN_CLOUDS,
    WMM_GEN_TESTCARD_SMPTE,
    WMM_GEN_TESTCARD_EBU,
    WMM_GEN_PLASMA,
    WMM_GEN_STARFIELD,
    WMM_GEN_CHECKER,
    WMM_GEN_COUNT
};
extern const char *const wmm_gen_names[WMM_GEN_COUNT];

/* ---------------- Text Animations (25) & Templates (14) ---------------- */
enum {
    WMM_TANIM_NONE = 0,
    WMM_TANIM_PAINT_DRIP,
    WMM_TANIM_EXPLODE_OUTLINE,
    WMM_TANIM_TYPEWRITER,
    WMM_TANIM_FLY_LEFT,
    WMM_TANIM_FLY_RIGHT,
    WMM_TANIM_FLY_TOP,
    WMM_TANIM_FLY_BOTTOM,
    WMM_TANIM_STRETCH,
    WMM_TANIM_ELLIPSE_WIPE,
    WMM_TANIM_MIRROR,
    WMM_TANIM_SCROLL,
    WMM_TANIM_SCROLL_INV,
    WMM_TANIM_LAYERED,
    WMM_TANIM_CREDITS,
    WMM_TANIM_FADE_IN_OUT,
    WMM_TANIM_NEWSPAPER,
    WMM_TANIM_SPORTS_SCORE,
    WMM_TANIM_SUBTITLE_FADE,
    WMM_TANIM_ZOOM_IN,
    WMM_TANIM_ZOOM_OUT,
    WMM_TANIM_MOVING_TITLES,
    WMM_TANIM_BOUNCE,
    WMM_TANIM_SPIN_IN,
    WMM_TANIM_STAR_WARS,
    WMM_TANIM_COUNT
};
extern const char *const wmm_tanim_names[WMM_TANIM_COUNT];

enum {
    WMM_TPL_LOWER_THIRD = 0,
    WMM_TPL_CINEMATIC,
    WMM_TPL_XP_BLUE_CARD,
    WMM_TPL_RETRO_NEON,
    WMM_TPL_END_CREDITS,
    WMM_TPL_DOC_CAPTION,
    WMM_TPL_ACTION_IMPACT,
    WMM_TPL_SUBTITLE_BAR,
    WMM_TPL_WMM_NEWSPAPER,
    WMM_TPL_SPORTS_BANNER,
    WMM_TPL_GALAXY_CRAWL,
    WMM_TPL_NEWS_TICKER,
    WMM_TPL_BOUNCE_FUN,
    WMM_TPL_VHS_TIMESTAMP,
    WMM_TPL_COUNT
};
extern const char *const wmm_tpl_names[WMM_TPL_COUNT];

/* ---------------- Keyframes ---------------- */
typedef struct {
    int32_t time_ms;            /* relative to clip start */
    int32_t x, y;               /* pan offset in 1/1000 of frame (-1000..1000) */
    int32_t zoom;               /* 1000 = 1.0x, 2000 = 2.0x, 250 = 0.25x */
    int32_t rot_deg;            /* rotation in tenths of a degree (-3600..3600) */
} wmm_pc_kf_t;

typedef struct {
    int32_t time_ms;
    int32_t p1, p2, p3;         /* 0..1000 normalized (or signed -1000..1000) */
} wmm_fx_kf_t;

typedef struct {
    int kind;                   /* WMM_FX_* */
    bool enabled;
    uint32_t color;             /* chroma key / flare / cookie border color */
    int32_t p1, p2, p3;         /* default / static values */
    wmm_fx_kf_t *kfs;           /* dynamic keyframe list */
    int nkfs, cap_kfs;
} wmm_fx_inst_t;

/* ---------------- Text & Title Configuration ---------------- */
typedef struct {
    char text[256];
    char subtext[128];          /* used by layered / lower-third / credits */
    int anim;                   /* WMM_TANIM_* */
    int font_size;              /* 12..72 */
    bool bold;
    int align;                  /* 0 left, 1 center, 2 right */
    int pos_y;                  /* 0..1000 vertical anchor (500 = center) */
    /* Stylization */
    int fill_mode;              /* 0 solid, 1 grad V, 2 grad H */
    uint32_t color1, color2;
    int outline_px;             /* 0..6 */
    uint32_t outline_col;
    bool inner_shadow;
    uint32_t inner_shadow_col;
    bool inner_glow;
    uint32_t inner_glow_col;
    int outer_glow_px;          /* 0..6 */
    uint32_t outer_glow_col;
    int outer_shadow_px;        /* 0..8 */
    uint32_t outer_shadow_col;
    bool bg_bar;                /* optional backdrop bar (subtitles/lower-third) */
    uint32_t bg_bar_col;
} wmm_text_t;

/* ---------------- Media Assets ---------------- */
enum {
    WMM_ASSET_IMAGE = 0,
    WMM_ASSET_VIDEO,
    WMM_ASSET_AUDIO
};

typedef struct {
    int id;
    int kind;                   /* WMM_ASSET_* */
    char name[96];
    char path[256];
    int width, height;
    int32_t duration_ms;
    float fps;
    canvas_t *img;              /* still image or cached video thumbnail/frame */
    sound_t *snd;               /* audio PCM (at audio_rate() or 44100 in host test) */
    int snd_rate;
    uint8_t *raw_vid;           /* copy of raw video bytes (MPEG-1 / AVI) */
    uint32_t raw_vid_len;
    bool is_avi;
    int avi_frames;
    uint32_t *avi_offsets;      /* frame offsets inside raw_vid for fast seek */
    uint32_t *avi_sizes;
    int avi_bpp;
#ifndef WMM_HOST_TEST
    mvid_t *mvid;               /* MPEG-1 decoder */
    double mvid_t;
#endif
    uint8_t peaks[128];         /* waveform preview peaks 0..255 */
} wmm_asset_t;

/* ---------------- Clips & Unlimited Tracks ---------------- */
enum {
    WMM_CLIP_MEDIA = 0,         /* references asset_id (image, video or audio) */
    WMM_CLIP_GENERATOR,         /* procedural background */
    WMM_CLIP_TEXT               /* title / text / subtitle */
};

typedef struct {
    int id;
    int group_id;               /* >0 links video & audio clips; 0 = unlinked/separated */
    int kind;                   /* WMM_CLIP_* */
    char name[80];
    int asset_id;               /* for WMM_CLIP_MEDIA */
    bool audio_muted;           /* set when audio has been separated from a video clip */

    int32_t start_ms;           /* position on timeline */
    int32_t duration_ms;        /* visible length */
    int32_t trim_in_ms;         /* offset inside source media */

    /* Generator params */
    int gen_kind;
    uint32_t gen_col1, gen_col2;
    int32_t gen_speed;          /* 0..1000 */

    /* Text params */
    wmm_text_t text;

    /* Pan/Crop & Keyframes */
    wmm_pc_kf_t *pc_kfs;
    int npc_kfs, cap_pc_kfs;

    /* Effects Chain */
    wmm_fx_inst_t *fx;
    int nfx, cap_fx;

    /* Transitions */
    int tr_in, tr_out;
    int32_t tr_in_ms, tr_out_ms;
    uint32_t tr_color;

    /* Compositing & Audio */
    int blend;                  /* WMM_BLEND_* */
    int opacity;                /* 0..255 */
    int volume;                 /* 0..200 (100 = 0 dB) */
    int pan;                    /* -100..100 */
} wmm_clip_t;

enum {
    WMM_TRACK_VIDEO = 0,
    WMM_TRACK_AUDIO
};

typedef struct {
    int id;
    int kind;                   /* WMM_TRACK_VIDEO / WMM_TRACK_AUDIO */
    char name[48];
    bool muted, solo, locked;
    int blend;                  /* WMM_BLEND_* for video tracks */
    int opacity;                /* 0..255 for video tracks */
    int volume;                 /* 0..200 for audio tracks */
    int pan;                    /* -100..100 for audio tracks */
    wmm_clip_t *clips;          /* dynamic unlimited clip list */
    int nclips, cap_clips;
} wmm_track_t;

/* Reusable pixel scratch buffers (zero per-frame allocations!) */
typedef struct {
    uint32_t *buf_a;
    uint32_t *buf_b;
    uint32_t *buf_c;
    int w, h;
} wmm_scratch_t;

/* Whole Project */
typedef struct {
    char name[96];
    char path[256];
    int width, height;          /* project logical dimensions (e.g. 640x360) */
    int fps;                    /* 15, 24, 30 */
    int audio_hz;               /* e.g. 44100 or 48000 */
    int next_id;
    int next_group_id;

    wmm_asset_t *assets;
    int nassets, cap_assets;

    wmm_track_t *tracks;        /* dynamic unlimited track array */
    int ntracks, cap_tracks;

    wmm_scratch_t scratch;
} wmm_proj_t;

/* ---------------- Export Formats & Destinations ---------------- */
enum {
    WMM_EXP_AVI = 0,
    WMM_EXP_WAV,
    WMM_EXP_GIF,
    WMM_EXP_PNG_FRAME,
    WMM_EXP_MP4,
    WMM_EXP_WMV,
    WMM_EXP_MKV,
    WMM_EXP_MP3,
    WMM_EXP_OGG,
    WMM_EXP_COUNT
};
extern const char *const wmm_exp_names[WMM_EXP_COUNT];
extern const char *const wmm_exp_exts[WMM_EXP_COUNT];

/* ---------------- FX / Render API (wmm_fx.c) ---------------- */
void wmm_fx_init_tables(void);
bool wmm_scratch_ensure(wmm_scratch_t *sc, int w, int h);
void wmm_scratch_free(wmm_scratch_t *sc);

void wmm_gen_render(uint32_t *dst, int w, int h, int kind, uint32_t col1, uint32_t col2, int32_t time_ms, int32_t speed);
void wmm_pancrop_eval(const wmm_clip_t *c, int32_t local_ms, int32_t *x, int32_t *y, int32_t *zoom, int32_t *rot_deg);
void wmm_pancrop_apply(uint32_t *dst, const uint32_t *src, int w, int h, int32_t pan_x, int32_t pan_y, int32_t zoom, int32_t rot_deg);
void wmm_fx_defaults(int fx_kind, int32_t *p1, int32_t *p2, int32_t *p3, uint32_t *color);
void wmm_fx_eval(const wmm_fx_inst_t *fx, int32_t local_ms, int32_t *p1, int32_t *p2, int32_t *p3);
void wmm_fx_apply(uint32_t *buf, uint32_t *tmp, int w, int h, const wmm_fx_inst_t *fx, int32_t local_ms);
void wmm_transition_apply(uint32_t *dst, const uint32_t *a, const uint32_t *b, int w, int h, int tr_kind, int t_q12, uint32_t color);
void wmm_composite_layer(uint32_t *dst, const uint32_t *src, int w, int h, int blend_mode, int opacity);
void wmm_text_apply_template(wmm_text_t *t, int tpl_id);
void wmm_text_render(uint32_t *dst, uint32_t *tmp, int w, int h, const wmm_text_t *t, int32_t local_ms, int32_t dur_ms);

/* ---------------- Project / Timeline / IO API (wmm_proj.c) ---------------- */
void wmm_proj_init(wmm_proj_t *p, int audio_hz);
void wmm_proj_free(wmm_proj_t *p);
void wmm_proj_reset_default(wmm_proj_t *p);

/* Unlimited tracks */
int  wmm_track_add(wmm_proj_t *p, int kind, const char *name);
bool wmm_track_remove(wmm_proj_t *p, int track_idx);
int  wmm_track_count_kind(const wmm_proj_t *p, int kind);

/* Clips */
wmm_clip_t *wmm_clip_add(wmm_proj_t *p, int track_idx, int kind, const char *name, int32_t start_ms, int32_t dur_ms);
bool wmm_clip_remove(wmm_proj_t *p, int track_idx, int clip_idx);
wmm_clip_t *wmm_clip_find(wmm_proj_t *p, int clip_id, int *out_ti, int *out_ci);
bool wmm_clip_split(wmm_proj_t *p, int track_idx, int clip_idx, int32_t split_ms);
bool wmm_clip_separate_audio(wmm_proj_t *p, int track_idx, int clip_idx, int *out_audio_track, int *out_audio_clip);
bool wmm_clip_move_track(wmm_proj_t *p, int from_ti, int ci, int to_ti);
wmm_clip_t *wmm_clip_duplicate(wmm_proj_t *p, int track_idx, int clip_idx);

/* Keyframes & FX on clips */
bool wmm_clip_add_pc_kf(wmm_clip_t *c, int32_t time_ms, int32_t x, int32_t y, int32_t zoom, int32_t rot_deg);
bool wmm_clip_del_pc_kf(wmm_clip_t *c, int kf_idx);
wmm_fx_inst_t *wmm_clip_add_fx(wmm_clip_t *c, int fx_kind);
bool wmm_clip_del_fx(wmm_clip_t *c, int fx_idx);
bool wmm_fx_add_kf(wmm_fx_inst_t *fx, int32_t time_ms, int32_t p1, int32_t p2, int32_t p3);
bool wmm_fx_del_kf(wmm_fx_inst_t *fx, int kf_idx);

/* Assets & Import */
wmm_asset_t *wmm_asset_find(wmm_proj_t *p, int id);
wmm_asset_t *wmm_asset_add_canvas(wmm_proj_t *p, const char *name, canvas_t *img, int32_t dur_ms);
wmm_asset_t *wmm_asset_add_sound(wmm_proj_t *p, const char *name, sound_t *snd, int rate);
wmm_asset_t *wmm_import_memory(wmm_proj_t *p, const char *name, const char *path, const uint8_t *data, uint32_t len, char *err, int errcap);
canvas_t *wmm_decode_tiff(const uint8_t *d, uint32_t n);
int32_t wmm_proj_duration_ms(const wmm_proj_t *p);

/* Compositor & Audio Mixer */
void wmm_render_frame(wmm_proj_t *p, uint32_t *out, int w, int h, int32_t time_ms);
void wmm_mix_audio(wmm_proj_t *p, int16_t *out_stereo, int frames, int32_t start_ms);
void wmm_mix_audio_frames(wmm_proj_t *p, int16_t *out_stereo, int frames, int64_t start_frame);

/* Autodubbing / Auto-Subtitles */
int wmm_autodub_run(wmm_proj_t *p, const char *transcript, int sensitivity, char *status, int scap);

/* Export & Project Serialization */
uint8_t *wmm_export_wav(wmm_proj_t *p, uint32_t *out_size);
uint8_t *wmm_export_avi(wmm_proj_t *p, int w, int h, int fps, uint32_t *out_size, void (*prog)(int pct, void *ctx), void *ctx);
uint8_t *wmm_export_gif(wmm_proj_t *p, int w, int h, int fps, uint32_t *out_size, void (*prog)(int pct, void *ctx), void *ctx);
uint8_t *wmm_export_mp3(wmm_proj_t *p, uint32_t *out_size, void (*prog)(int pct, void *ctx), void *ctx);
uint8_t *wmm_export_ogg(wmm_proj_t *p, uint32_t *out_size, void (*prog)(int pct, void *ctx), void *ctx);
uint8_t *wmm_export_mp4(wmm_proj_t *p, int w, int h, int fps, uint32_t *out_size, void (*prog)(int pct, void *ctx), void *ctx);
uint8_t *wmm_export_mkv(wmm_proj_t *p, int w, int h, int fps, uint32_t *out_size, void (*prog)(int pct, void *ctx), void *ctx);
uint8_t *wmm_export_wmv(wmm_proj_t *p, int w, int h, int fps, uint32_t *out_size, void (*prog)(int pct, void *ctx), void *ctx);
char *wmm_proj_serialize(const wmm_proj_t *p, uint32_t *out_size);
bool wmm_proj_deserialize(wmm_proj_t *p, const char *txt, uint32_t len);

/* Synthetic Capture (Camera / Voice Test) */
wmm_asset_t *wmm_record_synthetic_voice(wmm_proj_t *p, int32_t dur_ms, const char *name);
wmm_asset_t *wmm_record_synthetic_cam(wmm_proj_t *p, int w, int h, int fps, int32_t dur_ms, const char *name);

#ifndef WMM_HOST_TEST
void moviemaker_open(const char *path);
#endif

#endif
