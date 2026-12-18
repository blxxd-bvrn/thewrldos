#ifndef WRLD_ARCADE_H
#define WRLD_ARCADE_H
#include "kernel.h"
#include "gfx.h"
#include "wm.h"
#include "apps.h"
#include "disk.h"

enum { ARC_ORBIT, ARC_SNAKE, ARC_SENTINEL };
enum { ARC_TITLE, ARC_PLAY, ARC_PAUSE, ARC_OVER };
/* Menu-level prompts handed to each game's own audio player. */
enum { ARC_SFX_SELECT, ARC_SFX_START, ARC_SFX_FAIL, ARC_SFX_SUCCESS };

/* The host owns the window and menus. Each game places arcade_t first in its
 * state and supplies drawing, simulation, input and its own audio callbacks. */
typedef struct {
    int id, width, height, icon, tick_ms;
    const char *name, *asset, *best_key, *start, *hint;
    const char *controls[8][2];
    const char *option, *choices[3];
    void (*reset)(void *state);
    void (*update)(void *state, int ms);
    void (*draw)(void *state, canvas_t *c);
    void (*key)(void *state, int key, bool down);
    void (*mouse)(void *state, int type, int x, int y, int btn);
    void (*release)(void *state);
    void (*free)(void *state);
    void (*audio_tick)(void *state, int ms);
    void (*audio_stop)(void *state);
    void (*audio_event)(void *state, int event);
} arcade_game_t;

typedef struct {
    const arcade_game_t *game;
    window_t *window;
    canvas_t *cover, *logo, *board, *sprites, *display;
    int mode, panel, selected, music, effects, option;
    int score, best;
    bool won, active, restart_hover;
    uint32_t last;
    char stats[112];
} arcade_t;

bool arcade_open(const arcade_game_t *game, void *state);
void arcade_finish(arcade_t *a, bool won);
canvas_t *arcade_art(const char *base, const char *suffix);
void arcade_sprite(arcade_t *a, canvas_t *c, int tile, int cx, int cy, int size, int alpha);
static inline int arc_font(int px) { return font_sized(FAM_SANS, px, true, false); }
static inline int arc_mono(int px) { return font_sized(FAM_MONO, px, true, false); }
#endif
