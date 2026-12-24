/* The interactive welcome (sign-in) screen. Logon skin loading and all
 * visual rendering are in logon_theme.c; desktop styles are in theme.c. */
#include "kernel.h"
#include "gfx.h"
#include "theme.h"
#include "wm.h"
#include "apps.h"
#include "disk.h"
#include "audio.h"
#include "fs.h"
#include "usb.h"
#include "logon.h"

/* ---------------- the welcome screen ---------------- */
/* USB diagnostics: without a working keyboard or mouse this screen is the only
 * thing a user can photograph for a bug report. */
static void usb_overlay(canvas_t *c) {
#ifdef __x86_64__
    int y0 = SCREEN_H - 190;
    if (!usb_has_input()) {
        char line[512];
        snprintf(line, sizeof line, "No USB keyboard or mouse was found. Controllers: %s. Devices: %s.",
                 usb_boot_summary(), usb_device_summary());
        int h = draw_text_wrapped(c, FONT_UI, 30, y0, c->w - 60, line, HEX(0xFFD070), 2);
        int y = y0 + h + 6;
        const char *d = usb_diag_text();
        if (*d) y += draw_text_wrapped(c, FONT_SMALL, 30, y, c->w - 60, d, HEX(0xFFD070), 2) + 4;
        draw_text(c, FONT_UI, 30, y, "A PS/2 keyboard and mouse still work; the serial log has the controllers and devices.", HEX(0xFFD070));
    } else {
        /* Shown whether or not input has arrived: when the pointer moves
         * and clicks by itself, this is the only place that says which
         * interface did it, and a photo of it is the whole bug report. */
        char line[1024];
        snprintf(line, sizeof line,
                 usb_input_active()
                 ? "USB input is working. Controllers: %s. Devices: %s."
                 : "USB keyboard/mouse enumerated, but no input has arrived yet. Controllers: %s. Devices: %s.",
                 usb_boot_summary(), usb_device_summary());
        int h = draw_text_wrapped(c, FONT_UI, 30, y0, c->w - 60, line, HEX(0xFFD070), 2);
        int y = y0 + h + 6;
        const char *d = usb_diag_text();
        if (*d) y += draw_text_wrapped(c, FONT_SMALL, 30, y, c->w - 60, d, HEX(0xFFD070), 2) + 4;
        const char *l = usb_live_text();
        if (*l) {
            snprintf(line, sizeof line, "%s (boot/rep = its protocol, k/m = the report length its descriptor gives, id = its report ID, i = interrupt polls, r = reports from them, g = GET_REPORT answers, lk = key or bt = buttons in the last report, n = its length, rp = its bytes, bp = button presses, ~ = a second interface on the same endpoint, x = reports refused as another interface's format)", l);
            y += draw_text_wrapped(c, FONT_SMALL, 30, y, c->w - 60, line, HEX(0xFFD070), 2) + 4;
        }
        const char *e = usb_event_text();
        if (*e) {
            snprintf(line, sizeof line, "Last input: %s (usage 04 is 'a', 05 is 'b'; b = buttons, then dx,dy)", e);
            y += draw_text_wrapped(c, FONT_SMALL, 30, y, c->w - 60, line, HEX(0xFFD070), 2) + 4;
        }
        draw_text(c, FONT_UI, 30, y, "A PS/2 keyboard and mouse still work; the serial log has the controllers and devices.", HEX(0xFFD070));
    }
    draw_text_wrapped(c, FONT_SMALL, 30, SCREEN_H - 212, c->w - 60, audio_summary(), HEX(0xFFD070), 1);
#else
    (void)c;
#endif
}

/* the classic screen's background, for the shut-down screen and dialogs */
void logon_paint_background(canvas_t *c) { logon_background(c, logon_skin_current()); }

static logon_state_t ls;
static char login_pw[32];
static const logon_skin_t *cur_skin;
static void welcome_paint(void) {
    ls.pw_len = strlen(login_pw);
    logon_render(&screen, cur_skin, &ls);
    usb_overlay(&screen);
}
static void present(void) { gfx_present(ls.hot ? CURSOR_HAND : CURSOR_ARROW, wm_mouse_x, wm_mouse_y); }
static void reset_for_skin(void) {
    cur_skin = logon_skin_current();
    int lay = cur_skin->layout;
    bool nonclassic = lay != LOGON_LAYOUT_CLASSIC;
    bool help = ls.help && nonclassic;
    memset(&ls, 0, sizeof ls);
    login_pw[0] = 0;
    ls.selected = (lay == LOGON_LAYOUT_SIGNIN || lay == LOGON_LAYOUT_AURORA || lay == LOGON_LAYOUT_GALAXY) && user_password[0];
    ls.help = help;
}
/* the user asked to sign in: true when that is done */
static bool try_sign_in(void) {
    if (!user_password[0]) return true;
    if (cur_skin->layout == LOGON_LAYOUT_CLASSIC && !ls.ask_pw) { ls.ask_pw = true; ls.bad_pw = false; login_pw[0] = 0; return false; }
    if (cur_skin->layout != LOGON_LAYOUT_CLASSIC && !ls.selected) { ls.selected = true; return false; }
    if (password_matches(login_pw)) return true;
    ls.bad_pw = true; login_pw[0] = 0;
    return false;
}
bool welcome_active;                 /* the welcome screen's own loop runs (not the desktop's) */
void welcome_screen(void) {
    mouse_state_t ms; key_event_t ke;
    int prev = 0;
    welcome_active = true;
    usb_input_reset();
    logon_skins_load();
    ls.help = false;
    reset_for_skin();
    welcome_paint(); present();
    uint32_t next = timer_ticks() + 500, clock_next = timer_ticks() + 1000;
    int shown_active = 0, shown_minute = -1;
    for (;;) {
        bool login = false, redraw = false;
        gui_heartbeat = timer_ticks();
        bool nonclassic = cur_skin->layout != LOGON_LAYOUT_CLASSIC;
        bool typing = nonclassic ? (ls.selected && user_password[0]) : ls.ask_pw;
        while (keyboard_poll(&ke)) {
            if (!ke.pressed) continue;
            redraw = true;
            ls.notice = NULL;
            if (ke.key == KEY_ESC && ls.help) { ls.help = false; continue; }
            if (typing) {
                if (ke.key == KEY_ESC) {
                    ls.bad_pw = false;
                    if (login_pw[0]) login_pw[0] = 0;
                    else if (!nonclassic) ls.ask_pw = false;
                } else if (ke.key == KEY_BACKSPACE) { int l = strlen(login_pw); if (l) login_pw[l - 1] = 0; }
                else if (ke.key == KEY_ENTER) login = try_sign_in();
                else if (ke.ch >= 32 && ke.ch < 127 && strlen(login_pw) < sizeof login_pw - 1) {
                    int l = strlen(login_pw); login_pw[l] = ke.ch; login_pw[l + 1] = 0; ls.bad_pw = false;
                }
            } else if (ke.key == KEY_ENTER || ke.key == ' ') login = try_sign_in();
            if (login) break;
        }
        if (!login && mouse_poll(&ms)) {
            wm_mouse_x = ms.x; wm_mouse_y = ms.y;
            int nh = HIT_NONE;
            /* the help panel sits on top of everything else */
            for (int i = HIT_COUNT - 1; i > HIT_NONE; i--) if (ls.hit[i].w && pt_in(ls.hit[i], ms.x, ms.y)) { nh = i; break; }
            bool click = (ms.buttons & 1) && !(prev & 1);
            prev = ms.buttons;
            if (click) {
                ls.notice = NULL;
                switch (nh) {
                case HIT_USER: case HIT_SIGNIN: case HIT_PW:
                    if (nh == HIT_PW) break;
                    login = try_sign_in();
                    break;
                case HIT_POWER:
                    shell_show_shutdown();
                    /* cancelled (or woken from stand by): back to signing in */
                    break;
                case HIT_HELP: ls.help = !ls.help; break;
                case HIT_HINT: ls.hint = !ls.hint; break;
                case HIT_CANCEL:
                    login_pw[0] = 0; ls.bad_pw = false;
                    if (cur_skin->layout == LOGON_LAYOUT_BLUE) ls.selected = false;
                    break;
                case HIT_HELP_CLOSE: ls.help = false; break;
                case HIT_NEXT_SKIN: {
                    int n = logon_skin_count(), i = (logon_skin_current_index() + 1) % MAX(n, 1);
                    logon_skin_set_current(logon_skin_get(i)->file);
                    reset_for_skin();
                    break;
                }
                case HIT_GUEST:
                    if (!user_password[0]) login = true;
                    else ls.notice = "There is no Guest account on this computer. Sign in with your password.";
                    break;
                default: break;
                }
                redraw = true;
            }
            if (nh != ls.hot) { ls.hot = nh; redraw = true; }
            else if (!redraw) gfx_move_cursor(nh && nh != HIT_PW ? CURSOR_HAND : nh == HIT_PW ? CURSOR_IBEAM : CURSOR_ARROW, ms.x, ms.y);
        }
        if (login) break;
        /* the clock, once a minute */
        if (cur_skin->layout == LOGON_LAYOUT_SIGNIN && cur_skin->show_clock && (int32_t)(timer_ticks() - clock_next) >= 0) {
            clock_next = timer_ticks() + 1000;
            rtc_time_t t; rtc_now(&t);
            if (t.minute != shown_minute) { if (shown_minute >= 0) redraw = true; shown_minute = t.minute; }
        }
        /* While no USB report has arrived, the text on this screen is the only
         * place the counters can be read, so keep it up to date; and redraw
         * once when they start working, to take the notice away. */
        int active = usb_input_active();
        bool idle_usb = usb_has_input() && !active;
        if (active != shown_active || (idle_usb && (int32_t)(timer_ticks() - next) >= 0)) {
            shown_active = active;
            next = timer_ticks() + 500;
            redraw = true;
        }
        if (redraw) { welcome_paint(); present(); }
        /* Sleep until the next poll/shell interval instead of looping on every
         * 4 ms timer interrupt; input is still serviced every 16 ms. */
        task_sleep(16);
    }
    welcome_active = false;
    ls.logging_in = true; ls.hot = HIT_NONE; ls.help = false; ls.bad_pw = false; ls.notice = NULL;
    if (cur_skin->layout != LOGON_LAYOUT_CLASSIC) ls.selected = true;
    for (int f = 0; f < 50; f++) {
        ls.frame = f;
        gui_heartbeat = timer_ticks();
        welcome_paint();
        gfx_present(CURSOR_BUSY, wm_mouse_x, wm_mouse_y);
        task_sleep(16);
    }
    memset(login_pw, 0, sizeof login_pw);
    speaker_beep(0, 0);
    /* the rendered backgrounds (up to three screens' worth) are only needed while this screen is
     * up: the desktop gets the memory back */
    logon_backgrounds_release();
}
