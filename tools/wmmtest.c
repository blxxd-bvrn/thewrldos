/* Host-only regression tests for Movie Maker's project and IO engine.
 * Build (MSVC, from the repository root):
 *   cl /std:c11 /W4 /WX /DWMM_HOST_TEST /Isrc\apps\moviemaker
 *      tools\wmmtest.c src\apps\moviemaker\wmm_proj.c
 *      src\apps\moviemaker\wmm_fx.c /Fe:wmmtest.exe
 */
#ifdef WMM_HOST_TEST
#include "wmm.h"

static int checks;
static int failures;

#define CHECK(x) do { \
    checks++; \
    if (!(x)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } \
} while (0)

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static void tiff_entry(uint8_t *p, int tag, int type, uint32_t count, uint32_t value) {
    wr16(p, (uint16_t)tag); wr16(p + 2, (uint16_t)type); wr32(p + 4, count); wr32(p + 8, value);
}

static canvas_t *test_image(int w, int h) {
    canvas_t *c = canvas_new(w, h);
    int x, y;
    if (!c) return NULL;
    for (y = 0; y < h; y++) for (x = 0; x < w; x++)
        c->px[y * c->stride + x] = RGB((x * 61 + 30) & 255, (y * 79 + 40) & 255, (x * 17 + y * 23) & 255);
    return c;
}

static sound_t *test_sound(uint32_t frames, int value, bool pulse) {
    sound_t *s = (sound_t *)calloc(1, sizeof *s);
    uint32_t i;
    if (!s) return NULL;
    s->pcm = (int16_t *)calloc((size_t)frames * 2, sizeof *s->pcm);
    if (!s->pcm) { free(s); return NULL; }
    s->frames = frames;
    for (i = 0; i < frames; i++) {
        int v = pulse && i / 800 % 4 == 0 ? 0 : value;
        s->pcm[i * 2] = (int16_t)v;
        s->pcm[i * 2 + 1] = (int16_t)(v / 2);
    }
    return s;
}

static const uint8_t *find_bytes(const uint8_t *data, size_t n, const char *needle, size_t nn) {
    size_t i;
    if (nn > n) return NULL;
    for (i = 0; i + nn <= n; i++) if (!memcmp(data + i, needle, nn)) return data + i;
    return NULL;
}

static int find_track_by_id(const wmm_proj_t *p, int id) {
    int i;
    for (i = 0; i < p->ntracks; i++) if (p->tracks[i].id == id) return i;
    return -1;
}

static void progress(int pct, void *ctx) {
    int *calls = (int *)ctx;
    CHECK(pct >= 0 && pct <= 100);
    (*calls)++;
}

static void test_dynamic_model(void) {
    wmm_proj_t p;
    int i, base, video, audio;
    wmm_proj_init(&p, 44100);
    CHECK(p.ntracks == 2);
    CHECK(wmm_track_count_kind(&p, WMM_TRACK_VIDEO) == 1);
    CHECK(wmm_track_count_kind(&p, WMM_TRACK_AUDIO) == 1);
    base = p.ntracks;
    for (i = 0; i < 70; i++) CHECK(wmm_track_add(&p, i & 1, NULL) == base + i);
    CHECK(p.ntracks == base + 70);
    CHECK(p.cap_tracks >= p.ntracks);
    video = 0;
    audio = find_track_by_id(&p, p.tracks[1].id);
    for (i = 0; i < 150; i++) {
        wmm_clip_t *c = wmm_clip_add(&p, video, WMM_CLIP_GENERATOR, "dynamic", i * 10, 20);
        CHECK(c != NULL);
    }
    CHECK(p.tracks[video].nclips == 150);
    CHECK(p.tracks[video].cap_clips >= 150);
    for (i = 0; i < 20; i++) {
        canvas_t *im = test_image(1, 1);
        CHECK(wmm_asset_add_canvas(&p, "generated", im, 100) != NULL);
    }
    CHECK(p.nassets == 20 && p.cap_assets >= 20);
    CHECK(wmm_asset_find(&p, p.assets[19].id) == &p.assets[19]);
    CHECK(wmm_asset_find(&p, -1) == NULL);
    CHECK(wmm_proj_duration_ms(&p) == 1510);
    CHECK(wmm_clip_remove(&p, video, 75));
    CHECK(p.tracks[video].nclips == 149);
    CHECK(!wmm_clip_remove(&p, video, -1));
    CHECK(!wmm_clip_remove(&p, video, 149));
    CHECK(!wmm_clip_add(&p, video, WMM_CLIP_GENERATOR, "bad", -1, 20));
    CHECK(!wmm_clip_add(&p, video, WMM_CLIP_GENERATOR, "bad", 0, 0));
    CHECK(wmm_track_remove(&p, audio));
    CHECK(!wmm_track_remove(&p, 1000));
    wmm_proj_reset_default(&p);
    CHECK(p.ntracks == 2 && p.nassets == 0);
    CHECK(wmm_track_add(&p, 99, "bad") == -1);
    wmm_proj_free(&p);
    CHECK(!p.tracks && !p.assets && !p.scratch.buf_a);
    wmm_proj_free(&p); /* idempotent */
}

static void test_edit_operations(void) {
    wmm_proj_t p;
    canvas_t *img = test_image(8, 8);
    sound_t *snd = test_sound(8000, 5000, false);
    wmm_asset_t *a;
    wmm_clip_t *c, *right, *ac;
    wmm_fx_inst_t *fx;
    int at, ai, original_id, right_id, new_audio, audio_id;
    wmm_proj_init(&p, 8000);
    a = wmm_asset_add_canvas(&p, "camera\nclip", img, 4000);
    CHECK(a != NULL);
    if (!a) { free(snd->pcm); free(snd); wmm_proj_free(&p); return; }
    a->kind = WMM_ASSET_VIDEO;
    a->snd = snd; a->snd_rate = 8000;
    c = wmm_clip_add(&p, 0, WMM_CLIP_MEDIA, "edit me", 100, 4000);
    CHECK(c != NULL);
    c->asset_id = a->id;
    c->tr_in = WMM_TR_CROSSFADE; c->tr_in_ms = 100;
    c->tr_out = WMM_TR_WIPE; c->tr_out_ms = 200;
    original_id = c->id;
    CHECK(wmm_clip_add_pc_kf(c, 3000, 30, 40, 1500, 20));
    CHECK(wmm_clip_add_pc_kf(c, 0, 0, 0, 1000, 0));
    CHECK(wmm_clip_add_pc_kf(c, 2000, 20, 20, 1200, 10));
    CHECK(wmm_clip_add_pc_kf(c, 1000, 10, 10, 1100, 5));
    CHECK(c->npc_kfs == 4 && c->pc_kfs[0].time_ms == 0 && c->pc_kfs[3].time_ms == 3000);
    CHECK(wmm_clip_add_pc_kf(c, 1000, 99, 0, 1000, 0));
    CHECK(c->npc_kfs == 4 && c->pc_kfs[1].x == 99);
    CHECK(!wmm_clip_add_pc_kf(c, 4001, 0, 0, 1000, 0));
    fx = wmm_clip_add_fx(c, WMM_FX_INVERT);
    CHECK(fx != NULL);
    CHECK(wmm_fx_add_kf(fx, 3000, 3, 4, 5));
    CHECK(wmm_fx_add_kf(fx, 0, 1, 2, 3));
    CHECK(wmm_fx_add_kf(fx, 2000, 8, 9, 10));
    CHECK(wmm_fx_add_kf(fx, 0, 7, 8, 9));
    CHECK(fx->nkfs == 3 && fx->kfs[0].p1 == 7);
    CHECK(wmm_clip_split(&p, 0, 0, 2100));
    CHECK(p.tracks[0].nclips == 2);
    c = &p.tracks[0].clips[0]; right = &p.tracks[0].clips[1];
    right_id = right->id;
    CHECK(c->id == original_id && c->duration_ms == 2000);
    CHECK(right->start_ms == 2100 && right->duration_ms == 2000 && right->trim_in_ms == 2000);
    CHECK(c->npc_kfs == 3 && right->npc_kfs == 2);
    CHECK(right->pc_kfs[0].time_ms == 0 && right->pc_kfs[1].time_ms == 1000);
    CHECK(c->fx[0].nkfs == 2 && right->fx[0].nkfs == 2);
    CHECK(c->fx[0].kfs != right->fx[0].kfs && c->pc_kfs != right->pc_kfs);
    CHECK(c->tr_out == WMM_TR_NONE && right->tr_in == WMM_TR_NONE && right->tr_out == WMM_TR_WIPE);
    CHECK(!wmm_clip_split(&p, 0, 0, 100));
    CHECK(!wmm_clip_split(&p, 0, 0, 2100));
    CHECK(wmm_clip_separate_audio(&p, 0, 0, &at, &ai));
    CHECK(at >= 0 && ai >= 0 && p.tracks[at].kind == WMM_TRACK_AUDIO);
    ac = &p.tracks[at].clips[ai];
    audio_id = ac->id;
    CHECK(ac->asset_id == a->id && ac->start_ms == c->start_ms && ac->duration_ms == c->duration_ms);
    CHECK(ac->group_id > 0 && ac->group_id == c->group_id && c->audio_muted);
    CHECK(!wmm_clip_separate_audio(&p, 0, 0, NULL, NULL)); /* already-separated is idempotently rejected */
    new_audio = wmm_track_add(&p, WMM_TRACK_AUDIO, "move target");
    CHECK(new_audio >= 0);
    CHECK(wmm_clip_move_track(&p, at, ai, new_audio));
    CHECK(find_track_by_id(&p, p.tracks[new_audio].id) == new_audio);
    CHECK(wmm_clip_find(&p, audio_id, &at, &ai) != NULL && at == new_audio);
    CHECK(!wmm_clip_move_track(&p, new_audio, ai, 0));
    CHECK(wmm_clip_move_track(&p, new_audio, ai, new_audio));
    CHECK(wmm_clip_del_pc_kf(c, 0));
    CHECK(!wmm_clip_del_pc_kf(c, 100));
    CHECK(wmm_fx_del_kf(&right->fx[0], 0));
    CHECK(wmm_clip_del_fx(right, 0));
    CHECK(right->nfx == 0);
    CHECK(wmm_clip_find(&p, right_id, NULL, NULL) == right);
    wmm_proj_free(&p);
}

static void test_render_and_mix(void) {
    wmm_proj_t p;
    uint32_t *frame = (uint32_t *)malloc((16 * 16 + 2) * sizeof *frame);
    canvas_t *img = test_image(4, 4);
    sound_t *snd = test_sound(8000, 30000, false);
    wmm_asset_t *va, *aa;
    wmm_clip_t *c;
    int16_t mix[1600 * 2];
    int i, nonzero = 0;
    wmm_proj_init(&p, 8000);
    va = wmm_asset_add_canvas(&p, "image", img, 1000);
    aa = wmm_asset_add_sound(&p, "audio", snd, 8000);
    CHECK(va && aa);
    c = wmm_clip_add(&p, 0, WMM_CLIP_MEDIA, "picture", 0, 1000);
    c->asset_id = va->id;
    c->tr_in = WMM_TR_CROSSFADE; c->tr_in_ms = 100;
    c->tr_out = WMM_TR_DISSOLVE; c->tr_out_ms = 100;
    CHECK(wmm_clip_add_fx(c, WMM_FX_BRIGHT_CONTRAST) != NULL);
    frame[0] = 0xDEADBEEF; frame[16 * 16 + 1] = 0xDEADBEEF;
    wmm_render_frame(&p, frame + 1, 16, 16, 500);
    CHECK(frame[0] == 0xDEADBEEF && frame[16 * 16 + 1] == 0xDEADBEEF);
    for (i = 1; i <= 16 * 16; i++) if (frame[i] != RGB(0, 0, 0)) nonzero++;
    CHECK(nonzero > 0);
    wmm_render_frame(&p, frame + 1, 16, 16, 50);
    wmm_render_frame(&p, frame + 1, 16, 16, 950);
    CHECK(frame[0] == 0xDEADBEEF && frame[16 * 16 + 1] == 0xDEADBEEF);
    p.tracks[0].muted = true;
    wmm_render_frame(&p, frame + 1, 16, 16, 500);
    CHECK(frame[1] == RGB(0, 0, 0));
    p.tracks[0].muted = false;
    p.tracks[0].blend = WMM_BLEND_SCREEN;
    p.tracks[0].opacity = 128;
    wmm_render_frame(&p, frame + 1, 8, 8, 500);
    CHECK(frame[0] == 0xDEADBEEF);
    c = wmm_clip_add(&p, 1, WMM_CLIP_MEDIA, "sound", 100, 1000);
    c->asset_id = aa->id; c->trim_in_ms = 100; c->volume = 200; c->pan = -100;
    p.tracks[1].volume = 200;
    wmm_mix_audio(&p, mix, 1600, 0);
    CHECK(mix[0] == 0 && mix[1] == 0);
    CHECK(mix[800 * 2] > 0 && mix[800 * 2 + 1] == 0);
    c->pan = 100;
    wmm_mix_audio(&p, mix, 1600, 0);
    CHECK(mix[800 * 2] == 0 && mix[800 * 2 + 1] == 32767);
    p.tracks[1].muted = true;
    wmm_mix_audio(&p, mix, 1600, 0);
    CHECK(mix[800 * 2] == 0 && mix[800 * 2 + 1] == 0);
    p.tracks[1].muted = false; p.tracks[1].solo = true;
    wmm_mix_audio(&p, mix, 1600, 0);
    CHECK(mix[800 * 2 + 1] != 0);
    wmm_mix_audio(&p, mix, 1600, -1000); /* negative timeline is safely silent */
    CHECK(mix[0] == 0 && mix[1] == 0);
    free(frame);
    wmm_proj_free(&p);
}

static void test_wav_avi_and_import(void) {
    wmm_proj_t p;
    wmm_asset_t *a;
    wmm_clip_t *c;
    uint8_t *wav, *avi;
    uint32_t wn, an;
    char err[128];
    int calls = 0;
    wmm_proj_init(&p, 8000);
    c = wmm_clip_add(&p, 0, WMM_CLIP_GENERATOR, "one frame", 0, 100);
    c->gen_kind = WMM_GEN_CHECKER;
    a = wmm_record_synthetic_voice(&p, 100, "voice");
    CHECK(a && a->snd && a->snd->frames == 800);
    c = wmm_clip_add(&p, 1, WMM_CLIP_MEDIA, "voice", 0, 100);
    c->asset_id = a->id;
    wav = wmm_export_wav(&p, &wn);
    CHECK(wav != NULL && wn == 44 + 800 * 4);
    if (wav) {
        wmm_proj_t imported;
        wmm_asset_t *ia;
        CHECK(!memcmp(wav, "RIFF", 4) && !memcmp(wav + 8, "WAVE", 4));
        CHECK(!memcmp(wav + 12, "fmt ", 4) && rd16(wav + 20) == 1 && rd16(wav + 22) == 2);
        CHECK(rd32(wav + 24) == 8000 && rd16(wav + 34) == 16);
        CHECK(!memcmp(wav + 36, "data", 4) && rd32(wav + 40) == 800 * 4 && rd32(wav + 4) == wn - 8);
        wmm_proj_init(&imported, 44100);
        ia = wmm_import_memory(&imported, "round.wav", "round.wav", wav, wn, err, sizeof err);
        CHECK(ia && ia->kind == WMM_ASSET_AUDIO && ia->snd && ia->snd->frames == 800 && ia->snd_rate == 8000);
        wmm_proj_free(&imported);
    }
    avi = wmm_export_avi(&p, 7, 5, 10, &an, progress, &calls);
    CHECK(avi != NULL && calls >= 3);
    if (avi) {
        wmm_proj_t imported;
        wmm_asset_t *ia;
        CHECK(!memcmp(avi, "RIFF", 4) && !memcmp(avi + 8, "AVI ", 4));
        CHECK(rd32(avi + 4) == an - 8);
        CHECK(find_bytes(avi, an, "movi", 4) != NULL);
        CHECK(find_bytes(avi, an, "00db", 4) != NULL && find_bytes(avi, an, "01wb", 4) != NULL);
        CHECK(find_bytes(avi, an, "idx1", 4) != NULL);
        wmm_proj_init(&imported, 44100);
        ia = wmm_import_memory(&imported, "round.avi", "round.avi", avi, an, err, sizeof err);
        CHECK(ia != NULL);
        if (ia) {
            CHECK(ia->kind == WMM_ASSET_VIDEO && ia->is_avi && ia->avi_frames == 1);
            CHECK(ia->width == 7 && ia->height == 5 && ia->img != NULL);
            CHECK(ia->snd != NULL && ia->snd->frames == 800);
            {
                wmm_proj_t copy;
                char *saved;
                uint32_t saved_n;
                saved = wmm_proj_serialize(&imported, &saved_n);
                CHECK(saved != NULL);
                wmm_proj_init(&copy, 44100);
                CHECK(saved && wmm_proj_deserialize(&copy, saved, saved_n));
                if (copy.nassets == 1) {
                    wmm_asset_t *ca = &copy.assets[0];
                    CHECK(ca->raw_vid && ca->raw_vid_len == ia->raw_vid_len && !memcmp(ca->raw_vid, ia->raw_vid, ia->raw_vid_len));
                    CHECK(ca->avi_frames == 1 && ca->avi_offsets && ca->avi_sizes && ca->img && ca->snd);
                } else CHECK(0);
                free(saved);
                wmm_proj_free(&copy);
            }
        }
        wmm_proj_free(&imported);
    }
    free(wav); free(avi);
    {
        uint8_t *smallgif = wmm_export_gif(&p, 7, 5, 10, &an, NULL, NULL);
        CHECK(smallgif != NULL && an > 0);
        free(smallgif);
    }
    CHECK(wmm_export_avi(&p, 0, 5, 10, &an, NULL, NULL) == NULL && an == 0);
    CHECK(wmm_import_memory(&p, "bad", "bad.xyz", (const uint8_t *)"not media", 9, err, sizeof err) == NULL);
    CHECK(err[0] != 0);
    CHECK(wmm_decode_tiff((const uint8_t *)"II*\0", 4) == NULL);
    {
        uint8_t tif[124] = { 'I', 'I', 42, 0, 8, 0, 0, 0, 9, 0 };
        canvas_t *decoded;
        uint8_t *e = tif + 10;
        tiff_entry(e + 0 * 12, 256, 3, 1, 2);   /* width */
        tiff_entry(e + 1 * 12, 257, 3, 1, 1);   /* height */
        tiff_entry(e + 2 * 12, 258, 3, 1, 8);   /* 8-bit gray */
        tiff_entry(e + 3 * 12, 259, 3, 1, 1);   /* no compression */
        tiff_entry(e + 4 * 12, 262, 3, 1, 1);   /* black is zero */
        tiff_entry(e + 5 * 12, 273, 4, 1, 122); /* one strip */
        tiff_entry(e + 6 * 12, 277, 3, 1, 1);
        tiff_entry(e + 7 * 12, 278, 4, 1, 1);
        tiff_entry(e + 8 * 12, 279, 4, 1, 2);
        tif[122] = 0; tif[123] = 255;
        decoded = wmm_decode_tiff(tif, sizeof tif);
        CHECK(decoded && decoded->w == 2 && decoded->h == 1);
        if (decoded) {
            CHECK(C_R(decoded->px[0]) == 0 && C_R(decoded->px[1]) == 255);
            canvas_free(decoded);
        }
        {
            wmm_asset_t *ta = wmm_import_memory(&p, "gray.tif", "gray.tif", tif, sizeof tif, err, sizeof err);
            CHECK(ta && ta->kind == WMM_ASSET_IMAGE && ta->img && ta->img->w == 2);
        }
    }
    {
        uint8_t pcm32[52] = { 0 };
        memcpy(pcm32, "RIFF", 4); wr32(pcm32 + 4, 44); memcpy(pcm32 + 8, "WAVEfmt ", 8);
        wr32(pcm32 + 16, 16); wr16(pcm32 + 20, 1); wr16(pcm32 + 22, 1); wr32(pcm32 + 24, 8000);
        wr32(pcm32 + 28, 32000); wr16(pcm32 + 32, 4); wr16(pcm32 + 34, 32);
        memcpy(pcm32 + 36, "data", 4); wr32(pcm32 + 40, 8);
        wr32(pcm32 + 44, 0); wr32(pcm32 + 48, 0x80000000u);
        a = wmm_import_memory(&p, "signed32.wav", "signed32.wav", pcm32, sizeof pcm32, err, sizeof err);
        CHECK(a && a->snd && a->snd->frames == 2);
        if (a && a->snd && a->snd->frames == 2) {
            CHECK(a->snd->pcm[0] == 0);             /* 32-bit PCM zero must not become full-scale negative */
            CHECK(a->snd->pcm[2] == -32768);        /* INT32_MIN maps to the lowest 16-bit sample */
        }
    }
    wmm_proj_free(&p);
}

static void test_serialization(void) {
    wmm_proj_t p, q;
    canvas_t *img = test_image(3, 2);
    sound_t *snd = test_sound(80, 4321, false);
    wmm_asset_t *a;
    wmm_clip_t *c;
    char *text, *text2;
    uint32_t n, n2;
    wmm_proj_init(&p, 8000);
    strlcpy(p.name, "A project: 50% \"quoted\"\nline", sizeof p.name);
    strlcpy(p.path, "C:\\Movies\\test.wmm", sizeof p.path);
    a = wmm_asset_add_canvas(&p, "asset\nname", img, 2000);
    a->snd = snd; a->snd_rate = 8000;
    strlcpy(a->path, "memory://generated", sizeof a->path);
    c = wmm_clip_add(&p, 0, WMM_CLIP_MEDIA, "clip\none", 20, 1500);
    c->asset_id = a->id; c->group_id = 7; p.next_group_id = 8;
    c->gen_col1 = 0xFFFFFFFFu; c->tr_color = 0xFFABCDEFu;
    strlcpy(c->text.text, "hello\nworld", sizeof c->text.text);
    strlcpy(c->text.subtext, "subtitle", sizeof c->text.subtext);
    c->text.bg_bar = true; c->text.bg_bar_col = 0xFF010203u;
    CHECK(wmm_clip_add_pc_kf(c, 100, -50, 60, 1500, 90));
    c = wmm_clip_add_fx(c, WMM_FX_COLOR_CORR) ? c : NULL;
    CHECK(c != NULL);
    if (c) {
        CHECK(wmm_fx_add_kf(&c->fx[0], 50, -10, 20, 30));
        c->fx[0].color = 0xFF112233u;
    }
    text = wmm_proj_serialize(&p, &n);
    CHECK(text != NULL && n > 0 && text[n] == 0);
    if (!text) { wmm_proj_free(&p); return; }
    CHECK(strstr(text, "WMM_PROJECT 1\n") == text && strstr(text, "\nEND\n") != NULL);
    wmm_proj_init(&q, 44100);
    if (!wmm_proj_deserialize(&q, text, n)) { fprintf(stderr, "Rejected project follows:\n"); fwrite(text, 1, n, stderr); }
    else CHECK(1);
    CHECK(q.ntracks == p.ntracks && q.nassets == p.nassets);
    CHECK(!strcmp(q.name, p.name) && !strcmp(q.path, p.path));
    CHECK(q.tracks[0].nclips == 1 && q.tracks[0].clips[0].npc_kfs == 1 && q.tracks[0].clips[0].nfx == 1);
    CHECK(q.tracks[0].clips[0].fx[0].nkfs == 1 && q.tracks[0].clips[0].fx[0].color == 0xFF112233u);
    CHECK(!strcmp(q.tracks[0].clips[0].text.text, "hello\nworld"));
    CHECK(q.next_group_id == 8);
    if (q.nassets && q.assets[0].img && q.assets[0].snd) {
        CHECK(q.assets[0].img != p.assets[0].img && q.assets[0].snd != p.assets[0].snd);
        CHECK(q.assets[0].img->w == 3 && q.assets[0].img->h == 2);
        CHECK(!memcmp(q.assets[0].img->px, p.assets[0].img->px, 3 * 2 * 4));
        CHECK(q.assets[0].snd->frames == 80 && !memcmp(q.assets[0].snd->pcm, p.assets[0].snd->pcm, 80 * 4));
    } else CHECK(0);
    text2 = wmm_proj_serialize(&q, &n2);
    CHECK(text2 != NULL && n2 == n && !memcmp(text, text2, n));
    free(text2);
    CHECK(!wmm_proj_deserialize(&q, text, n / 2));
    CHECK(!strcmp(q.name, p.name)); /* failed parse is transactional */
    {
        const char bad_version[] = "WMM_PROJECT 2\nEND\n";
        const char bad_size[] = "WMM_PROJECT 1\nP 0 360 30 8000 - -\nEND\n";
        CHECK(!wmm_proj_deserialize(&q, bad_version, (uint32_t)strlen(bad_version)));
        CHECK(!wmm_proj_deserialize(&q, bad_size, (uint32_t)strlen(bad_size)));
    }
    CHECK(!wmm_proj_deserialize(&q, NULL, 0));
    {
        wmm_proj_t malformed;
        const char embedded_nul[] = { 'W', 'M', 'M', 0, 'X' };
        CHECK(!wmm_proj_deserialize(&malformed, embedded_nul, sizeof embedded_nul));
    }
    free(text);
    wmm_proj_free(&q);
    wmm_proj_free(&p);
}

static void test_autodub_and_capture(void) {
    wmm_proj_t p;
    wmm_asset_t *voice, *cam;
    wmm_clip_t *c;
    char status[128];
    int n, st;
    wmm_proj_init(&p, 8000);
    voice = wmm_record_synthetic_voice(&p, 1200, "voice");
    CHECK(voice && voice->kind == WMM_ASSET_AUDIO && voice->duration_ms == 1200);
    c = wmm_clip_add(&p, 1, WMM_CLIP_MEDIA, "voice", 50, 1200);
    c->asset_id = voice->id;
    n = wmm_autodub_run(&p, "First caption. Second caption!\nThird caption?", 70, status, sizeof status);
    CHECK(n == 3 && strstr(status, "3 subtitle clips") != NULL);
    st = find_track_by_id(&p, p.tracks[p.ntracks - 1].id);
    CHECK(st >= 0 && p.tracks[st].nclips == n);
    if (st >= 0 && p.tracks[st].nclips == 3) {
        CHECK(!strcmp(p.tracks[st].clips[0].text.text, "First caption."));
        CHECK(p.tracks[st].clips[0].start_ms >= 50);
        CHECK(p.tracks[st].clips[2].start_ms + p.tracks[st].clips[2].duration_ms <= 1250);
    }
    CHECK(wmm_autodub_run(&p, "", 50, status, sizeof status) == -1);
    cam = wmm_record_synthetic_cam(&p, 16, 12, 15, 2500, "camera");
    CHECK(cam && cam->kind == WMM_ASSET_VIDEO && cam->width == 16 && cam->height == 12);
    CHECK(cam && cam->duration_ms == 2500 && cam->fps == 15.0f);
    CHECK(wmm_record_synthetic_cam(&p, 0, 12, 15, 100, NULL) == NULL);
    CHECK(wmm_record_synthetic_voice(&p, 0, NULL) == NULL);
    {
        wmm_proj_t fallback;
        wmm_proj_init(&fallback, 44100);
        CHECK(wmm_autodub_run(&fallback, "No audio here. Uses fallback.", 50, status, sizeof status) == 2);
        CHECK(strstr(status, "deterministic timing") != NULL);
        CHECK(fallback.tracks[fallback.ntracks - 1].nclips == 2);
        wmm_proj_free(&fallback);
    }
    wmm_proj_free(&p);
}

static void test_effects_titles_and_duplicate(void) {
    wmm_proj_t p, q;
    const int W = 48, H = 32;
    uint32_t *buf = (uint32_t *)malloc((W * H + 2) * sizeof *buf);
    uint32_t *tmp = (uint32_t *)malloc((W * H + 2) * sizeof *tmp);
    uint32_t *base = (uint32_t *)malloc((W * H) * sizeof *base);
    int i;
    CHECK(buf && tmp && base);
    if (!buf || !tmp || !base) { free(buf); free(tmp); free(base); return; }
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++)
        base[y * W + x] = RGB((x * 5 + 20) & 255, (y * 7 + 40) & 255, ((x + y) * 3 + 80) & 255);

    /* Verify all 32 effects have names, sensible defaults, and run cleanly without OOB */
    for (i = 0; i < WMM_FX_COUNT; i++) {
        wmm_fx_inst_t fx;
        memset(&fx, 0, sizeof fx);
        CHECK(wmm_fx_names[i] && wmm_fx_names[i][0]);
        CHECK(wmm_fx_p1_names[i] && wmm_fx_p1_names[i][0]);
        CHECK(wmm_fx_p2_names[i] && wmm_fx_p2_names[i][0]);
        CHECK(wmm_fx_p3_names[i] && wmm_fx_p3_names[i][0]);
        fx.kind = i;
        fx.enabled = true;
        wmm_fx_defaults(i, &fx.p1, &fx.p2, &fx.p3, &fx.color);
        buf[0] = 0xCAFEBABEu; buf[W * H + 1] = 0xCAFEBABEu;
        tmp[0] = 0xDEADBEEFu; tmp[W * H + 1] = 0xDEADBEEFu;
        memcpy(buf + 1, base, (size_t)W * H * sizeof *base);
        wmm_fx_apply(buf + 1, tmp + 1, W, H, &fx, 500);
        CHECK(buf[0] == 0xCAFEBABEu && buf[W * H + 1] == 0xCAFEBABEu);
        CHECK(tmp[0] == 0xDEADBEEFu && tmp[W * H + 1] == 0xDEADBEEFu);
    }

    /* Verify all 14 title templates preserve user strings and render cleanly */
    for (i = 0; i < WMM_TPL_COUNT; i++) {
        wmm_text_t t;
        int nonzero = 0;
        memset(&t, 0, sizeof t);
        CHECK(wmm_tpl_names[i] && wmm_tpl_names[i][0]);
        strlcpy(t.text, "WRLD", sizeof t.text);
        strlcpy(t.subtext, "Movie", sizeof t.subtext);
        wmm_text_apply_template(&t, i);
        CHECK(!strcmp(t.text, "WRLD") && !strcmp(t.subtext, "Movie"));
        CHECK(t.anim >= 0 && t.anim < WMM_TANIM_COUNT);
        memset(buf + 1, 0, (size_t)W * H * sizeof *buf);
        buf[0] = 0xCAFEBABEu; buf[W * H + 1] = 0xCAFEBABEu;
        wmm_text_render(buf + 1, tmp + 1, W, H, &t, 1500, 3000);
        CHECK(buf[0] == 0xCAFEBABEu && buf[W * H + 1] == 0xCAFEBABEu);
        for (int k = 1; k <= W * H; k++) if (buf[k] != 0) nonzero++;
        CHECK(nonzero > 0);
    }

    /* Verify all 25 title animations across intro, hold, and outro timestamps */
    for (i = 0; i < WMM_TANIM_COUNT; i++) {
        static const int32_t times[5] = { 0, 250, 1500, 2600, 2950 };
        wmm_text_t t;
        CHECK(wmm_tanim_names[i] && wmm_tanim_names[i][0]);
        memset(&t, 0, sizeof t);
        strlcpy(t.text, "TEST", sizeof t.text);
        strlcpy(t.subtext, "SUB", sizeof t.subtext);
        wmm_text_apply_template(&t, WMM_TPL_XP_BLUE_CARD);
        t.anim = i;
        for (int ti = 0; ti < 5; ti++) {
            memset(buf + 1, 0, (size_t)W * H * sizeof *buf);
            buf[0] = 0xCAFEBABEu; buf[W * H + 1] = 0xCAFEBABEu;
            wmm_text_render(buf + 1, tmp + 1, W, H, &t, times[ti], 3000);
            CHECK(buf[0] == 0xCAFEBABEu && buf[W * H + 1] == 0xCAFEBABEu);
        }
    }

    /* Verify clip duplication deep-copies FX/keyframes and round-trips new FX & animations */
    wmm_proj_init(&p, 8000);
    {
        wmm_clip_t *c = wmm_clip_add(&p, 0, WMM_CLIP_TEXT, "News", 100, 3000);
        wmm_clip_t *dup;
        char *saved;
        uint32_t sn;
        CHECK(c != NULL);
        if (c) {
            strlcpy(c->text.text, "EXTRA!", sizeof c->text.text);
            wmm_text_apply_template(&c->text, WMM_TPL_WMM_NEWSPAPER);
            CHECK(c->text.anim == WMM_TANIM_NEWSPAPER);
            CHECK(wmm_clip_add_fx(c, WMM_FX_WATERCOLOR) != NULL);
            CHECK(wmm_clip_add_fx(c, WMM_FX_GLOW_DREAM) != NULL);
            CHECK(wmm_clip_add_pc_kf(c, 500, 10, -10, 1200, 45));
            dup = wmm_clip_duplicate(&p, 0, 0);
            CHECK(dup != NULL);
            if (dup) {
                CHECK(dup->id != c->id && dup->start_ms == 3100 && dup->duration_ms == 3000);
                CHECK(dup->nfx == 2 && dup->npc_kfs == 1);
                CHECK(dup->fx != c->fx && dup->pc_kfs != c->pc_kfs);
                CHECK(dup->text.anim == WMM_TANIM_NEWSPAPER);
            }
            saved = wmm_proj_serialize(&p, &sn);
            CHECK(saved != NULL);
            wmm_proj_init(&q, 8000);
            CHECK(saved && wmm_proj_deserialize(&q, saved, sn));
            CHECK(q.tracks[0].nclips == 2);
            if (q.tracks[0].nclips == 2) {
                CHECK(q.tracks[0].clips[1].text.anim == WMM_TANIM_NEWSPAPER);
                CHECK(q.tracks[0].clips[1].nfx == 2 && q.tracks[0].clips[1].fx[0].kind == WMM_FX_WATERCOLOR);
            }
            free(saved);
            wmm_proj_free(&q);
        }
    }
    wmm_proj_free(&p);
    free(buf); free(tmp); free(base);
}

static void export_artifact(const char *name, const uint8_t *data, uint32_t n) {
    const char *dir = getenv("WMM_TEST_ARTIFACTS");
    if (!dir || !*dir || !data || !n) return;
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "wb");
    if (f) { fwrite(data, 1, n, f); fclose(f); }
}

static void test_compressed_exports(void) {
    wmm_proj_t p;
    wmm_clip_t *c;
    wmm_asset_t *voice;
    uint8_t *out;
    uint32_t n;
    int silent = 0;
    wmm_proj_init(&p, 44100);
    c = wmm_clip_add(&p, 0, WMM_CLIP_GENERATOR, "three frames", 0, 120);
    CHECK(c != NULL);
    if (c) { c->gen_kind = WMM_GEN_PLASMA; c->gen_speed = 500; }
    voice = wmm_record_synthetic_voice(&p, 120, "voice");
    CHECK(voice != NULL);
    if (voice) {
        c = wmm_clip_add(&p, 1, WMM_CLIP_MEDIA, "voice", 0, 120);
        CHECK(c != NULL);
        if (c) c->asset_id = voice->id;
    }
    out = wmm_export_gif(&p, 16, 16, 25, &n, NULL, NULL);
    CHECK(out && n > 800 && !memcmp(out, "GIF89a", 6) && out[n - 1] == 0x3B);
    if (out) CHECK(find_bytes(out, n, "NETSCAPE2.0", 11) != NULL);
    export_artifact("test.gif", out, n); free(out);
    out = wmm_export_mp3(&p, &n, NULL, NULL);
    CHECK(out && n > 32 && out[0] == 0xFF && (out[1] & 0xE0) == 0xE0);
    export_artifact("test.mp3", out, n); free(out);
    out = wmm_export_ogg(&p, &n, NULL, NULL);
    CHECK(out && n > 100 && !memcmp(out, "OggS", 4));
    if (out) CHECK(find_bytes(out, n, "\x01vorbis", 7) != NULL);
    export_artifact("test.ogg", out, n); free(out);
    out = wmm_export_mp4(&p, 16, 16, 25, &n, NULL, NULL);
    CHECK(out && n > 100 && !memcmp(out + 4, "ftyp", 4));
    if (out) { CHECK(find_bytes(out, n, "avc1", 4) != NULL); CHECK(find_bytes(out, n, "sowt", 4) != NULL); }
    export_artifact("test.mp4", out, n); free(out);
    out = wmm_export_mkv(&p, 16, 16, 25, &n, NULL, NULL);
    CHECK(out && n > 100 && out[0] == 0x1A && out[1] == 0x45 && out[2] == 0xDF && out[3] == 0xA3);
    if (out) { CHECK(find_bytes(out, n, "V_MS/VFW/FOURCC", 15) != NULL); CHECK(find_bytes(out, n, "A_PCM/INT/LIT", 13) != NULL); }
    export_artifact("test.mkv", out, n); free(out);
    out = wmm_export_wmv(&p, 16, 16, 25, &n, NULL, NULL);
    CHECK(out == NULL && n == 0); /* ASF is deliberately not advertised while its writer is incomplete. */
    wmm_proj_free(&p);
    (void)silent;
}

static void test_audio_frame_accuracy(void) {
    wmm_proj_t p;
    sound_t *snd = (sound_t *)calloc(1, sizeof *snd);
    wmm_asset_t *a;
    wmm_clip_t *c;
    int16_t first[64 * 2], second[64 * 2], exported[32 * 2];
    int i;
    CHECK(snd != NULL);
    if (!snd) return;
    snd->frames = 48000;
    snd->pcm = (int16_t *)malloc((size_t)snd->frames * 4);
    CHECK(snd->pcm != NULL);
    if (!snd->pcm) { free(snd); return; }
    for (i = 0; i < (int)snd->frames; i++) {
        int16_t v = (int16_t)((i % 20000) - 10000);
        snd->pcm[i * 2] = snd->pcm[i * 2 + 1] = v;
    }
    wmm_proj_init(&p, 48000);
    a = wmm_asset_add_sound(&p, "ramp", snd, 48000);
    CHECK(a != NULL);
    c = wmm_clip_add(&p, 1, WMM_CLIP_MEDIA, "ramp", 0, 1000);
    CHECK(c != NULL);
    c->asset_id = a->id;
    /* Every output frame must advance one source frame, not hold it for 48 ms. */
    wmm_mix_audio_frames(&p, first, 64, 0);
    wmm_mix_audio_frames(&p, second, 64, 64);
    for (i = 0; i < 64; i++) {
        CHECK(first[i * 2] == (i % 20000) - 10000);
        CHECK(second[i * 2] == ((i + 64) % 20000) - 10000);
    }
    /* Export starts at the exact frame too, not at src_start interpreted as ms. */
    extern void wmm_test_mix_resampled(wmm_proj_t *, int16_t *, int, int, uint32_t);
    wmm_test_mix_resampled(&p, exported, 32, 48000, 1024);
    for (i = 0; i < 32; i++)
        CHECK(exported[i * 2] == ((i + 1024) % 20000) - 10000);
    wmm_proj_free(&p);
}

int main(void) {
    for (int i = 0; i < WMM_EXP_COUNT; i++) {
        CHECK(wmm_exp_names[i] && wmm_exp_names[i][0]);
        CHECK(wmm_exp_exts[i] && wmm_exp_exts[i][0]);
    }
    test_dynamic_model();
    test_edit_operations();
    test_render_and_mix();
    test_audio_frame_accuracy();
    test_wav_avi_and_import();
    test_serialization();
    test_autodub_and_capture();
    test_effects_titles_and_duplicate();
    test_compressed_exports();
    printf("wmmtest: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
#endif
