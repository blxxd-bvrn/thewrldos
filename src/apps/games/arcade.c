/* Shared native arcade shell: title / pause / options screens and bitmap state.
 * The three games in this folder keep their own rules, artwork and HUD. */
#include "arcade.h"

enum { P_MAIN, P_GUIDE, P_OPTIONS };
enum { ACT_START, ACT_CONTINUE, ACT_HELP, ACT_SETTINGS, ACT_MENU, ACT_QUIT,
       ACT_MUSIC, ACT_EFFECTS, ACT_DIFFICULTY, ACT_BACK };
static const int main_items[] = { ACT_START, ACT_HELP, ACT_SETTINGS, ACT_QUIT };
static const int pause_items[] = { ACT_CONTINUE, ACT_START, ACT_HELP, ACT_SETTINGS, ACT_MENU, ACT_QUIT };
static const int over_items[] = { ACT_START, ACT_MENU, ACT_QUIT };
static const int options_items[] = { ACT_MUSIC, ACT_EFFECTS, ACT_DIFFICULTY, ACT_BACK };
static const int guide_items[] = { ACT_BACK };
static const uint32_t accents[] = { HEX(0x55e9ff), HEX(0xffd45c), HEX(0xff9b57) };
static const uint32_t shadows[] = { HEX(0x080a25), HEX(0x052b20), HEX(0x071b22) };

canvas_t *arcade_art(const char *base, const char *suffix) {
    char path[100], err[100]; uint32_t len;
    snprintf(path, sizeof path, "C:\\WRLD\\Arcade\\%s-%s", base, suffix);
    uint8_t *data = vfs_read_file(path, &len);
    if (!data) return NULL;
    canvas_t *image = image_decode(data, len, err, sizeof err);
    kfree(data);
    return image;
}
void arcade_sprite(arcade_t *a, canvas_t *c, int tile, int cx, int cy, int size, int alpha) {
    canvas_t *sheet = a->sprites;
    if (!sheet || size < 1 || tile < 0 || tile >= sheet->w / sheet->h) return;
    canvas_t part = *sheet;
    part.w = part.h; part.px += tile * part.h;
    blit_scaled_alpha(c, R(cx - size/2, cy - size/2, size, size), &part, alpha);
}

static void save_best(arcade_t *a) {
    if (a->score <= a->best) return;
    a->best = a->score;
    char text[20]; snprintf(text, sizeof text, "%d", a->best);
    settings_set(a->game->best_key, text); settings_save();
}
static void menu_sfx(arcade_t *a, int event) {
    if (a->game && a->game->audio_event) a->game->audio_event(a, event);
}
static void save_audio(arcade_t *a) {
    char text[8];
    snprintf(text, sizeof text, "%d", a->music); settings_set("arcade_music", text);
    snprintf(text, sizeof text, "%d", a->effects); settings_set("arcade_effects", text);
    settings_save();
}
static void change_mode(arcade_t *a, int mode) {
    if (a->mode == ARC_PLAY && a->game->release) a->game->release(a);
    a->mode = mode; a->panel = P_MAIN; a->selected = 0; a->last = timer_ticks();
    if (a->window) {
        a->restart_hover = false;
        a->window->cursor = (mode == ARC_PLAY && a->game->id == ARC_SENTINEL) ? CURSOR_NONE : CURSOR_ARROW;
        a->window->dirty = true;
    }
    if (mode == ARC_PLAY) menu_sfx(a, ARC_SFX_START);
}
static void begin_run(arcade_t *a) {
    save_best(a);
    a->score = 0; a->won = false; a->stats[0] = 0;
    change_mode(a, ARC_PLAY);
    a->last = timer_ticks();
    a->game->reset(a);
}
void arcade_finish(arcade_t *a, bool won) {
    save_best(a); a->won = won;
    change_mode(a, ARC_OVER);
    menu_sfx(a, won ? ARC_SFX_SUCCESS : ARC_SFX_FAIL);
}

typedef struct { const int *act; int n, x, y, w, step; } menu_geometry_t;
static menu_geometry_t menu_geometry(arcade_t *a) {
    int mid = a->game->height / 2;
    if (a->panel == P_GUIDE) return (menu_geometry_t){ guide_items, 1, 48, mid + 164, 220, 38 };
    if (a->panel == P_OPTIONS) return (menu_geometry_t){ options_items, 4, 48, mid - 66, 370, 49 };
    if (a->mode == ARC_PAUSE) return (menu_geometry_t){ pause_items, 6, 48, mid - 93, 252, 40 };
    if (a->mode == ARC_OVER) return (menu_geometry_t){ over_items, 3, 48, mid + 37, 252, 42 };
    return (menu_geometry_t){ main_items, 4, 48, mid - 10, 246, 46 };
}
static rect_t menu_rect(menu_geometry_t m, int i) { return R(m.x, m.y + i * m.step, m.w, m.step - 7); }
static void select_item(arcade_t *a, int delta) {
    menu_geometry_t m = menu_geometry(a);
    int action = m.act[a->selected];
    switch (action) {
    case ACT_CONTINUE: change_mode(a, ARC_PLAY); break;
    case ACT_START: begin_run(a); return;
    case ACT_MENU: save_best(a); change_mode(a, ARC_TITLE); break;
    case ACT_QUIT: wm_close(a->window); return;
    case ACT_HELP: a->panel = P_GUIDE; a->selected = 0; break;
    case ACT_SETTINGS: a->panel = P_OPTIONS; a->selected = 0; break;
    case ACT_BACK: a->panel = P_MAIN; a->selected = 0; break;
    case ACT_MUSIC: a->music = (a->music + delta + 5) % 5; save_audio(a); break;
    case ACT_EFFECTS: a->effects = (a->effects + delta + 5) % 5; save_audio(a); break;
    case ACT_DIFFICULTY: a->option = (a->option + delta + 3) % 3; break;
    default: break;
    }
    menu_sfx(a, ARC_SFX_SELECT);
    a->window->dirty = true;
}

static const char *action_label(arcade_t *a, int action) {
    switch (action) {
    case ACT_START: return a->mode == ARC_TITLE ? a->game->start : a->mode == ARC_PAUSE ? "Restart run" : "Run it back";
    case ACT_CONTINUE: return "Resume";
    case ACT_HELP: return "Field manual";
    case ACT_SETTINGS: return "Settings";
    case ACT_MENU: return "Main menu";
    case ACT_QUIT: return "Quit game";
    case ACT_BACK: return "Back";
    case ACT_MUSIC: return "Music";
    case ACT_EFFECTS: return "Sound FX";
    case ACT_DIFFICULTY: return a->game->option ? a->game->option : "Mode";
    }
    return "";
}
static void menu_draw(arcade_t *a, canvas_t *c) {
    const arcade_game_t *g = a->game;
    int id = g->id, mid = c->h / 2, left = 48;
    uint32_t accent = accents[id], shadow = shadows[id];
    bool main = a->mode == ARC_TITLE && a->panel == P_MAIN;
    menu_geometry_t m = menu_geometry(a);
    if (a->cover) {
        /* The left side is kept dark so titles and controls always read cleanly. */
        int width = a->cover->w * c->h / MAX(1, a->cover->h);
        int ox = -(int)((width - c->w) * 0.58f);
        if (ox > 0) ox = 0;
        blit_scaled_alpha(c, R(ox, 0, width, c->h), a->cover, 255);
    } else gfx_clear(c, shadow);
    int edge = a->panel == P_GUIDE ? c->w : a->panel == P_OPTIONS ? MIN(c->w, 488) : 344;
    int veil = main ? 36 : a->panel == P_GUIDE ? 190 : 130;
    for (int x = 0; x < edge + 176; x += 2) {
        int a0 = MIN(255, veil * MAX(0, edge + 176 - x) / 176);
        blend_rect(c, x, 0, 2, c->h, shadow, a0);
    }
    fill_rect(c, 20, main ? mid - 136 : mid - 222, 4, main ? 78 : 46, accent);
    if (main) {
        char b[64];
        if (a->logo) blit_scaled_alpha(c, R(left, mid - 65 - a->logo->h, a->logo->w, a->logo->h), a->logo, 255);
        else draw_text(c, arc_font(35), left, mid - 110, g->name, WHITE);
        snprintf(b, sizeof b, "BEST  %06d", a->best);
        draw_text(c, arc_mono(14), left, mid + 169, b, accent);
    } else {
        const char *heading = a->panel == P_GUIDE ? "Field manual" : a->panel == P_OPTIONS ? "Settings" :
                              a->mode == ARC_PAUSE ? "Paused" : a->won ? "Sector secured" : "Signal lost";
        int y = mid - 218;
        draw_text(c, arc_mono(13), left, y, g->name, accent);
        draw_text(c, arc_font(37), left, y + 22, heading, WHITE);
        if (a->panel == P_GUIDE) {
            draw_text_wrapped(c, font_sized(FAM_SANS, 14, false, false), left, mid - 139, c->w - 96, g->hint, WHITE, 2);
            for (int i = 0; i < 8 && g->controls[i][0]; i++) {
                draw_text(c, arc_mono(13), left, mid - 52 + i * 25, g->controls[i][0], accent);
                draw_text(c, font_sized(FAM_SANS, 14, false, false), left + 190, mid - 52 + i * 25, g->controls[i][1], WHITE);
            }
        } else if (a->panel == P_OPTIONS) {
            draw_text(c, font_sized(FAM_SANS, 15, false, false), left, mid - 112,
                      "Left / Right or click the arrows to adjust.", WHITE);
        } else {
            char b[96];
            snprintf(b, sizeof b, "%06d pts", a->score);
            draw_text(c, arc_mono(16), left, mid - 138, b, accent);
            if (a->stats[0]) draw_text(c, arc_font(14), left, mid - 114, a->stats, WHITE);
        }
    }
    for (int i = 0; i < m.n; i++) {
        int action = m.act[i]; rect_t r = menu_rect(m, i);
        bool hot = i == a->selected;
        const char *label = action_label(a, action);
        uint32_t text = hot ? shadow : WHITE;
        if (hot) {
            if (id == ARC_ORBIT) {
                gradient_round_rect(c, r.x, r.y, r.w, r.h, 10, lighten(accent, 48), accent);
                blend_rect(c, r.x + 4, r.y + r.h - 5, r.w - 16, 2, WHITE, 110);
            } else if (id == ARC_SNAKE) {
                fill_round_rect(c, r.x, r.y + 3, r.w, r.h, r.h / 2, darken(accent, 100));
                gradient_round_rect(c, r.x, r.y, r.w, r.h, r.h / 2, lighten(accent, 28), accent);
            } else {
                /* Sentinel: chamfered diagonal edges, orange keyline. */
                fill_rect(c, r.x + 9, r.y, r.w - 18, r.h, accent);
                fill_rect(c, r.x, r.y + 9, r.w, r.h - 18, accent);
                fill_rect(c, r.x + 4, r.y + 4, r.w - 8, r.h - 8, accent);
                fill_rect(c, r.x + 2, r.y + 2, 3, r.h - 4, WHITE);
            }
        } else {
            fill_round_rect_blend(c, r.x, r.y, r.w, r.h, id == ARC_SNAKE ? r.h / 2 : 5, shadow, 190);
            if (id == ARC_SENTINEL) draw_rect(c, r.x, r.y, r.w, r.h, HEX(0x566367));
        }
        int ty = r.y + (r.h - 19) / 2 - (id == ARC_SENTINEL ? 1 : 0);
        draw_text(c, arc_font(17), left + 19, ty, label, text);
        if (action == ACT_MUSIC || action == ACT_EFFECTS || action == ACT_DIFFICULTY) {
            char value[40];
            if (action == ACT_DIFFICULTY) strlcpy(value, g->choices[a->option], sizeof value);
            else snprintf(value, sizeof value, "%d%%", (action == ACT_MUSIC ? a->music : a->effects) * 25);
            rect_t val = R(m.x + 183, r.y, m.w - 194, r.h);
            draw_text_centered(c, arc_mono(16), val, value, text);
            draw_text_centered(c, arc_mono(17), R(m.x + 164, r.y, 20, r.h), "<", text);
            draw_text_centered(c, arc_mono(17), R(m.x + m.w - 25, r.y, 20, r.h), ">", text);
        } else if (hot) {
            int ux = r.x + r.w - 25, uy = r.y + r.h / 2;
            draw_thick_line(c, ux - 4, uy - 4, ux + 2, uy, 2, text);
            draw_thick_line(c, ux + 2, uy, ux - 4, uy + 4, 2, text);
        }
    }
    const char *foot = a->panel == P_OPTIONS ? "Changes save automatically" :
                       a->panel == P_GUIDE ? "ESC  return" : "UP/DOWN  select    ENTER  confirm    ESC  back";
    draw_text(c, arc_mono(11), left, c->h - 25, foot, a->panel == P_GUIDE ? WHITE : accent);
}

/* Orbit Pinball's always-available restart control. It sits at the bottom of
 * the instrument panel, below the control legend, so it never covers the
 * playfield or the score display. */
static rect_t restart_rect(arcade_t *a) {
    return R(431, 612, 243, 24);
}
static void arcade_draw(window_t *w) {
    arcade_t *a = w->data; canvas_t *c = w->surf;
    if (c->w != a->game->width || c->h != a->game->height) {
        if (!a->display) a->display = canvas_new(a->game->width, a->game->height);
        if (!a->display) return;
        c = a->display;
    }
    if (a->mode == ARC_PLAY) a->game->draw(a, c); else menu_draw(a, c);
    if (a->mode == ARC_PLAY && a->game->id == ARC_ORBIT) {
        rect_t rr = restart_rect(a);
        bool hot = a->restart_hover;
        fill_round_rect_blend(c, rr.x, rr.y, rr.w, rr.h, 7, hot ? HEX(0x16305c) : HEX(0x05061c), 236);
        draw_round_rect(c, rr.x, rr.y, rr.w, rr.h, 7, hot ? HEX(0xb8fbff) : HEX(0x4aa8ff));
        draw_text_centered(c, arc_font(14), rr, "RESTART RUN   F2", hot ? WHITE : HEX(0xcdf6ff));
    }
    if (c != w->surf) blit_scaled_bilinear(w->surf, R(0, 0, w->surf->w, w->surf->h), c, 255);
}
static void arcade_tick(window_t *w) {
    arcade_t *a = w->data;
    uint32_t now = timer_ticks(), elapsed = now - a->last; a->last = now;
    if (!a->active) return;
    int ms = elapsed > 100 ? 100 : (int)elapsed;
    /* Each game drives its own soundtrack and effects, including title and pause. */
    if (a->game->audio_tick) a->game->audio_tick(a, ms);
    if (a->mode != ARC_PLAY) return;
    if (ms > 0) a->game->update(a, ms);
    w->dirty = true;
}
static void arcade_key(window_t *w, key_event_t *e) {
    arcade_t *a = w->data;
    int key = e->key;
    if (key >= 'A' && key <= 'Z') key += 'a' - 'A';
    if (e->pressed && key == KEY_F2) { begin_run(a); return; }
    if (a->mode == ARC_PLAY) {
        if (e->pressed && (key == 'p' || key == KEY_ESC)) { change_mode(a, ARC_PAUSE); return; }
        a->game->key(a, key, e->pressed);
        return;
    }
    if (!e->pressed) return;
    menu_geometry_t m = menu_geometry(a);
    if (key == KEY_ESC || (key == 'p' && a->mode == ARC_PAUSE)) {
        if (a->panel != P_MAIN) { a->panel = P_MAIN; a->selected = 0; }
        else if (a->mode == ARC_PAUSE) change_mode(a, ARC_PLAY);
        else if (a->mode != ARC_TITLE) { save_best(a); change_mode(a, ARC_TITLE); }
    } else if (key == KEY_UP || key == KEY_DOWN || key == KEY_TAB) {
        a->selected = (a->selected + (key == KEY_UP ? m.n - 1 : 1)) % m.n;
        menu_sfx(a, ARC_SFX_SELECT);
    } else if (key == KEY_ENTER || (key == ' ' && a->panel != P_OPTIONS)) {
        select_item(a, 1);
    } else if (a->panel == P_OPTIONS && (key == KEY_LEFT || key == KEY_RIGHT)) {
        select_item(a, key == KEY_LEFT ? -1 : 1);
    } else if (a->mode == ARC_PAUSE && key == 'r') { begin_run(a); }
    w->dirty = true;
}
static void arcade_mouse(window_t *w, int type, int x, int y, int btn) {
    arcade_t *a = w->data;
    x = x * a->game->width / MAX(1, w->surf->w);
    y = y * a->game->height / MAX(1, w->surf->h);
    if (a->mode == ARC_PLAY) {
        if (a->game->id == ARC_ORBIT) {
            bool over = pt_in(restart_rect(a), x, y);
            if (over != a->restart_hover) {
                a->restart_hover = over; w->cursor = over ? CURSOR_HAND : CURSOR_ARROW; w->dirty = true;
            }
            if (type == ME_DOWN && (btn & MB_LEFT) && over) { begin_run(a); return; }
        }
        a->game->mouse(a, type, x, y, btn);
        return;
    }
    if (type == ME_LEAVE) { w->cursor = CURSOR_ARROW; return; }
    menu_geometry_t m = menu_geometry(a);
    w->cursor = CURSOR_ARROW;
    for (int i = 0; i < m.n; i++) if (pt_in(menu_rect(m, i), x, y)) {
        w->cursor = CURSOR_HAND;
        if (type == ME_MOVE || type == ME_DOWN) { if (a->selected != i) { a->selected = i; a->window->dirty = true; } }
        if (type == ME_DOWN && btn == MB_LEFT) {
            int action = m.act[i];
            int adjust = (action == ACT_MUSIC || action == ACT_EFFECTS || action == ACT_DIFFICULTY)
                         ? (x >= m.x + 158 && x < m.x + 184 ? -1 : 1) : 1;
            select_item(a, adjust);
        }
        return;
    }
}
static void arcade_focus(window_t *w, bool active) {
    arcade_t *a = w->data; a->active = active;
    if (!active) {
        if (a->mode == ARC_PLAY) change_mode(a, ARC_PAUSE);
        if (a->game->audio_stop) a->game->audio_stop(a);
    }
}
static void arcade_destroy(window_t *w) {
    arcade_t *a = w->data;
    if (a->game->audio_stop) a->game->audio_stop(a);
    save_best(a);
    canvas_free(a->display); canvas_free(a->cover); canvas_free(a->logo);
    canvas_free(a->board); canvas_free(a->sprites);
    w->data = NULL;
    if (a->game->free) a->game->free(a);
}
bool arcade_open(const arcade_game_t *game, void *memory) {
    arcade_t *a = memory;
    if (!a) return false;
    rect_t area = wm_work_area();
    int wmax = MAX(360, area.w - 16), hmax = MAX(270, area.h - 8);
    int width = MIN(game->width, wmax);
    if ((long)width * game->height / game->width > hmax)
        width = hmax * game->width / game->height;
    int height = width * game->height / game->width;
    window_t *w = wm_create(game->name, -1, -1, MAX(320, width), MAX(240, height), WF_NO_MAX);
    if (!w) return false;
    a->game = game; a->window = w; a->active = true; a->restart_hover = false;
    a->music = 2; a->effects = 3; a->option = 1; a->mode = ARC_TITLE;
    const char *saved = settings_get("arcade_music"); if (saved) a->music = CLAMP(atoi(saved), 0, 4);
    saved = settings_get("arcade_effects"); if (saved) a->effects = CLAMP(atoi(saved), 0, 4);
    const char *best = settings_get(game->best_key); a->best = best ? atoi(best) : 0;
    a->cover = arcade_art(game->asset, "keyart.jpg"); a->logo = arcade_art(game->asset, "title.png");
    if (game->id != ARC_SENTINEL) {
        a->board = arcade_art(game->asset, "board.jpg");
        a->sprites = arcade_art(game->asset, "sprites.png");
    }
    w->data = a; w->paint = arcade_draw; w->key = arcade_key; w->mouse = arcade_mouse;
    w->activate = arcade_focus; w->destroy = arcade_destroy; w->icon = game->icon;
    wm_center(w); wm_set_timer(w, game->tick_ms, arcade_tick);
    return true;
}
