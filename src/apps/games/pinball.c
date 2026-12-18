/* ORBIT PINBALL — a table above the rings. Physics and collisions are in
 * table coordinates; the art is a blackglass illustration plus sprites and
 * a side instrument panel. Hold Space to pull the spring, Z / and / to flip. */
#include "arcade.h"
#include "audio.h"

#define PW 700
#define PH 640
#define TABLE_W 420
#define BR 8.0f
#define MAX_PARTS 80

static float absf(float x) { return x < 0 ? -x : x; }
static float sqrtf_(float x) { if (x <= 0) return 0; float r = x > 1 ? x / 2 : 1; for (int i = 0; i < 10; i++) r = .5f * (r + x / r); return r; }
static float sinf_(float a) { while (a > 3.14159265f) a -= 6.2831853f; while (a < -3.14159265f) a += 6.2831853f; float a2 = a * a; return a * (1 - a2 / 6 * (1 - a2 / 20 * (1 - a2 / 42 * (1 - a2 / 72)))); }
static float cosf_(float a) { return sinf_(a + 1.5707963f); }

typedef struct { float x0, y0, x1, y1, e; int kick; } wall_t;
typedef struct { float x, y, r; int lit; } bumper_t;
typedef struct { float px, py, len, ang, rest, up, speed, w; bool left, held; } flipper_t;
typedef struct { float x, y, vx, vy, life, max, size; uint32_t color; int kind; } particle_t;
typedef struct { float x, y; int life; char text[24]; uint32_t color; } popup_t;
typedef struct { float x, y, life; int frame; } trail_t;

enum { PA_MUSIC, PA_SELECT, PA_START, PA_FLIP0, PA_FLIP1, PA_LAUNCH, PA_SLING,
       PA_BUMP0, PA_BUMP1, PA_BUMP2, PA_BUMP3, PA_LANE, PA_DRAIN, PA_EXTRA, PA_OVER, PA_COUNT };
typedef struct {
    sound_t *snd[PA_COUNT];
    int music_voice, rate;
    bool loaded, flip_left_last;
} pin_audio_t;
typedef struct {
    arcade_t a;
    pin_audio_t audio;
    wall_t walls[72]; int nwalls;
    float bx, by, vx, vy, trailx[12], traily[12];
    int ntrail, trail_head;
    bool in_play, in_lane, gate_shut, pulling, plunging;
    float plunge, acc;
    flipper_t flipper[2];
    bumper_t bumper[3];
    bool target[3]; int target_flash[3];
    bool lane[3]; int lane_flash[3];
    int sling_flash[2];
    int balls, max_balls, mult, next_extra, ball_save_ms, ball_no;
    int targets_down, bump_hits;
    particle_t parts[MAX_PARTS]; int nparts;
    popup_t popups[12];
    char message[64]; int message_ms; uint32_t message_color;
    int rng, stuck_ms;
    float stuck_x, stuck_y;
} pin_t;

static int rnd(pin_t *p) { p->rng ^= p->rng << 13; p->rng ^= p->rng >> 17; p->rng ^= p->rng << 5; return p->rng & 0x7FFFFFFF; }

/* ---------------- Orbit Pinball's own HD soundtrack and effects ---------------- */
static const char *const pa_files[PA_COUNT] = {
    "pinball-music.mp3", "pinball-select.wav", "pinball-start.wav",
    "pinball-flip.wav", "pinball-flip2.wav", "pinball-launch.wav", "pinball-sling.wav",
    "pinball-bump0.wav", "pinball-bump1.wav", "pinball-bump2.wav", "pinball-bump3.wav",
    "pinball-lane.wav", "pinball-drain.wav", "pinball-extra.wav", "pinball-over.wav"
};
static sound_t *pa_load_sound(const char *name) {
    char path[128], err[64];
    snprintf(path, sizeof path, "C:\\WRLD\\Arcade\\Audio\\%s", name);
    uint32_t len = 0;
    uint8_t *data = vfs_read_file(path, &len);
    if (!data) return NULL;
    sound_t *snd = sound_load(data, len, NULL, err, sizeof err);
    kfree(data);
    return snd;
}
static void pa_audio_stop(pin_t *p) {
    if (p->audio.snd[PA_MUSIC] && p->audio.music_voice >= 0)
        audio_voice_stop(p->audio.music_voice, p->audio.snd[PA_MUSIC]);
    p->audio.music_voice = -1;
}
static void pa_audio_clear(pin_t *p) {
    pa_audio_stop(p);
    for (int i = 0; i < PA_COUNT; i++) {
        if (p->audio.snd[i]) sound_free(p->audio.snd[i]);
        p->audio.snd[i] = NULL;
    }
    p->audio.loaded = false; p->audio.rate = 0;
}
static void pa_audio_ensure(pin_t *p) {
    if (!audio_present()) return;
    pin_audio_t *au = &p->audio;
    if (au->loaded && au->rate == audio_rate()) return;
    pa_audio_clear(p);
    for (int i = 0; i < PA_COUNT; i++) au->snd[i] = pa_load_sound(pa_files[i]);
    au->music_voice = -1; au->rate = audio_rate(); au->loaded = true;
}
static void pa_sfx(pin_t *p, int id, int level) {
    pa_audio_ensure(p);
    pin_audio_t *au = &p->audio;
    if (!au->loaded || id < 0 || id >= PA_COUNT || !au->snd[id]) return;
    int gain = p->a.effects * 25 * level / 100;
    if (gain > 0) audio_play_volume(au->snd[id], gain);
}
static void pa_audio_tick(pin_t *p, int ms) {
    (void)ms;
    if (!audio_present()) { pa_audio_stop(p); return; }
    pa_audio_ensure(p);
    pin_audio_t *au = &p->audio;
    sound_t *mus = au->snd[PA_MUSIC];
    if (!mus) return;
    int gain = p->a.music * 25;
    if (p->a.mode == ARC_PAUSE) gain = gain * 45 / 100;
    if (gain <= 0) { pa_audio_stop(p); return; }
    if (au->music_voice < 0 || !audio_voice_active(au->music_voice, mus))
        au->music_voice = audio_play_volume(mus, gain);
    else
        audio_voice_volume(au->music_voice, mus, gain);
}
static void pa_audio_event(void *data, int event) {
    pin_t *p = data;
    switch (event) {
    case ARC_SFX_SELECT: pa_sfx(p, PA_SELECT, 85); break;
    case ARC_SFX_START: pa_sfx(p, PA_START, 95); break;
    case ARC_SFX_FAIL: pa_sfx(p, PA_OVER, 85); break;
    case ARC_SFX_SUCCESS: pa_sfx(p, PA_EXTRA, 95); break;
    }
}
static void pa_audio_tick_cb(void *data, int ms) { pa_audio_tick(data, ms); }
static void pa_audio_stop_cb(void *data) { pa_audio_stop(data); }
static void add_wall(pin_t *p, float x0, float y0, float x1, float y1, float e, int kick) {
    if (p->nwalls < (int)ARRAY_LEN(p->walls)) p->walls[p->nwalls++] = (wall_t){ x0, y0, x1, y1, e, kick };
}
static void build_walls(pin_t *p) {
    p->nwalls = 0;
    add_wall(p, 20, 600, 20, 160, .50f, 0);
    for (int i = 0; i < 12; i++) {
        float a0 = 3.14159265f + i * 3.14159265f / 12, a1 = 3.14159265f + (i + 1) * 3.14159265f / 12;
        add_wall(p, 210 + 190 * cosf_(a0), 160 + 140 * sinf_(a0), 210 + 190 * cosf_(a1), 160 + 140 * sinf_(a1), .50f, 0);
    }
    add_wall(p, 400, 160, 400, 630, .50f, 0);
    add_wall(p, 370, 630, 370, 210, .50f, 0);
    add_wall(p, 20, 520, 130, 590, .50f, 0);
    add_wall(p, 370, 520, 260, 590, .50f, 0);
    add_wall(p, 70, 430, 120, 520, 1.22f, 1); add_wall(p, 70, 430, 70, 500, .50f, 0); add_wall(p, 70, 500, 120, 520, .50f, 0);
    add_wall(p, 320, 430, 270, 520, 1.22f, 1); add_wall(p, 320, 430, 320, 500, .50f, 0); add_wall(p, 320, 500, 270, 520, .50f, 0);
    add_wall(p, 135, 70, 135, 110, .42f, 0); add_wall(p, 195, 62, 195, 108, .42f, 0);
    add_wall(p, 255, 62, 255, 108, .42f, 0); add_wall(p, 315, 70, 315, 110, .42f, 0);
}

static void pop(pin_t *p, float x, float y, const char *text, uint32_t col) {
    for (int i = 0; i < 12; i++) if (!p->popups[i].life) {
        p->popups[i] = (popup_t){ x, y, 52, "", col };
        strlcpy(p->popups[i].text, text, sizeof p->popups[i].text);
        return;
    }
}
static void emit(pin_t *p, float x, float y, int n, uint32_t col, float spd, int kind) {
    for (int k = 0; k < n; k++) {
        for (int i = 0; i < MAX_PARTS; i++) if (p->parts[i].life <= 0) {
            float ang = (rnd(p) % 628) / 100.0f;
            float s = spd * (0.35f + (rnd(p) % 100) / 100.0f);
            int life = 14 + rnd(p) % 18;
            p->parts[i] = (particle_t){ x, y, cosf_(ang) * s, sinf_(ang) * s, (float)life, (float)life, 1.5f + (rnd(p) % 25) / 10.0f, col, kind };
            break;
        }
    }
}
static void note(pin_t *p, const char *message, uint32_t color, int ms) {
    strlcpy(p->message, message, sizeof p->message); p->message_color = color; p->message_ms = ms;
}
static void set_message(pin_t *p, const char *m, int ms) { note(p, m, HEX(0x9eeeff), ms); }

static void reset_ball(pin_t *p) {
    p->bx = 385; p->by = 600; p->vx = p->vy = 0; p->in_play = true; p->in_lane = true;
    p->gate_shut = false; p->pulling = false; p->plunge = 0; p->ntrail = 0; p->trail_head = 0;
    p->stuck_ms = 0; p->stuck_x = p->bx; p->stuck_y = p->by;
    p->ball_save_ms = p->a.option == 0 ? 12000 : p->a.option == 1 ? 6500 : 0;
}
static void pin_reset(void *data) {
    pin_t *p = data; arcade_t *a = &p->a;
    memset(p->bumper, 0, sizeof p->bumper); memset(p->target_flash, 0, sizeof p->target_flash);
    memset(p->lane_flash, 0, sizeof p->lane_flash); memset(p->sling_flash, 0, sizeof p->sling_flash);
    for (int i = 0; i < MAX_PARTS; i++) p->parts[i].life = 0;
    for (int i = 0; i < 12; i++) p->popups[i].life = 0;
    p->targets_down = p->bump_hits = 0; p->ball_no = 1;
    p->max_balls = a->option == 0 ? 5 : a->option == 1 ? 3 : 2;
    p->balls = p->max_balls; p->mult = 1; p->next_extra = 50000; p->acc = 0; p->rng = (int)(timer_ticks() ^ 0x51ed27);
    for (int i = 0; i < 3; i++) { p->target[i] = true; p->lane[i] = false; }
    p->flipper[0] = (flipper_t){ 130, 590, 61, 0, .52f, -.45f, 22, false, false };
    p->flipper[1] = (flipper_t){ 260, 590, 61, 0, 3.14159265f - .52f, 3.14159265f + .45f, 22, false, false };
    p->flipper[0].ang = p->flipper[0].rest; p->flipper[1].ang = p->flipper[1].rest;
    p->bumper[0] = (bumper_t){ 150, 230, 24, 0 }; p->bumper[1] = (bumper_t){ 260, 220, 24, 0 };
    p->bumper[2] = (bumper_t){ 205, 300, 24, 0 };
    reset_ball(p);
    set_message(p, p->a.option == 2 ? "TOURNAMENT: 2 balls, no save" : "Hold SPACE to pull the plunger", 260);
    snprintf(p->a.stats, sizeof p->a.stats, "%d balls  /  bonus x1  /  0 relays", p->max_balls);
}

static void add_score(pin_t *p, int raw, float x, float y, const char *label, uint32_t col) {
    int points = raw * p->mult;
    p->a.score += points;
    char b[24];
    if (label) snprintf(b, sizeof b, "%s +%d", label, points); else snprintf(b, sizeof b, "+%d", points);
    pop(p, x, y, b, col);
    if (p->a.score >= p->next_extra) {
        p->balls++; p->next_extra += 50000;
        note(p, "EXTRA BALL", HEX(0xfff49a), 150); pa_sfx(p, PA_EXTRA, 95);
    }
}
static bool hit_score = false;
static bool hit_seg(pin_t *p, float x0, float y0, float x1, float y1, float e, float sx, float sy, float rad) {
    float dx = x1 - x0, dy = y1 - y0, l2 = dx * dx + dy * dy;
    float t = l2 > 0 ? ((p->bx - x0) * dx + (p->by - y0) * dy) / l2 : 0;
    t = CLAMP(t, 0, 1);
    float cx = x0 + t * dx, cy = y0 + t * dy, nx = p->bx - cx, ny = p->by - cy;
    float d = sqrtf_(nx * nx + ny * ny);
    if (d >= BR + rad || d < .0001f) return false;
    nx /= d; ny /= d;
    p->bx = cx + nx * (BR + rad); p->by = cy + ny * (BR + rad);
    float rvx = p->vx - sx, rvy = p->vy - sy, vn = rvx * nx + rvy * ny;
    if (vn < 0) { rvx -= (1 + e) * vn * nx; rvy -= (1 + e) * vn * ny; p->vx = rvx + sx; p->vy = rvy + sy; }
    return true;
}
static void physics(pin_t *p, float dt) {
    for (int k = 0; k < 2; k++) {
        flipper_t *f = &p->flipper[k];
        float target = f->held ? f->up : f->rest, old = f->ang;
        if (f->ang < target) { f->ang += f->speed * dt; if (f->ang > target) f->ang = target; }
        else if (f->ang > target) { f->ang -= f->speed * dt; if (f->ang < target) f->ang = target; }
        f->w = (f->ang - old) / dt;
    }
    if (!p->in_play) return;
    if (p->in_lane && p->pulling) {
        p->plunge += dt * 0.9f; if (p->plunge > 1) p->plunge = 1;
        p->by = 600 + p->plunge * 22; p->vx = p->vy = 0; return;
    }
    if (p->in_lane && p->by > 600 && p->vy >= 0) { p->by = 600; p->vy = p->vx = 0; return; }
    p->vy += 1020 * dt;
    float speed = sqrtf_(p->vx * p->vx + p->vy * p->vy);
    if (speed > 1650) { p->vx *= 1650 / speed; p->vy *= 1650 / speed; }
    p->bx += p->vx * dt; p->by += p->vy * dt;
    if (p->in_lane && p->by < 200) {
        p->in_lane = false; p->gate_shut = true;
        if (p->plunging) { add_score(p, 1000, 205, 145, "SKILL SHOT", HEX(0xffef68)); note(p, "SKILL SHOT  +1,000", HEX(0xffef68), 120); pa_sfx(p, PA_LANE, 95); }
        p->plunging = false;
    }
    if (!p->in_lane && p->bx > 372) hit_seg(p, 370, 630, 370, 210, .42f, 0, 0, 0);
    hit_score = false;
    for (int i = 0; i < p->nwalls; i++) {
        wall_t *w = &p->walls[i];
        if (hit_seg(p, w->x0, w->y0, w->x1, w->y1, w->e, 0, 0, 0) && w->kick == 1) {
            int side = w->x0 < 200 ? 0 : 1;
            float nx = w->y1 - w->y0, ny = -(w->x1 - w->x0), l = sqrtf_(nx * nx + ny * ny);
            nx /= l; ny /= l; if (side) { nx = -nx; ny = -ny; }
            if (p->sling_flash[side] <= 0) {
                p->vx += nx * 335; p->vy += ny * 335;
                p->sling_flash[side] = 12; add_score(p, 10, w->x0, w->y0 - 9, "SLING", HEX(0xffa158));
                emit(p, (w->x0 + w->x1) / 2, (w->y0 + w->y1) / 2, 5, HEX(0xff88bb), 130, 0);
                pa_sfx(p, PA_SLING, 85);
            }
        }
    }
    /* One-way gate: let the launched ball leave the lane upward, and only block it
     * (or anything coming down from the playfield) on the way back. */
    if (p->gate_shut && p->vy >= 0) hit_seg(p, 370, 210, 400, 180, .40f, 0, 0, 0);
    for (int i = 0; i < 3; i++) {
        bumper_t *b = &p->bumper[i];
        float dx = p->bx - b->x, dy = p->by - b->y, d = sqrtf_(dx * dx + dy * dy);
        if (d < b->r + BR && d > .001f) {
            dx /= d; dy /= d; p->bx = b->x + dx * (b->r + BR); p->by = b->y + dy * (b->r + BR);
            float vn = p->vx * dx + p->vy * dy;
            if (vn < 0) { p->vx -= 2 * vn * dx; p->vy -= 2 * vn * dy; }
            p->vx += dx * 355; p->vy += dy * 355;
            b->lit = 11; p->bump_hits++;
            add_score(p, 100, b->x, b->y - 30, i == 0 ? "LUNA" : i == 1 ? "EMBER" : "TIDE", HEX(0x9ef6ff));
            emit(p, b->x + dx * b->r, b->y + dy * b->r, 10, i == 1 ? HEX(0xffa039) : i == 0 ? HEX(0x51e5ff) : HEX(0xff55cb), 190, 1);
            pa_sfx(p, PA_BUMP0 + i, 85);
        }
    }
    for (int i = 0; i < 3; i++) if (p->target[i]) {
        float ty = 330 + i * 26;
        if (hit_seg(p, 40, ty, 40, ty + 20, .58f, 0, 0, 3)) {
            p->target[i] = false; p->target_flash[i] = 18; p->targets_down++;
            add_score(p, 500, 66, ty + 10, "RELAY", HEX(0xff8fdf));
            emit(p, 40, ty + 10, 12, HEX(0xff659d), 210, 0);
            pa_sfx(p, PA_BUMP0 + i, 85);
            if (!p->target[0] && !p->target[1] && !p->target[2]) {
                add_score(p, 5000, 130, 380, "BANK CLEAR", HEX(0xfff282));
                note(p, "RELAY BANK CLEARED  +5,000", HEX(0xfff282), 150);
                for (int k = 0; k < 3; k++) { p->target[k] = true; p->target_flash[k] = 24; }
                pa_sfx(p, PA_EXTRA, 92);
            }
        }
    }
    for (int i = 0; i < 3; i++) {
        float lx = 135 + i * 60;
        if (p->by > 70 && p->by < 100 && p->bx > lx && p->bx < lx + 60 && p->vy > 0 && !p->lane[i]) {
            p->lane[i] = true; p->lane_flash[i] = 22;
            add_score(p, 250, lx + 30, 119, "LANE", HEX(0xb5ff77));
            emit(p, lx + 30, 93, 6, HEX(0x9aff88), 100, 1);
            pa_sfx(p, PA_LANE, 88);
            if (p->lane[0] && p->lane[1] && p->lane[2]) {
                if (p->mult < 5) p->mult++;
                char m[36]; snprintf(m, sizeof m, "ALL LANES - BONUS x%d", p->mult);
                note(p, m, HEX(0xb5ff77), 150);
                for (int k = 0; k < 3; k++) p->lane[k] = false;
                pa_sfx(p, PA_EXTRA, 92);
            }
        }
    }
    for (int k = 0; k < 2; k++) {
        flipper_t *f = &p->flipper[k];
        float tx = f->px + f->len * cosf_(f->ang), ty = f->py + f->len * sinf_(f->ang);
        float dx = tx - f->px, dy = ty - f->py, l2 = dx * dx + dy * dy;
        float t = CLAMP(((p->bx - f->px) * dx + (p->by - f->py) * dy) / l2, 0, 1);
        float cx = f->px + t * dx, cy = f->py + t * dy;
        float svx = -f->w * (cy - f->py), svy = f->w * (cx - f->px);
        hit_seg(p, f->px, f->py, tx, ty, .33f, svx, svy, 6 - t * 2);
    }
    if (p->by > PH + 12) {
        emit(p, p->bx, PH - 2, 20, HEX(0xff739b), 170, 0); pa_sfx(p, PA_DRAIN, 95);
        if (p->ball_save_ms > 0) {
            p->ball_save_ms = 0; note(p, "BALL SAVED - here it comes again", HEX(0xffa1c6), 150);
            reset_ball(p); pa_sfx(p, PA_EXTRA, 88); return;
        }
        p->in_play = false;
        if (--p->balls <= 0) {
            snprintf(p->a.stats, sizeof p->a.stats, "%d balls  /  bonus x%d  /  %d bumper hits  /  %d relays",
                     p->max_balls, p->mult, p->bump_hits, p->targets_down);
            arcade_finish(&p->a, false);
        } else {
            p->ball_no++;
            char m[60]; snprintf(m, sizeof m, "BALL LOST - ball %d of %d", p->ball_no, p->max_balls);
            note(p, m, HEX(0xffa1c6), 180); reset_ball(p);
        }
    }
}
static void pin_update(void *data, int ms) {
    pin_t *p = data;
    p->acc += MIN(ms, 100);
    while (p->acc >= 2 && p->a.mode == ARC_PLAY) { physics(p, .002f); p->acc -= 2; }
    /* Anti-stuck safety: a ball wedged on a flipper edge or launcher lip must
     * fall away instead of freezing the table. Track how long it stays inside
     * a small area (this catches jittering as well as a dead stop), nudge it
     * downward once, then drop a still-trapped ball through to the drain.
     * A deliberately held flipper (cradle) is left alone. */
    if (p->in_play && !p->in_lane && !p->pulling) {
        int step = MIN(ms, 100);
        float dx = p->bx - p->stuck_x, dy = p->by - p->stuck_y;
        bool cradled = false;
        for (int k = 0; k < 2 && !cradled; k++) if (p->flipper[k].held) {
            flipper_t *f = &p->flipper[k];
            float tx = f->px + f->len * cosf_(f->ang), ty = f->py + f->len * sinf_(f->ang);
            float fx = tx - f->px, fy = ty - f->py, l2 = fx * fx + fy * fy;
            float t = l2 > 0 ? CLAMP(((p->bx - f->px) * fx + (p->by - f->py) * fy) / l2, 0, 1) : 0;
            float cx = f->px + t * fx - p->bx, cy = f->py + t * fy - p->by;
            if (cx * cx + cy * cy < 24.0f * 24.0f) cradled = true;
        }
        if (cradled || dx * dx + dy * dy > 18.0f * 18.0f) {
            p->stuck_x = p->bx; p->stuck_y = p->by; p->stuck_ms = 0;
        } else {
            p->stuck_ms += step;
            if (p->stuck_ms > 850 && p->stuck_ms - step <= 850) {
                p->vx += (float)((rnd(p) % 81) - 40) * 1.8f;
                p->vy += 320.0f;
            }
            if (p->stuck_ms > 2400) {
                p->by = PH + 20; p->vx = p->vy = 0; p->stuck_ms = 0;
            }
        }
    } else { p->stuck_ms = 0; p->stuck_x = p->bx; p->stuck_y = p->by; }
    for (int i = 0; i < 3; i++) {
        if (p->bumper[i].lit && --p->bumper[i].lit < 0) p->bumper[i].lit = 0;
        if (p->target_flash[i] && --p->target_flash[i] < 0) p->target_flash[i] = 0;
        if (p->lane_flash[i] && --p->lane_flash[i] < 0) p->lane_flash[i] = 0;
    }
    for (int i = 0; i < 2; i++) if (p->sling_flash[i] && --p->sling_flash[i] < 0) p->sling_flash[i] = 0;
    if (p->message_ms > 0) p->message_ms--;
    if (p->ball_save_ms > 0 && !p->in_lane && p->in_play) p->ball_save_ms = MAX(0, p->ball_save_ms - ms);
    for (int i = 0; i < MAX_PARTS; i++) {
        particle_t *q = &p->parts[i]; if (q->life <= 0) continue;
        q->x += q->vx * .016f; q->y += q->vy * .016f; q->vy += (q->kind ? 12 : 260) * .016f;
        q->vx *= .992f; q->life -= 1.0f;
    }
    for (int i = 0; i < 12; i++) if (p->popups[i].life > 0) { p->popups[i].y -= .55f; p->popups[i].life--; }
    if (p->in_play && !p->in_lane && (p->ntrail > 0 || (p->vx * p->vx + p->vy * p->vy) > 6000)) {
        static int trail_tick;
        if (++trail_tick % 2 == 0) {
            p->trailx[p->trail_head] = p->bx; p->traily[p->trail_head] = p->by; p->trail_head = (p->trail_head + 1) % 12;
            if (p->ntrail < 12) p->ntrail++;
        }
    }
    snprintf(p->a.stats, sizeof p->a.stats, "%d balls  /  bonus x%d  /  %d relays  /  %d hits", MAX(p->balls, 0), p->mult, p->targets_down, p->bump_hits);
}

static void draw_pinball(pin_t *p, canvas_t *c) {
    arcade_t *a = &p->a;
    if (a->board) blit(c, 0, 0, a->board, 0, 0, PW, PH);
    else { gradient_v(c, 0, 0, PW, PH, HEX(0x090b2b), HEX(0x03051b)); draw_text(c, FONT_LARGE_BOLD, 40, 250, "ORBIT PINBALL", HEX(0x6ef3ff)); }
    /* Orbit rings around the playfield glow softly while a ball is in play. */
    if (p->in_play && p->ball_save_ms > 0) {
        draw_circle(c, 205, 350, 95, mix(HEX(0x343c79), HEX(0x62f7ff), p->ball_save_ms % 1000 / 8));
    }
    /* Lane inserts and relay bank are refreshed live over the printed table. */
    for (int i = 0; i < 3; i++) {
        int lx = 165 + i * 60;
        bool on = p->lane[i] || p->lane_flash[i] > 0;
        uint32_t col = p->lane_flash[i] ? WHITE : on ? HEX(0xa6ff70) : HEX(0x4b6473);
        fill_round_rect(c, lx - 19, 63, 38, 54, 12, HEX(0x111535));
        draw_round_rect(c, lx - 19, 63, 38, 54, 12, on ? col : HEX(0x68749c));
        for (int j = 0; j < 2; j++) {
            int yy = 78 + j * 13;
            draw_thick_line(c, lx - 7, yy + 3, lx, yy - 3, 2, col); draw_thick_line(c, lx, yy - 3, lx + 7, yy + 3, 2, col);
        }
        if (on) fill_circle(c, lx, 95, 4, WHITE);
        int ty = 330 + i * 26;
        if (p->target[i]) {
            uint32_t tc = p->target_flash[i] ? WHITE : HEX(0xff5aa1);
            fill_round_rect(c, 34, ty, 30, 21, 6, tc);
            draw_round_rect(c, 35, ty, 28, 19, 5, HEX(0xffd1f0));
            draw_text(c, FONT_SMALL, 44, ty + 4, i == 0 ? "A" : i == 1 ? "B" : "C", HEX(0x331039));
        } else {
            fill_round_rect(c, 34, ty + 16, 30, 5, 2, HEX(0x713a68)); fill_circle(c, 49, ty + 18, 2, p->target_flash[i] ? WHITE : HEX(0xff78bf));
        }
    }
    /* Slingshot rubber bands kick bright when hit. */
    for (int side = 0; side < 2; side++) {
        float x0 = side ? 320 : 70, x1 = side ? 270 : 120;
        bool lit = p->sling_flash[side] > 0;
        draw_thick_line(c, x0, 430, x1, 520, lit ? 5 : 3, lit ? HEX(0xffffe9) : HEX(0xff719e));
        draw_thick_line(c, x0, 430, x1, 520, 1, HEX(0xffc449));
        for (int j = 0; j < 3; j++) { int px = x0 + (x1 - x0) * (j + 1) / 4, py = 430 + 90 * (j + 1) / 4; draw_circle(c, px, py, 2, HEX(0x75eeff)); }
    }
    /* Painted moon bumpers, with an extra halo at the instant of a hit. */
    for (int i = 0; i < 3; i++) {
        bumper_t *b = &p->bumper[i];
        if (b->lit) {
            int rr = b->r + 4 + b->lit;
            draw_circle(c, (int)b->x, (int)b->y, rr, i == 0 ? HEX(0x3defff) : i == 1 ? HEX(0xffaf4b) : HEX(0xff5ad1));
            draw_circle(c, (int)b->x, (int)b->y, rr - 2, HEX(0x1a2054));
        }
        arcade_sprite(a, c, i + (b->lit > 0 ? 3 : 0), (int)b->x, (int)b->y, 76, 255);
    }
    /* Drop-target numbers and bumper captions from the printed table are kept visible. */
    draw_text(c, arc_font(11), 128, 254, "LUNA", HEX(0x83f4ff)); draw_text(c, arc_font(11), 239, 249, "EMBER", HEX(0xffcb8e));
    draw_text(c, arc_font(11), 187, 333, "TIDE", HEX(0xffa6eb));
    /* Flippers, tapered rubber caps and pivots. */
    for (int k = 0; k < 2; k++) {
        flipper_t *f = &p->flipper[k];
        float tx = f->px + f->len * cosf_(f->ang), ty = f->py + f->len * sinf_(f->ang);
        for (int i = 0; i <= 15; i++) {
            float t = i / 15.0f, x = f->px + (tx - f->px) * t, y = f->py + (ty - f->py) * t, rad = 7.5f - t * 3.3f;
            fill_circle(c, (int)x, (int)y + 1, (int)rad + 1, HEX(0x240e27));
            fill_circle(c, (int)x, (int)y, (int)rad, HEX(0xff542d));
            fill_circle(c, (int)x - 1, (int)y - 2, (int)(rad * .54f), HEX(0xffb76a));
        }
        fill_circle(c, (int)f->px, (int)f->py, 9, HEX(0xf6fbff)); fill_circle(c, (int)f->px, (int)f->py, 4, HEX(0x8fa7e8));
    }
    /* Spring plunger and pull meter. */
    int py = 618 + (int)(p->plunge * 22);
    for (int j = 0; j < 6; j++) { int yy = py + 8 + j * 5; draw_line(c, 376 + (j & 1) * 2, yy, 392 - (j & 1) * 2, yy + 3, HEX(0x97acd1)); }
    fill_rect(c, 376, py + 32, 16, 4, p->pulling ? HEX(0xffffd4) : HEX(0xd8e1ff));
    fill_rect(c, 380, py + 34, 8, PH - py - 34, HEX(0x66759d));
    if (p->in_lane) {
        fill_rect(c, 406, 582, 7, 36, HEX(0x151834)); fill_rect(c, 406, 618 - (int)(p->plunge * 36), 7, (int)(p->plunge * 36) + 1,
                  p->plunge > .76f ? HEX(0xfff28a) : HEX(0x45e6ff));
        draw_text(c, FONT_SMALL, 404, 563, "PULL", HEX(0xd8bdff));
    }
    /* Soft silvery trail behind the chrome ball. */
    if (p->in_play) {
        for (int j = 0; j < p->ntrail; j++) {
            int idx = (p->trail_head - 1 - j + 24) % 12;
            fill_circle(c, (int)p->trailx[idx], (int)p->traily[idx], MAX(1, 7 - j / 2), mix(HEX(0xcbd8ff), HEX(0x13173d), MIN(220, j * 19)));
        }
        arcade_sprite(a, c, 6, (int)p->bx, (int)p->by, 31, 255);
    }
    /* Nebula sparks and shards. */
    for (int i = 0; i < MAX_PARTS; i++) {
        particle_t *q = &p->parts[i]; if (q->life <= 0) continue;
        int al = (int)(q->life * 255 / q->max);
        blend_rect(c, (int)q->x, (int)q->y, MAX(1, (int)q->size), MAX(1, (int)q->size), q->color, CLAMP(al, 0, 255));
    }
    for (int i = 0; i < 12; i++) if (p->popups[i].life > 0) {
        popup_t *q = &p->popups[i]; int tw = text_width(FONT_UI_BOLD, q->text);
        int xx = CLAMP((int)q->x - tw / 2, 25, TABLE_W - tw - 10);
        blend_rect(c, xx - 4, (int)q->y - 1, tw + 8, 17, HEX(0x06071f), 190);
        draw_text(c, FONT_UI_BOLD, xx, (int)q->y, q->text, q->color);
    }
    /* The instrument side-panel. */
    int x = 431, y = 150;
    gradient_v(c, 421, 142, 279, PH - 142, HEX(0x080a24), HEX(0x050618));
    hline(c, 421, 140, 279, HEX(0x3c4b85)); hline(c, 421, 141, 279, HEX(0x6ad4ff));
    draw_text(c, arc_mono(10), x, y, "ORBIT CONTROL // LAT 47.2", HEX(0x8c9fd1));
    draw_text(c, arc_mono(11), x, y + 19, "SCORE", HEX(0x6ccfff));
    char b[40]; snprintf(b, sizeof b, "%07d", p->a.score);
    draw_text(c, arc_font(26), x, y + 30, b, WHITE);
    hline(c, x, y + 62, 243, HEX(0x2b3869));
    snprintf(b, sizeof b, "BALL %d", MAX(p->balls, 0)); draw_text(c, arc_mono(11), x, y + 70, b, WHITE);
    snprintf(b, sizeof b, "BONUS x%d", p->mult); draw_text(c, arc_mono(11), x + 122, y + 70, b, HEX(0x83ff8c));
    draw_text(c, arc_mono(10), x, y + 90, "CHROME BALL", HEX(0x8c9fd1));
    draw_text(c, arc_font(12), x + 122, y + 88, p->in_lane ? "ON SPRING" : p->in_play ? "IN ORBIT" : "LOST", p->in_lane ? HEX(0x7df0ff) : p->in_play ? HEX(0xffd66b) : HEX(0xff829b));
    if (p->ball_save_ms > 0 && p->in_play && !p->in_lane) {
        draw_text(c, arc_mono(10), x, y + 110, "BALL SAVE", HEX(0xffa6d1));
        fill_round_rect(c, x + 87, y + 113, 150, 5, 2, HEX(0x322144));
        fill_round_rect(c, x + 87, y + 113, p->ball_save_ms * 150 / (p->a.option == 0 ? 12000 : 6500), 5, 2, HEX(0xff86ba));
    }
    hline(c, x, y + 127, 243, HEX(0x2b3869));
    draw_text(c, arc_mono(10), x, y + 135, "RELAY BANK", HEX(0x8c9fd1));
    for (int i = 0; i < 3; i++) fill_round_rect(c, x + i * 68, y + 152, 56, 8, 4, p->target[i] ? HEX(0xff5ca8) : HEX(0x2b305d));
    draw_text(c, arc_mono(10), x, y + 171, "TOP LANES / BONUS MULTIPLIER", HEX(0x8c9fd1));
    for (int i = 0; i < 3; i++) fill_round_rect(c, x + i * 66, y + 188, 51, 6, 3, p->lane[i] ? HEX(0xaaff78) : HEX(0x233c3a));
    /* Mini orbit radar. */
    int rx = x + 118, ry = y + 279;
    for (int r = 14; r <= 42; r += 14) draw_circle(c, rx, ry, r, HEX(0x1f3468));
    draw_thick_line(c, rx - 42, ry, rx + 42, ry, 1, HEX(0x1f3468)); draw_thick_line(c, rx, ry - 42, rx, ry + 42, 1, HEX(0x1f3468));
    int ang = (int)(timer_ticks() / 5) % 360;
    for (int j = 0; j < 8; j++) { int aa = ang + j * 2; draw_line(c, rx, ry, rx + 41 * cosf_(aa * 1.745329e-2f), ry + 41 * sinf_(aa * 1.745329e-2f), HEX(0x2d6880)); }
    fill_circle(c, rx, ry, 4, HEX(0x6ce8ff)); draw_circle(c, rx, ry, 50, HEX(0x394f90));
    for (int i = 0; i < 3; i++) {
        float ba = timer_ticks() * .00025f + i * 2.094f;
        fill_circle(c, rx + (int)(14 * cosf_(ba)), ry + (int)(14 * sinf_(ba)), 2, p->bumper[i].lit ? WHITE : HEX(0x8ee9ff));
    }
    draw_text(c, arc_mono(10), x, ry + 57, "LUNA / EMBER / TIDE", HEX(0x7284b6));
    draw_text(c, arc_font(16), x, y + 347, "KEEP THE ORBIT", HEX(0xbcefff));
    draw_text(c, font_sized(FAM_SANS, 11, false, false), x, y + 367, p->a.option == 0 ? "RELAXED  5 balls / save" : p->a.option == 1 ? "CLASSIC  3 balls / save" : "TOURNAMENT  2 balls / no save", HEX(0x8b9dd2));
    draw_text(c, arc_mono(9), x, y + 386, "Z / SHIFT / <-     FLIP LEFT", HEX(0x7687b8));
    draw_text(c, arc_mono(9), x, y + 399, "/ / SHIFT / ->     FLIP RIGHT", HEX(0x7687b8));
    draw_text(c, arc_mono(9), x, y + 412, "SPACE hold / release  LAUNCH", HEX(0x7687b8));
    draw_text(c, arc_mono(9), x, y + 425, "P / ESC PAUSE    F2 NEW GAME", HEX(0x7687b8));
    if (p->message_ms > 0 && p->message[0]) {
        int tw = text_width(FONT_UI_BOLD, p->message), bx = 211 - tw / 2;
        fill_round_rect_blend(c, bx - 11, 124, tw + 22, 24, 7, HEX(0x05061c), 220);
        draw_round_rect(c, bx - 11, 124, tw + 22, 24, 7, HEX(0x526496));
        draw_text(c, FONT_UI_BOLD, bx, 129, p->message, p->message_color);
    }
    char footer[40]; snprintf(footer, sizeof footer, "BEST  %06d", p->a.best);
    draw_text(c, arc_mono(10), x, y + 451, footer, HEX(0x697db1));
    draw_text(c, arc_font(10), 700 - 18 - text_width(arc_font(10), "ORBIT ATELIER"), y + 451, "ORBIT ATELIER", HEX(0x56699b));
}

static void pin_key(void *data, int key, bool down) {
    pin_t *p = data;
    if (key == 'z' || key == KEY_LSHIFT || key == KEY_LEFT) {
        if (p->flipper[0].held != down) { p->flipper[0].held = down; if (down) pa_sfx(p, PA_FLIP0, 82); }
    } else if (key == '/' || key == KEY_RSHIFT || key == KEY_RIGHT) {
        if (p->flipper[1].held != down) { p->flipper[1].held = down; if (down) pa_sfx(p, PA_FLIP1, 82); }
    } else if (key == ' ' || key == KEY_DOWN) {
        if (down) { if (p->in_lane && p->in_play) p->pulling = true; }
        else if (p->pulling) {
            p->pulling = false; p->plunging = true;
            p->vy = -(740 + p->plunge * 1330); p->by = 600; p->vx = 0;
            pa_sfx(p, PA_LAUNCH, 95); emit(p, 385, 623, 12, HEX(0xffdb72), 120, 1);
            p->plunge = 0;
        }
    }
}
static void pin_release(void *data) {
    pin_t *p = data; p->flipper[0].held = p->flipper[1].held = false; p->pulling = false;
}
static void pin_free(void *data) { pin_t *p = data; pa_audio_clear(p); kfree(data); }
static void pin_mouse(void *data, int type, int x, int y, int btn) {
    pin_t *p = data; (void)x; (void)y;
    if (type == ME_DOWN) {
        if (btn & MB_LEFT) { p->flipper[0].held = true; pa_sfx(p, PA_FLIP0, 82); }
        if (btn & MB_RIGHT) { p->flipper[1].held = true; pa_sfx(p, PA_FLIP1, 82); }
    } else if (type == ME_UP) {
        if (btn & MB_LEFT) p->flipper[0].held = false;
        if (btn & MB_RIGHT) p->flipper[1].held = false;
    }
}
static const arcade_game_t pinball_game = {
    .id = ARC_ORBIT, .width = PW, .height = PH, .icon = ICON_PINBALL, .tick_ms = 16,
    .name = "Orbit Pinball", .asset = "orbit", .best_key = "pinball_best",
    .start = "Launch the table",
    .hint = "Keep the chrome ball above the drift. Strike the three moons, clear the drop-target relays and send it through all three top lanes to raise the bonus multiplier. The spring needs a full pull to reach the upper orbit.",
    .controls = { { "Z / Left Shift / <-", "left flipper" }, { "/ / Right Shift / ->", "right flipper" },
                  { "SPACE or Down", "hold, release to launch" }, { "Mouse L / R", "flippers" },
                  { "P / ESC", "pause" }, { "F2", "new game" }, { "", "" } },
    .option = "Table rules", .choices = { "Relaxed 5 balls", "Classic 3 balls", "Tournament 2 balls" },
    .reset = pin_reset, .update = pin_update, .draw = (void (*)(void *, canvas_t *))draw_pinball,
    .key = pin_key, .mouse = pin_mouse, .release = pin_release, .free = pin_free,
    .audio_tick = pa_audio_tick_cb, .audio_stop = pa_audio_stop_cb, .audio_event = pa_audio_event
};
void pinball_open(void) {
    pin_t *p = kzalloc(sizeof *p); if (!p) return;
    build_walls(p);
    if (!arcade_open(&pinball_game, p)) { kfree(p); }
}
