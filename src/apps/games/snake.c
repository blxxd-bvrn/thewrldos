/* GARDEN SERPENT — a hand-drawn rainforest maze. The snake moves smoothly
 * between cells, follows an input queue, and can collect glowing sunfruit
 * for a short-lived bonus. Three garden modes change pace and thickets. */
#include "arcade.h"
#include "audio.h"

#define SW 28
#define SH 20
#define CELL 22
#define OX 56
#define OY 70
#define SWW 728
#define SHH 540
#define MAX_SP 96

typedef struct { float x, y, vx, vy, life, max, size; uint32_t col; } leaf_t;
typedef struct { float x, y; int life, total; char text[24]; uint32_t col; } spark_t;
enum { SA_MUSIC, SA_SELECT, SA_START, SA_TURN, SA_FRUIT, SA_GOLD, SA_FAIL, SA_WIN, SA_COUNT };
typedef struct {
    sound_t *snd[SA_COUNT];
    int music_voice, rate;
    bool loaded, fail_played;
} sn_audio_t;
typedef struct {
    arcade_t a;
    sn_audio_t audio;
    int x[SW * SH], y[SW * SH], oldx[SW * SH], oldy[SW * SH];
    int len, dir, pending[3], npending;
    int fx, fy, golden_x, golden_y, golden_ms, eaten, combo, combo_ms;
    int score, acc, step_ms, countdown, dying, tick;
    bool started, obstacles[SH][SW], golden;
    float progress;
    leaf_t leaf[MAX_SP]; int nleaf;
    spark_t spark[8];
} snake_t;

static float cosf_sn(float a) { while (a > 3.14159265f) a -= 6.2831853f; while (a < -3.14159265f) a += 6.2831853f; float a2 = a * a; return 1 - a2 / 2 * (1 - a2 / 12 * (1 - a2 / 30 * (1 - a2 / 56))); }
static float sinf_sn(float a) { return cosf_sn(a - 1.5707963f); }
/* Keep the PRNG unsigned: rand_next() returns a full 32-bit value, and a
 * signed remainder could yield negative board coordinates (food and stones
 * placed off-screen or out of bounds). */
static uint32_t rnd_sn(snake_t *s) { (void)s; return rand_next(); }
static float abs_sn(float v) { return v < 0 ? -v : v; }
static bool occupied(snake_t *s, int x, int y) {
    if (s->obstacles[y][x]) return true;
    for (int i = 0; i < s->len; i++) if (s->x[i] == x && s->y[i] == y) return true;
    return false;
}
static bool spawn_food(snake_t *s, int *px, int *py) {
    for (int n = 0; n < 250; n++) {
        int x = 1 + rnd_sn(s) % (SW - 2), y = 1 + rnd_sn(s) % (SH - 2);
        if (occupied(s, x, y)) continue;
        if (x == s->fx && y == s->fy) continue;
        if (x == s->golden_x && y == s->golden_y) continue;
        *px = x; *py = y; return true;
    }
    for (int y = 1; y < SH - 1; y++) for (int x = 1; x < SW - 1; x++)
        if (!occupied(s, x, y) && !(x == s->fx && y == s->fy) && !(x == s->golden_x && y == s->golden_y)) {
            *px = x; *py = y; return true;
        }
    return false;
}
static void burst(snake_t *s, float x, float y, int count, uint32_t color) {
    for (int n = 0; n < count; n++) {
        for (int i = 0; i < MAX_SP; i++) if (s->leaf[i].life <= 0) {
            float ang = (rnd_sn(s) % 628) / 100.0f, speed = .7f + (rnd_sn(s) % 80) / 50.0f;
            int life = 22 + rnd_sn(s) % 22;
            s->leaf[i] = (leaf_t){ x, y, cosf_sn(ang) * speed, sinf_sn(ang) * speed - .4f, (float)life, (float)life, 1.5f + (rnd_sn(s) % 20) / 8.0f, color };
            break;
        }
    }
}
static void spark(snake_t *s, float x, float y, const char *text, uint32_t col) {
    for (int i = 0; i < 8; i++) if (!s->spark[i].life) {
        s->spark[i] = (spark_t){ x, y, 46, 46, "", 0 }; strlcpy(s->spark[i].text, text, sizeof s->spark[i].text);
        s->spark[i].col = col; break;
    }
}
/* ---------------- Garden Serpent's own HD soundtrack and effects ---------------- */
static const char *const sn_audio_files[SA_COUNT] = {
    "snake-music.mp3", "snake-select.wav", "snake-start.wav", "snake-turn.wav",
    "snake-fruit.wav", "snake-gold.wav", "snake-fail.wav", "snake-win.wav"
};
static sound_t *sn_load_sound(const char *name) {
    char path[128], err[64];
    snprintf(path, sizeof path, "C:\\WRLD\\Arcade\\Audio\\%s", name);
    uint32_t len = 0;
    uint8_t *data = vfs_read_file(path, &len);
    if (!data) return NULL;
    sound_t *snd = sound_load(data, len, NULL, err, sizeof err);
    kfree(data);
    return snd;
}
static void sn_audio_stop(snake_t *s) {
    sn_audio_t *au = &s->audio;
    if (au->snd[SA_MUSIC] && au->music_voice >= 0)
        audio_voice_stop(au->music_voice, au->snd[SA_MUSIC]);
    au->music_voice = -1;
}
static void sn_audio_clear(snake_t *s) {
    sn_audio_stop(s);
    for (int i = 0; i < SA_COUNT; i++) {
        if (s->audio.snd[i]) sound_free(s->audio.snd[i]);
        s->audio.snd[i] = NULL;
    }
    s->audio.loaded = false;
    s->audio.rate = 0;
}
static void sn_audio_ensure(snake_t *s) {
    if (!audio_present()) return;
    sn_audio_t *au = &s->audio;
    if (au->loaded && au->rate == audio_rate()) return;
    sn_audio_clear(s);
    for (int i = 0; i < SA_COUNT; i++) au->snd[i] = sn_load_sound(sn_audio_files[i]);
    au->music_voice = -1;
    au->rate = audio_rate();
    au->loaded = true;
}
static void sn_sfx(snake_t *s, int id, int level) {
    sn_audio_ensure(s);
    sn_audio_t *au = &s->audio;
    if (!au->loaded || id < 0 || id >= SA_COUNT || !au->snd[id]) return;
    int gain = s->a.effects * 25 * level / 100;
    if (gain > 0) audio_play_volume(au->snd[id], gain);
}
static void sn_audio_tick(snake_t *s, int ms) {
    (void)ms;
    if (!audio_present()) { sn_audio_stop(s); return; }
    sn_audio_ensure(s);
    sn_audio_t *au = &s->audio;
    sound_t *mus = au->snd[SA_MUSIC];
    if (!mus) return;
    int gain = s->a.music * 25;
    if (s->a.mode == ARC_PAUSE) gain = gain * 45 / 100;
    if (gain <= 0) { sn_audio_stop(s); return; }
    if (au->music_voice < 0 || !audio_voice_active(au->music_voice, mus))
        au->music_voice = audio_play_volume(mus, gain);
    else
        audio_voice_volume(au->music_voice, mus, gain);
}
static void sn_audio_event(void *data, int event) {
    snake_t *s = data;
    switch (event) {
    case ARC_SFX_SELECT: sn_sfx(s, SA_SELECT, 85); break;
    case ARC_SFX_START: sn_sfx(s, SA_START, 95); break;
    case ARC_SFX_FAIL:
        if (!s->audio.fail_played) sn_sfx(s, SA_FAIL, 95);
        s->audio.fail_played = false;
        break;
    case ARC_SFX_SUCCESS: sn_sfx(s, SA_WIN, 95); break;
    }
}
static void sn_reset(void *data) {
    snake_t *s = data; arcade_t *a = &s->a;
    s->audio.fail_played = false;
    memset(s->obstacles, 0, sizeof s->obstacles);
    s->len = 4; for (int i = 0; i < 4; i++) { s->x[i] = 8 - i; s->y[i] = 10; s->oldx[i] = s->x[i]; s->oldy[i] = s->y[i]; }
    s->dir = 0; s->npending = 0; s->score = 0; s->eaten = 0; s->combo = 0; s->combo_ms = 0;
    s->golden = false; s->golden_x = s->golden_y = -1; s->golden_ms = 0;
    /* Start immediately with the first fruit already on the board, so the
     * player never has to wait through a countdown for food to appear. */
    s->started = true; s->dying = 0; s->acc = 0; s->progress = 0; s->countdown = 0; s->tick = 0;
    s->nleaf = 0; for (int i = 0; i < MAX_SP; i++) s->leaf[i].life = 0;
    for (int i = 0; i < 8; i++) s->spark[i].life = 0;
    if (a->option == 2) {
        for (int n = 0; n < 13; n++) {
            int x = 2 + rnd_sn(s) % (SW - 4), y = 2 + rnd_sn(s) % (SH - 4);
            if ((x >= 6 && x <= 12 && y >= 7 && y <= 13) || occupied(s, x, y) || (abs_sn((float)(x - 16)) + abs_sn((float)(y - 10)) < 4)) continue;
            s->obstacles[y][x] = true;
        }
    }
    s->fx = 16; s->fy = 10; spawn_food(s, &s->fx, &s->fy);
    s->step_ms = a->option == 0 ? 155 : a->option == 1 ? 126 : 108;
    snprintf(a->stats, sizeof a->stats, "Length 4  /  %s", a->option == 0 ? "Gentle pace" : a->option == 1 ? "Garden classic" : "Wild thicket");
}
static void die(snake_t *s) {
    if (s->dying) return;
    s->dying = 620;
    for (int i = 0; i < MIN(s->len, 12); i++)
        burst(s, OX + s->x[i] * CELL + 11, OY + s->y[i] * CELL + 11, 5, i ? HEX(0xa5ee42) : HEX(0xffd968));
    snprintf(s->a.stats, sizeof s->a.stats, "Length %d  /  %d fruit  /  %d pts", s->len, s->eaten, s->score);
    s->audio.fail_played = true;
    sn_sfx(s, SA_FAIL, 95);
}
static void step_snake(snake_t *s) {
    if (s->npending > 0) { s->dir = s->pending[0]; for (int i = 1; i < s->npending; i++) s->pending[i - 1] = s->pending[i]; s->npending--; }
    for (int i = 0; i < s->len; i++) { s->oldx[i] = s->x[i]; s->oldy[i] = s->y[i]; }
    static const int dx[] = { 1, 0, -1, 0 }, dy[] = { 0, 1, 0, -1 };
    int nx = s->x[0] + dx[s->dir], ny = s->y[0] + dy[s->dir];
    if (nx < 0 || ny < 0 || nx >= SW || ny >= SH || s->obstacles[ny][nx]) { die(s); return; }
    for (int i = 0; i < s->len - 1; i++) if (s->x[i] == nx && s->y[i] == ny) { die(s); return; }
    bool eat = nx == s->fx && ny == s->fy;
    bool gold = s->golden && nx == s->golden_x && ny == s->golden_y;
    if (eat || gold) {
        if (s->len < SW * SH) {
            s->oldx[s->len] = s->oldx[s->len - 1]; s->oldy[s->len] = s->oldy[s->len - 1]; s->len++;
        }
    }
    for (int i = s->len - 1; i > 0; i--) { s->x[i] = s->x[i - 1]; s->y[i] = s->y[i - 1]; }
    s->x[0] = nx; s->y[0] = ny;
    if (eat || gold) {
        int points = gold ? 50 : 10 + MIN(s->combo, 5) * 2;
        s->combo++; s->combo_ms = 6500; s->score += points; s->eaten++;
        s->a.score = s->score;
        char txt[28]; snprintf(txt, sizeof txt, "+%d%s", points, gold ? " GOLDEN!" : "");
        spark(s, OX + nx * CELL + 10, OY + ny * CELL - 1, txt, gold ? HEX(0xfff47c) : HEX(0xe4ff7d));
        burst(s, OX + nx * CELL + 11, OY + ny * CELL + 11, gold ? 26 : 15, gold ? HEX(0xffe86a) : HEX(0xff7f4f));
        if (gold) {
            s->golden = false; s->golden_ms = 0; spawn_food(s, &s->fx, &s->fy); sn_sfx(s, SA_GOLD, 100);
        } else {
            spawn_food(s, &s->fx, &s->fy); sn_sfx(s, SA_FRUIT, 90);
            if (s->eaten % 5 == 0 && !s->golden) {
                int gx, gy;
                for (int n = 0; n < 80; n++) { int x = 1 + rnd_sn(s) % (SW - 2), y = 1 + rnd_sn(s) % (SH - 2); if (!occupied(s, x, y) && !(x == s->fx && y == s->fy)) { gx = x; gy = y; s->golden = true; s->golden_x = gx; s->golden_y = gy; s->golden_ms = 7200; break; } }
            }
        }
        int base = s->a.option == 0 ? 155 : s->a.option == 1 ? 126 : 108;
        s->step_ms = MAX(58, base - s->eaten * 2);
        snprintf(s->a.stats, sizeof s->a.stats, "Length %d  /  %d fruit  /  %d pts", s->len, s->eaten, s->score);
    }
}
static void sn_update(void *data, int ms) {
    snake_t *s = data;
    if (s->dying) {
        s->dying -= ms;
        for (int i = 0; i < MAX_SP; i++) if (s->leaf[i].life > 0) {
            leaf_t *q = &s->leaf[i]; q->x += q->vx; q->y += q->vy; q->vy += .05f; q->vx *= .985f; q->life--;
        }
        for (int i = 0; i < 8; i++) if (s->spark[i].life > 0) { s->spark[i].y -= .5f; s->spark[i].life--; }
        if (s->dying <= 0) arcade_finish(&s->a, false);
        return;
    }
    if (s->countdown > 0) {
        s->countdown -= ms;
        if (s->countdown <= 0) { s->started = true; s->acc = 0; }
        return;
    }
    if (s->combo_ms > 0) { s->combo_ms -= ms; if (s->combo_ms <= 0) s->combo = 0; }
    if (s->golden && s->golden_ms > 0) { s->golden_ms -= ms; if (s->golden_ms <= 0) s->golden = false; }
    s->acc += ms;
    while (s->acc >= s->step_ms && !s->dying) { s->acc -= s->step_ms; step_snake(s); s->tick++; }
    s->progress = s->dying ? 1.0f : CLAMP((float)s->acc / s->step_ms, 0, 1);
    for (int i = 0; i < MAX_SP; i++) if (s->leaf[i].life > 0) {
        leaf_t *q = &s->leaf[i]; q->x += q->vx; q->y += q->vy; q->vy += .045f; q->vx *= .985f; q->life--;
    }
    for (int i = 0; i < 8; i++) if (s->spark[i].life > 0) { s->spark[i].y -= .42f; s->spark[i].life--; }
}
static void add_dir(snake_t *s, int dir) {
    if (s->dying || s->countdown > 0) return;
    int last = s->npending ? s->pending[s->npending - 1] : s->dir;
    if (dir == last || (dir + 2) % 4 == last) return;
    if (s->npending < (int)ARRAY_LEN(s->pending)) {
        s->pending[s->npending++] = dir; sn_sfx(s, SA_TURN, 70);
    }
}
static void sn_key(void *data, int key, bool down) {
    snake_t *s = data; if (!down || s->dying) return;
    if (key == KEY_UP || key == 'w') add_dir(s, 3);
    else if (key == KEY_DOWN || key == 's') add_dir(s, 1);
    else if (key == KEY_LEFT || key == 'a') add_dir(s, 2);
    else if (key == KEY_RIGHT || key == 'd') add_dir(s, 0);
    else if (key == ' ' && s->countdown > 0) { s->countdown = 0; s->started = true; }
}
static void sn_mouse(void *data, int type, int x, int y, int btn) { (void)data; (void)x; (void)y; (void)btn; (void)type; }
static void sn_release(void *data) { (void)data; }
static void sn_audio_stop_cb(void *data) { sn_audio_stop(data); }
static void sn_audio_tick_cb(void *data, int ms) { sn_audio_tick(data, ms); }
static void sn_free(void *data) {
    snake_t *s = data;
    sn_audio_clear(s);
    kfree(s);
}

static void circle_alpha(canvas_t *c, int cx, int cy, int r, uint32_t color, int alpha) {
    for (int y = -r; y <= r; y++) for (int x = -r; x <= r; x++) {
        int d = x * x + y * y; if (d <= r * r) blend_pixel(c, cx + x, cy + y, color, alpha);
    }
}
static void draw_garden(snake_t *s, canvas_t *c) {
    arcade_t *a = &s->a;
    if (a->board) blit(c, 0, 0, a->board, 0, 0, SWW, SHH);
    else { gfx_clear(c, HEX(0x123a2c)); }
    /* Thicket stones, with hand-drawn moss and glints. */
    for (int y = 0; y < SH; y++) for (int x = 0; x < SW; x++) if (s->obstacles[y][x]) {
        int cx = OX + x * CELL + 11, cy = OY + y * CELL + 11;
        fill_circle(c, cx + 2, cy + 3, 10, HEX(0x0b2a27)); fill_circle(c, cx, cy, 10, HEX(0x5a7b78));
        fill_circle(c, cx - 2, cy - 3, 7, HEX(0x8baa9e)); fill_circle(c, cx + 4, cy + 4, 3, HEX(0x365856));
        fill_circle(c, cx - 5, cy + 2, 3, HEX(0x76a656)); fill_circle(c, cx + 1, cy - 6, 2, HEX(0x99c879));
    }
    /* Sunfruit: an apple that bobs and pulses, or the rare golden one. */
    if (s->golden) {
        int cx = OX + s->golden_x * CELL + 11, cy = OY + s->golden_y * CELL + 11 + (int)(2 * sinf_sn(s->tick * .35f));
        int pulse = 10 + (int)(5 * (1 + sinf_sn((float)(timer_ticks() % 1000) * .012f)));
        circle_alpha(c, cx, cy, pulse + 7, HEX(0xffd250), 34);
        draw_circle(c, cx, cy, pulse + 2, HEX(0xffef92)); arcade_sprite(a, c, 11, cx, cy, 24, 255);
        fill_rect(c, OX + 56, OY - 8, 200, 3, HEX(0x244130));
        fill_rect(c, OX + 56, OY - 8, s->golden_ms * 200 / 7200, 3, HEX(0xffde58));
        draw_text(c, arc_mono(10), OX + 265, OY - 13, "SUNFRUIT", HEX(0xffe36e));
    } else {
        /* Food is visible from the first frame of the run. A painted apple
         * base keeps it readable even if the sprite sheet fails to load. */
        int cx = OX + s->fx * CELL + 11, cy = OY + s->fy * CELL + 11 + (int)(1.6f * sinf_sn(s->tick * .42f));
        circle_alpha(c, cx, cy, 17, HEX(0xff6a3e), 46);
        fill_circle(c, cx, cy + 1, 12, HEX(0x8f1d18));
        fill_circle(c, cx, cy, 11, HEX(0xe83f2b));
        fill_circle(c, cx - 4, cy - 4, 3, HEX(0xffb49a));
        arcade_sprite(a, c, 10, cx, cy, 27, 255);
    }
    /* Connect consecutive interpolated segments so the body flows around corners. */
    for (int i = s->len - 1; i >= 1; i--) {
        float t = s->dying ? 0.0f : s->progress;
        float ax = OX + s->oldx[i] * CELL + 11, ay = OY + s->oldy[i] * CELL + 11;
        ax += (OX + s->x[i] * CELL + 11 - ax) * t; ay += (OY + s->y[i] * CELL + 11 - ay) * t;
        float bx = OX + s->oldx[i-1] * CELL + 11, by = OY + s->oldy[i-1] * CELL + 11;
        bx += (OX + s->x[i-1] * CELL + 11 - bx) * t; by += (OY + s->y[i-1] * CELL + 11 - by) * t;
        float taper = i == s->len - 1 ? .72f : i > s->len - 3 ? .86f : 1.0f;
        draw_thick_line(c, (int)ax, (int)ay, (int)bx, (int)by, MAX(2, (int)(13 * taper)), HEX(0x0c2c28));
        draw_thick_line(c, (int)ax, (int)ay, (int)bx, (int)by, MAX(1, (int)(10.5f * taper)), i & 1 ? HEX(0x4bb43d) : HEX(0x72cf49));
    }
    /* Interpolated coils, tail first, with striped scutes and tiny highlights. */
    for (int i = s->len - 1; i >= 1; i--) {
        float t = s->dying ? 0.0f : s->progress;
        float x0 = OX + s->oldx[i] * CELL + 11, y0 = OY + s->oldy[i] * CELL + 11;
        float x = x0 + (OX + s->x[i] * CELL + 11 - x0) * t, y = y0 + (OY + s->y[i] * CELL + 11 - y0) * t;
        float taper = i == s->len - 1 ? .72f : i > s->len - 3 ? .86f : 1.0f;
        if (i > 1) {
            fill_circle(c, (int)x + 1, (int)y + 3, (int)(9.5f * taper), HEX(0x0c2c28));
            fill_circle(c, (int)x, (int)y, (int)(9.6f * taper), HEX(0x2c8e35));
        }
        uint32_t body = i & 1 ? HEX(0x64c942) : HEX(0x9eea4d);
        fill_circle(c, (int)x, (int)y, (int)(8.5f * taper), body);
        if (i > 1 && i % 2) fill_circle(c, (int)(x - 2), (int)(y - 3), (int)(5.5f * taper), HEX(0xb6f25c));
        if (i > 2 && (i & 3) == 0) {
            fill_round_rect(c, (int)x - 2, (int)y - 3, 4, 4, 1, HEX(0x258d58));
            fill_circle(c, (int)x - 1, (int)y - 2, 1, HEX(0x85ee8b));
        }
        if (i > 1) fill_circle(c, (int)x + 2, (int)y + 3, 1, HEX(0x1d672b));
    }
    /* Head: the illustrated orbit tile carries the eyes and tongue. */
    {
        float t = s->dying ? 0 : s->progress;
        float x = OX + (s->oldx[0] * CELL + 11) + ((s->x[0] * CELL + 11) - (s->oldx[0] * CELL + 11)) * t;
        float y = OY + (s->oldy[0] * CELL + 11) + ((s->y[0] * CELL + 11) - (s->oldy[0] * CELL + 11)) * t;
        int frame = s->dir + (((timer_ticks() % 3600) < 150) ? 4 : 0);
        circle_alpha(c, (int)x + 2, (int)y + 4, 12, HEX(0x061f1b), 85);
        arcade_sprite(a, c, frame, (int)x, (int)y, 31, 255);
        if (s->dying) blend_rect(c, OX, OY, SW * CELL, SH * CELL, HEX(0xff712e), 33);
    }
    /* Floating fruit leaves and golden motes. */
    for (int i = 0; i < MAX_SP; i++) {
        leaf_t *q = &s->leaf[i]; if (q->life <= 0) continue;
        int al = (int)(q->life * 255 / q->max);
        circle_alpha(c, (int)q->x, (int)q->y, MAX(1, (int)q->size), q->col, CLAMP(al, 0, 255));
    }
    /* Top strip is the plant-status HUD. */
    fill_round_rect_blend(c, 89, 12, 551, 45, 22, HEX(0x041b18), 216);
    draw_text(c, arc_mono(10), 109, 18, "SCORE", HEX(0xb4dc8d));
    char b[40]; snprintf(b, sizeof b, "%06d", s->score); draw_text(c, FONT_LARGE_BOLD, 107, 29, b, HEX(0xfff2a6));
    draw_text(c, arc_mono(10), 291, 18, "VINE LENGTH", HEX(0xb4dc8d));
    snprintf(b, sizeof b, "%02d", s->len); draw_text(c, FONT_LARGE_BOLD, 289, 29, b, HEX(0xd7ffae));
    draw_text(c, arc_mono(10), 477, 18, "BEST HARVEST", HEX(0xb4dc8d));
    snprintf(b, sizeof b, "%06d", MAX(s->score, s->a.best)); draw_text(c, font_sized(FAM_SANS, 24, true, false), 475, 28, b, HEX(0x9ee8ff));
    if (s->combo > 1 && s->combo_ms > 0) {
        snprintf(b, sizeof b, "COMBO x%d", s->combo);
        draw_text(c, arc_mono(10), SWW - 56 - text_width(arc_mono(10), b), 70, b, HEX(0xffeb82));
    }
    for (int i = 0; i < 8; i++) if (s->spark[i].life > 0) {
        spark_t *q = &s->spark[i]; int tw = text_width(FONT_UI_BOLD, q->text);
        blend_rect(c, (int)q->x - tw / 2 - 3, (int)q->y, tw + 6, 16, HEX(0x06251e), 190);
        draw_text(c, FONT_UI_BOLD, (int)q->x - tw / 2, (int)q->y, q->text, q->col);
    }
    if (s->countdown > 0) {
        int box = 308, bx = (SWW - box) / 2, by = 235;
        fill_round_rect_blend(c, bx, by, box, 88, 20, HEX(0x041f1c), 226);
        draw_round_rect(c, bx, by, box, 88, 20, HEX(0xffd86a));
        draw_text_centered(c, arc_font(24), R(bx, by + 10, box, 29), "ENTER THE GARDEN", HEX(0xffffb6));
        draw_text_centered(c, font_sized(FAM_SANS, 13, false, false), R(bx, by + 43, box, 17), s->a.option == 0 ? "Gentle pace" : s->a.option == 1 ? "Garden classic" : "Wild thicket", HEX(0xcee8b2));
        fill_round_rect(c, bx + 35, by + 67, box - 70, 5, 2, HEX(0x2f5845));
        fill_round_rect(c, bx + 35, by + 67, (box - 70) * (1300 - s->countdown) / 1300, 5, 2, HEX(0xffd86a));
    }
}
static const arcade_game_t snake_game = {
    .id = ARC_SNAKE, .width = SWW, .height = SHH, .icon = ICON_GAME, .tick_ms = 16,
    .name = "Garden Serpent", .asset = "snake", .best_key = "snake_best",
    .start = "Enter the garden",
    .hint = "Guide the serpent through the leaves. Eat apples to grow; every fifth fruit is reborn as a short-lived golden sunfruit worth extra. Do not bite your own tail, a stone, or the garden wall. Quick turning is queued, so press the next turn just before a corner.",
    .controls = { { "ARROWS or WASD", "turn through the garden" }, { "F2", "restart immediately" }, { "P / ESC", "pause" },
                  { "Menu arrows", "pick a mode at the title" }, { "", "" } },
    .option = "Garden", .choices = { "Gentle pace", "Garden classic", "Wild thicket" },
    .reset = sn_reset, .update = sn_update, .draw = (void (*)(void *, canvas_t *))draw_garden,
    .key = sn_key, .mouse = sn_mouse, .release = sn_release, .free = sn_free,
    .audio_tick = sn_audio_tick_cb, .audio_stop = sn_audio_stop_cb, .audio_event = sn_audio_event
};
void snake_open(void) {
    snake_t *s = kzalloc(sizeof *s); if (!s) return;
    if (!arcade_open(&snake_game, s)) kfree(s);
}
