/* Original arcade scores and effects. The sound streams into the OS mixer
 * at its current rate: three little FM/triangle/saw bands, a noise channel
 * and a short echo bus. Nothing survives the game window. */
#include "arcade.h"
#include "audio.h"

enum { W_TRI, W_SAW, W_BELL, W_NOISE, W_THUMP, W_SINE };
typedef struct { uint32_t phase, step; int bend, frames, age, gain, wave, pan; } voice_t;
#define SND_VOICES 24
struct arcade_sound {
    int stream, rate, step, remaining;
    uint32_t rnd;
    voice_t voice[SND_VOICES];
    int16_t echo[3000];
    int tap, resize_countdown;
};

static uint32_t inc(int rate, int hz) { return ((uint64_t)hz << 32) / (uint32_t)rate; }
static void voice(arcade_sound_t *s, int n, int wave, int from, int to, int ms, int gain, int pan) {
    int frames = MAX(1, s->rate * ms / 1000);
    uint32_t first = inc(s->rate, from);
    s->voice[n] = (voice_t){0, first, (int)(inc(s->rate, to) - first) / frames, frames, 0, gain, wave, pan};
}
static int chromatic(int n) {
    static const int notes[] = { 261, 277, 294, 311, 330, 349, 370, 392, 415, 440, 466, 494 }; /* C4..B4 */
    int shift = n / 12 - 5, semi = n % 12; /* MIDI-style numbering: 60 is C4 */
    if (semi < 0) semi += 12;
    if (shift >= 0) return notes[semi] << MIN(shift, 4);
    return MAX(1, notes[semi] >> MIN(-shift, 5));
}
/* Sentinel's original score: a slower, cinematic industrial cue with a sub
 * drone, four-voice minor pads, pulsing bass, bell arpeggio, sparse lead,
 * heavy mechanical drums and risers into each four-bar phrase. */
static void sequence_sentinel(arcade_sound_t *s) {
    static const int roots[8] = { 33, 33, 29, 31, 33, 36, 31, 29 };
    static const int chord_min[8][4] = {
        { 0, 3, 7, 10 }, { 0, 3, 7, 10 }, { 0, 3, 7, 10 }, { 0, 4, 7, 11 },
        { 0, 3, 7, 10 }, { 0, 4, 7, 12 }, { 0, 3, 7, 11 }, { 0, 3, 7, 10 }
    };
    static const int bass_pat[16] = { 0, 0, 12, 0, 0, 7, 0, 0, 0, 0, 12, 0, 7, 0, 10, 0 };
    static const int lead_notes[16] = { 12, -1, 15, 12, -1, 10, 12, -1, 15, -1, 17, 15, 12, -1, 10, -1 };
    int i = s->step, k = i % 16, bar = (i / 16) % 8;
    int spb = s->rate * 15 / 108;
    s->remaining = spb;
    s->step = (i + 1) % 128;
    int root = roots[bar];
    if (k == 0) {
        voice(s, 16, W_SINE, chromatic(root - 12), chromatic(root - 12), spb * 16, 1900, 0);
        for (int j = 0; j < 4; j++) {
            int f = chromatic(root + 24 + chord_min[bar][j]);
            voice(s, 17 + j, j == 3 ? W_SAW : W_TRI, f, f, spb * 16, j == 3 ? 520 : 880, (j - 1) * 3);
        }
        if (bar == 0 || bar == 4) {
            int f = chromatic(root + 36 + chord_min[bar][2]);
            voice(s, 6, W_BELL, f, f, spb * 16, 300, 2);
        }
        if (bar == 0 || bar == 4) voice(s, 23, W_BELL, 98, 54, 520, 1600, 0);
    }
    if (bass_pat[k] >= 0) {
        int f = chromatic(root + bass_pat[k]);
        voice(s, 0, (k == 0 || k == 8) ? W_SAW : W_TRI, f, f, spb * ((k == 0 || k == 8) ? 3 : 2),
              (k == 0 || k == 8) ? 2550 : 1700, 0);
    }
    if ((k % 2 == 0) || (bar & 1)) {
        int f = chromatic(root + 24 + chord_min[bar][k % 4] + (k >= 8 ? 12 : 0));
        voice(s, 1 + (k & 1), W_BELL, f, f, spb * 3, (k % 4 == 0) ? 1300 : 950, (k & 1) ? -3 : 3);
    }
    if (bar & 1) {
        int ln = lead_notes[(i + bar * 3) & 15];
        if (ln >= 0) {
            int f = chromatic(root + 24 + ln);
            voice(s, 5, W_SAW, f, f, spb * 6, 720, 2);
            voice(s, 6, W_BELL, f * 2, f * 2, spb * 5, 340, -2);
        }
    }
    if (k == 0 || k == 3 || k == 8 || k == 11 || (bar >= 4 && k == 14))
        voice(s, 9, W_THUMP, 132, 32, 165, (k == 0 || k == 8) ? 5000 : 3300, 0);
    if (k == 4 || k == 12) {
        voice(s, 10, W_NOISE, 0, 0, 190, 2350, -2);
        voice(s, 21, W_THUMP, 210, 80, 90, 2400, 0);
    }
    if (k == 7 || k == 15) voice(s, 8, W_NOISE, 0, 0, 44, 1000, 3);
    if (k & 1) voice(s, 22, W_NOISE, 0, 0, 26, 420, (k & 2) ? 2 : -2);
    if (k == 8 && (bar == 2 || bar == 6)) voice(s, 23, W_BELL, 587, 294, 240, 850, 2);
    if (k == 8 && (bar == 3 || bar == 7)) {
        voice(s, 23, W_SAW, 55, 220, spb * 8, 1700, 0);
        voice(s, 19, W_NOISE, 0, 0, spb * 8, 650, 1);
    }
}
static void sequence(arcade_sound_t *s, int game) {
    if (game == ARC_SENTINEL) { sequence_sentinel(s); return; }
    static const int roots[][8] = {
        { 36, 39, 41, 36, 44, 39, 41, 43 }, /* Orbit: C minor lift, F, G */
        { 43, 38, 45, 40, 43, 36, 40, 45 }, /* Garden: airy G / D / E */
        { 33, 33, 29, 31, 33, 36, 31, 29 }  /* Sentinel: A minor tension */
    };
    static const int center[][8] = {
        { 3, 3, 4, 3, 3, 4, 4, 3 },
        { 4, 3, 4, 3, 4, 4, 3, 4 },
        { 3, 7, 3, 4, 3, 7, 3, 4 }
    };
    static const int tune[][32] = {
        { 0,4,7,12, 0,-1,7,4, 0,4,8,12, 8,7,4,-1, 0,4,7,12, 12,11,7,4, 0,4,9,12, 10,8,7,4 },
        { 7,-1,4,-1, 0,-1,4,7, 4,-1,2,-1, 0,4,7,-1, 7,-1,9,-1, 7,4,0,-1, 2,-1,4,-1, 7,9,11,-1 },
        { 0,-1,3,0, -1,7,-1,3, 0,-1,3,7, -1,10,-1,7, 0,-1,3,0, -1,5,-1,3, 2,-1,5,9, -1,7,-1,3 }
    };
    static const int tempos[] = { 142, 118, 110 };
    int i = s->step, k = i % 16, bar = (i / 16) % 8, root = roots[game][bar], cm = center[game][bar];
    int spb = s->rate * 15 / tempos[game];
    s->remaining = spb;
    s->step = (i + 1) % 128;
    /* Walking bass on the sixteenth-note grid. */
    static const int bass_off[] = { 0, 7, 12, 7, 0, 7, 3, 7 };
    if (k % 2 == 0 || game == ARC_ORBIT)
        voice(s, 0, game == ARC_ORBIT ? W_SAW : W_TRI, chromatic(root + bass_off[(k/2)&7]),
              chromatic(root + bass_off[(k/2)&7] + (game == ARC_SENTINEL ? 0 : 0)), spb * (game == ARC_ORBIT ? 2 : 3), 3100, 0);
    /* Broken chord comping, softer than the bass. */
    int chord[] = { 0, cm, 7, cm + 12, 7, cm, 0, cm };
    if ((game == ARC_ORBIT && k % 4 == 0) || (game == ARC_ORBIT && k % 2 == 1) || k == 4 || k == 10 || k == 14) {
        int c = chromatic(root + 12 + chord[k & 7]);
        voice(s, 1 + (k / 4) % 3, game == ARC_SNAKE ? W_SINE : W_TRI, c, c, spb * (game == ARC_ORBIT ? 3 : 2), 1500, ((k / 4) % 3 - 1) * 3);
    }
    int tn = tune[game][i % 32];
    if (tn >= 0) {
        if (cm == 7 && tn == 4) tn = 3;
        int f = chromatic(root + 24 + tn);
        voice(s, 5, game == ARC_ORBIT ? W_BELL : game == ARC_SNAKE ? W_TRI : W_SAW, f, f, spb * (game == ARC_ORBIT ? 4 : 5), game == ARC_SENTINEL ? 1300 : 2300, 2);
        if (game != ARC_SENTINEL || k % 4 == 0) voice(s, 6, W_SINE, f * 2, f * 2, spb * 2, 700, -2);
    }
    /* Drums. Sentinel's heavy thump suggests machinery ticking below. */
    if (k == 0 || k == 8 || (game == ARC_ORBIT && k == 10) || (game == ARC_SENTINEL && k == 6))
        voice(s, 9, W_THUMP, 140, 34, 150, 5100, 0);
    if (k == 4 || k == 12) voice(s, 10, W_NOISE, 0, 0, game == ARC_SENTINEL ? 190 : 115, 2200, -2);
    if ((game != ARC_SENTINEL && (k == 2 || k == 6 || k == 10 || k == 14)) || (game == ARC_SENTINEL && (k == 7 || k == 15)))
        voice(s, 8, W_NOISE, 0, 0, 40, 950, 3);
}
static void fx_note(arcade_sound_t *s, int n, int wave, int from, int to, int ms, int gain) {
    voice(s, 11 + ((n++) & 3), wave, from, to, ms, gain, 0);
}
static void swish(arcade_sound_t *s, int from, int to, int ms, int gain) { voice(s, 15, W_SAW, from, to, ms, gain, 0); }
void arcade_fx(arcade_t *a, int fx) {
    arcade_sound_t *s = a->sound;
    if (!s || !a->effects) return;
    switch (fx) {
    case AFX_SELECT: fx_note(s, 0, W_BELL, 690, 860, 65, 3800); break;
    case AFX_START: fx_note(s, 0, W_TRI, 294, 587, 210, 5200); fx_note(s, 1, W_BELL, 740, 880, 360, 4600); break;
    case AFX_FAIL: fx_note(s, 0, W_SAW, 294, 51, 660, 5800); fx_note(s, 1, W_TRI, 198, 58, 830, 4500); break;
    case AFX_SUCCESS: fx_note(s, 0, W_BELL, 523, 1046, 350, 5600); fx_note(s, 1, W_BELL, 740, 1480, 500, 5000); fx_note(s, 2, W_TRI, 392, 785, 600, 4000); break;
    case AFX_FLIP: voice(s, 12, W_NOISE, 0, 0, 32, 5000, 0); voice(s, 13, W_THUMP, 280, 100, 77, 6300, 0); break;
    case AFX_LAUNCH: swish(s, 120, 1100, 350, 4500); fx_note(s, 2, W_NOISE, 0, 0, 124, 4300); break;
    case AFX_HIT0: case AFX_HIT1: case AFX_HIT2: case AFX_HIT3:
        fx_note(s, 0, W_BELL, 590 + (fx - AFX_HIT0) * 179, 603 + (fx - AFX_HIT0) * 179, 330, 7200);
        voice(s, 13, W_THUMP, 197, 75, 92, 6400, 0); break;
    case AFX_LANE: fx_note(s, 0, W_BELL, 1174, 1178, 300, 6300); break;
    case AFX_SLING: fx_note(s, 0, W_SAW, 230, 690, 120, 5600); break;
    case AFX_TURN: voice(s, 12, W_SINE, 340, 230, 40, 1400, 0); break;
    case AFX_FRUIT: fx_note(s, 0, W_BELL, 520, 1320, 140, 7600); fx_note(s, 1, W_TRI, 261, 470, 185, 5400); break;
    case AFX_GOLD: fx_note(s, 0, W_BELL, 660, 1760, 180, 7600); fx_note(s, 1, W_BELL, 990, 1980, 270, 6300); break;
    case AFX_SWAP: voice(s, 12, W_NOISE, 0, 0, 102, 3000, 0); fx_note(s, 0, W_SAW, 140, 490, 155, 4000); break;
    case AFX_SHOT: voice(s, 12, W_NOISE, 0, 0, 105, 6400, 0); fx_note(s, 0, W_SAW, 190, 57, 140, 5200); break;
    case AFX_PELLET: voice(s, 12, W_NOISE, 0, 0, 165, 7200, 0); fx_note(s, 0, W_THUMP, 170, 43, 180, 8200); break;
    case AFX_RAIL: swish(s, 1150, 310, 410, 5500); fx_note(s, 0, W_BELL, 1480, 660, 270, 4400); break;
    case AFX_ROCKET: swish(s, 160, 660, 290, 4900); voice(s, 12, W_NOISE, 0, 0, 300, 4200, 0); break;
    case AFX_EXPLODE: voice(s, 12, W_NOISE, 0, 0, 420, 10000, 0); voice(s, 13, W_THUMP, 137, 27, 550, 11000, 0); fx_note(s, 0, W_SAW, 240, 41, 390, 5500); break;
    case AFX_HURT: fx_note(s, 0, W_SAW, 180, 54, 242, 6700); voice(s, 12, W_NOISE, 0, 0, 90, 4800, 0); break;
    case AFX_PICKUP: fx_note(s, 0, W_BELL, 880, 1174, 110, 6500); fx_note(s, 1, W_BELL, 1174, 1760, 160, 5000); break;
    case AFX_JUMP: voice(s, 12, W_NOISE, 0, 0, 125, 1700, 0); fx_note(s, 0, W_TRI, 120, 240, 130, 2500); break;
    case AFX_RELOAD: voice(s, 12, W_NOISE, 0, 0, 55, 4000, 0); fx_note(s, 0, W_THUMP, 210, 120, 80, 5300); break;
    case AFX_CORE: fx_note(s, 0, W_BELL, 660, 990, 175, 6100); fx_note(s, 1, W_BELL, 990, 1480, 220, 4800); break;
    case AFX_SECTOR: fx_note(s, 0, W_TRI, 196, 392, 350, 5800); fx_note(s, 1, W_BELL, 784, 1174, 520, 5200); break;
    case AFX_ENEMY: swish(s, 620, 170, 170, 3700); break;
    case AFX_FOOT: voice(s, 12, W_NOISE, 0, 0, 34, 1000, 0); voice(s, 13, W_THUMP, 112, 65, 48, 2900, 0); break;
    default: break;
    }
}
void arcade_silence(arcade_t *a) {
    if (!a->sound) return;
    audio_stream_close(a->sound->stream);
    kfree(a->sound); a->sound = NULL;
}
static int render(arcade_sound_t *s, voice_t *v) {
    v->phase += v->step; v->step += v->bend;
    int x = (int)(v->phase >> 16) - 32768, y;
    switch (v->wave) {
    case W_SAW: y = x; break;
    case W_BELL: y = (x * 2 + (int)((v->phase * 2) >> 16) - 32768) / 3; break;
    case W_NOISE: s->rnd = s->rnd * 1664525u + 1013904223u; y = (int)(s->rnd >> 16) - 32768; break;
    case W_THUMP: y = 32767 - 2 * (x < 0 ? -x : x); y = y * (65535 - (y < 0 ? -y : y)) / 32768; break;
    case W_SINE: y = x + x / 3; break;
    default: y = 32767 - 2 * (x < 0 ? -x : x); break;
    }
    int env = (v->frames - v->age) * v->gain / v->frames;
    int attack = MAX(1, MIN(60, s->rate / 800));
    if (v->age < attack) env = env * v->age / attack;
    v->age++;
    return y * env / 32768;
}
void arcade_music(arcade_t *a) {
    if (!audio_present() || (!a->music && !a->effects)) { arcade_silence(a); return; }
    if (a->sound && a->sound->rate != audio_rate()) arcade_silence(a);
    if (!a->sound) {
        int stream = audio_stream_open();
        if (stream < 0) return;
        a->sound = kzalloc(sizeof *a->sound);
        if (!a->sound) { audio_stream_close(stream); return; }
        a->sound->stream = stream; a->sound->rate = audio_rate(); a->sound->rnd = 12347;
    }
    arcade_sound_t *s = a->sound;
    int room = audio_stream_room(s->stream);
    int fill = room - s->rate / 16;
    if (fill > s->rate / 12) fill = s->rate / 12;
    int16_t pcm[256 * 2];
    while (fill > 0 && room >= 256) {
        int n = MIN(256, MIN(fill, room));
        for (int i = 0; i < n; i++) {
            if (s->remaining <= 0) sequence(s, a->game->id);
            s->remaining--;
            int left = 0, right = 0, fx = 0;
            for (int j = 0; j < SND_VOICES; j++) {
                voice_t *v = &s->voice[j];
                if (v->age >= v->frames) continue;
                int wave = render(s, v);
                if (j >= 11 && j <= 15) fx += wave;
                else { left += wave * (8 - v->pan) / 8; right += wave * (8 + v->pan) / 8; }
            }
            int echo = s->echo[s->tap];
            s->echo[s->tap] = (int16_t)((left + right + echo) / 4);
            s->tap = (s->tap + 1) % ARRAY_LEN(s->echo);
            int mv = a->music * (a->mode == ARC_PAUSE ? 1 : 3);
            pcm[2*i] = CLAMP((left + echo / 3) * mv / 12 + fx * a->effects / 5, -32767, 32767);
            pcm[2*i+1] = CLAMP((right + echo / 2) * mv / 12 + fx * a->effects / 5, -32767, 32767);
        }
        int wrote = audio_stream_write(s->stream, pcm, n);
        if (wrote <= 0) break;
        fill -= wrote; room -= wrote;
    }
}
