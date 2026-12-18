#ifndef WRLD_ARCADE_H
#define WRLD_ARCADE_H
#include "kernel.h"
#include "gfx.h"
#include "wm.h"
#include "apps.h"
#include "disk.h"

enum { ARC_ORBIT, ARC_SNAKE, ARC_SENTINEL };
enum { ARC_TITLE, ARC_PLAY, ARC_PAUSE, ARC_OVER };
enum { AFX_SELECT, AFX_START, AFX_FAIL, AFX_SUCCESS, AFX_FLIP, AFX_LAUNCH,
       AFX_HIT0, AFX_HIT1, AFX_HIT2, AFX_HIT3, AFX_LANE, AFX_SLING, AFX_TURN,
       AFX_FRUIT, AFX_GOLD, AFX_SWAP, AFX_SHOT, AFX_PELLET, AFX_RAIL, AFX_ROCKET,
       AFX_EXPLODE, AFX_HURT, AFX_PICKUP, AFX_JUMP, AFX_RELOAD, AFX_CORE, AFX_SECTOR,
       AFX_ENEMY, AFX_FOOT };

/* The host owns the window, menus and mixer. Each game places arcade_t first
 * in its state and supplies drawing, simulation and input callbacks. */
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
} arcade_game_t;

typedef struct arcade_sound arcade_sound_t;
typedef struct {
    const arcade_game_t *game;
    window_t *window;
    canvas_t *cover, *logo, *board, *sprites, *display;
    arcade_sound_t *sound;
    int mode, panel, selected, music, effects, option;
    int score, best;
    bool won, active;
    uint32_t last;
    char stats[112];
} arcade_t;

bool arcade_open(const arcade_game_t *game, void *state);
void arcade_finish(arcade_t *a, bool won);
void arcade_fx(arcade_t *a, int effect);
void arcade_music(arcade_t *a);
void arcade_silence(arcade_t *a);
canvas_t *arcade_art(const char *base, const char *suffix);
void arcade_sprite(arcade_t *a, canvas_t *c, int tile, int cx, int cy, int size, int alpha);
static inline int arc_font(int px) { return font_sized(FAM_SANS, px, true, false); }
static inline int arc_mono(int px) { return font_sized(FAM_MONO, px, true, false); }
#endif
