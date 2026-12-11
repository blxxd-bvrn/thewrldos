/* Text to Speech: speak typed text or text files aloud using the native
 * formant synthesizer (src/kernel/tts.c), adjust voice/speed/pitch/volume,
 * toggle Narrator mode, and export spoken audio as standard WAV files. */
#include "kernel.h"
#include "gfx.h"
#include "theme.h"
#include "wm.h"
#include "apps.h"
#include "audio.h"
#include "tts.h"
#include "disk.h"
#include "fs.h"

typedef void (*fdlg_cb_t)(void *ctx, const char *path);
void file_dialog(const char *title, const char *initial, bool save, const char *ext, fdlg_cb_t cb, void *ctx);

typedef struct {
    char text[512];
    char phonemes[256];
    char last_text[512];
    char status[140];
    bool was_speaking;
} speech_t;

static window_t *sp_win;

static void sp_update_phonemes(speech_t *m) {
    if (!strcmp(m->text, m->last_text)) return;
    strlcpy(m->last_text, m->text, sizeof m->last_text);
    tts_phonemes(m->text, m->phonemes, sizeof m->phonemes);
}

static void sp_speak(speech_t *m) {
    if (!m->text[0]) { strlcpy(m->status, "Type something to speak first.", sizeof m->status); return; }
    if (!audio_present()) { strlcpy(m->status, "No sound device is active; use Save WAV to export audio.", sizeof m->status); return; }
    if (tts_speak(m->text, &tts_settings)) {
        snprintf(m->status, sizeof m->status, "Speaking with %s...", tts_voice_name(tts_settings.voice));
        m->was_speaking = true;
    } else {
        strlcpy(m->status, "Could not synthesize speech.", sizeof m->status);
    }
}

static void sp_save_cb(void *ctx, const char *path) {
    window_t *w = ctx;
    if (!wm_alive(w)) return;
    speech_t *m = w->data;
    if (!path || !*path) return;
    if (tts_save_wav(path, m->text, &tts_settings))
        snprintf(m->status, sizeof m->status, "Saved spoken audio to %s", path_basename(path));
    else
        strlcpy(m->status, "Could not save the WAV file.", sizeof m->status);
    w->dirty = true;
}

static void sp_fill_time(speech_t *m) {
    rtc_time_t t; rtc_now(&t);
    static const char *days[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
    static const char *mons[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December" };
    int h = t.hour % 12; if (!h) h = 12;
    snprintf(m->text, sizeof m->text, "The time is %d %02d %s. Today is %s, %s %d, %d.",
             h, t.minute, t.hour >= 12 ? "PM" : "AM",
             days[t.weekday % 7], mons[(t.month + 11) % 12], t.day, t.year);
    sp_update_phonemes(m);
}

static void sp_fill_status(speech_t *m) {
    uint32_t total_mb = (uint32_t)(mm_total() / (1024u * 1024u));
    uint32_t used_mb = (uint32_t)(mm_used() / (1024u * 1024u));
    snprintf(m->text, sizeof m->text, "THE WRLD OS is ready. Using %u of %u megabytes of memory. Sound is %s.",
             used_mb, total_mb, audio_present() ? "connected" : "offline");
    sp_update_phonemes(m);
}

static void sp_tick(window_t *w) {
    speech_t *m = w->data;
    bool now = tts_speaking();
    if (m->was_speaking && !now) {
        m->was_speaking = false;
        strlcpy(m->status, "Ready.", sizeof m->status);
        w->dirty = true;
    }
}

static void sp_paint(window_t *w) {
    speech_t *m = w->data;
    canvas_t *c = w->surf;
    sp_update_phonemes(m);
    gfx_clear(c, T.face);

    /* Header banner */
    fill_rect(c, 0, 0, c->w, 46, T.window_bg);
    hline(c, 0, 46, c->w, T.face_dark);
    draw_icon(c, ICON_CP_SOUND, 32, 12, 7);
    draw_text(c, FONT_LARGE_BOLD, 54, 6, "Text to Speech", T.text);
    draw_text_ellipsis(c, FONT_SMALL, 54, 26, c->w - 66, "Type a message to hear it read aloud, or save spoken audio as a WAV file.", T.gray_text);

    int pad = 14, cw = c->w - pad * 2;
    int y = 56;
    draw_text(c, FONT_UI_BOLD, pad, y, "Text to speak:", T.text);
    y += 18;
    if (ui_textbox(w, R(pad, y, cw, 24), m->text, sizeof m->text)) sp_speak(m);
    y += 30;

    /* Quick preset buttons */
    int bx = pad;
    if (ui_button(w, R(bx, y, 78, 22), "Welcome")) {
        strlcpy(m->text, "Welcome to THE WRLD OS. Text to speech is ready.", sizeof m->text);
        sp_update_phonemes(m);
    }
    bx += 84;
    if (ui_button(w, R(bx, y, 88, 22), "Time & Date")) sp_fill_time(m);
    bx += 94;
    if (ui_button(w, R(bx, y, 102, 22), "System Status")) sp_fill_status(m);
    bx += 108;
    if (ui_button(w, R(bx, y, 60, 22), "Clear")) { m->text[0] = 0; sp_update_phonemes(m); }
    y += 32;

    /* Voice & sliders group */
    draw_group(c, R(pad, y, cw, 146), "Voice settings");
    int gy = y + 22;
    const char *voices[TTS_VOICE_COUNT];
    for (int i = 0; i < TTS_VOICE_COUNT; i++) voices[i] = tts_voice_name(i);
    draw_text(c, FONT_UI, pad + 12, gy + 4, "Voice:", T.text);
    int v0 = tts_settings.voice;
    ui_dropdown(w, R(pad + 86, gy, MIN(240, cw - 104), 22), voices, TTS_VOICE_COUNT, &tts_settings.voice);
    if (v0 != tts_settings.voice) settings_save();
    gy += 32;

    char vb[24];
    int sx = pad + 86, sw = cw - 156;
    bool ch = false;
    draw_text(c, FONT_UI, pad + 12, gy + 4, "Speed:", T.text);
    ch |= ui_slider(w, R(sx, gy, sw, 22), &tts_settings.rate, 50, 200);
    snprintf(vb, sizeof vb, "%d%%", tts_settings.rate);
    draw_text(c, FONT_UI, sx + sw + 10, gy + 4, vb, T.text);
    gy += 30;

    draw_text(c, FONT_UI, pad + 12, gy + 4, "Pitch:", T.text);
    ch |= ui_slider(w, R(sx, gy, sw, 22), &tts_settings.pitch, 50, 200);
    snprintf(vb, sizeof vb, "%d%%", tts_settings.pitch);
    draw_text(c, FONT_UI, sx + sw + 10, gy + 4, vb, T.text);
    gy += 30;

    draw_text(c, FONT_UI, pad + 12, gy + 4, "Volume:", T.text);
    ch |= ui_slider(w, R(sx, gy, sw, 22), &tts_settings.volume, 0, 100);
    snprintf(vb, sizeof vb, "%d%%", tts_settings.volume);
    draw_text(c, FONT_UI, sx + sw + 10, gy + 4, vb, T.text);
    if (ch) settings_save();
    y += 156;

    /* Narrator toggle */
    bool nar = tts_narrator;
    if (ui_checkbox(w, pad, y, "Narrator: read active window titles aloud", &nar) && nar != tts_narrator) {
        tts_narrator = nar;
        settings_save();
        if (tts_narrator) tts_speak("Narrator enabled.", &tts_settings);
    }
    y += 28;

    /* Action buttons */
    bool talking = tts_speaking();
    if (ui_button_ex(w, R(pad, y, 92, 26), talking ? "Speaking..." : "Speak", true, true)) sp_speak(m);
    if (ui_button_ex(w, R(pad + 100, y, 76, 26), "Stop", talking, false)) {
        tts_stop(); m->was_speaking = false; strlcpy(m->status, "Stopped.", sizeof m->status);
    }
    if (ui_button(w, R(pad + 184, y, 108, 26), "Save WAV...")) {
        if (!m->text[0]) strlcpy(m->status, "Type something before saving.", sizeof m->status);
        else file_dialog("Save Spoken Audio", USER_DOCS "\\speech.wav", true, "wav", sp_save_cb, w);
    }
    y += 36;

    /* Phoneme preview */
    draw_text(c, FONT_SMALL, pad, y, "Phonemes:", T.gray_text);
    draw_text_ellipsis(c, FONT_SMALL, pad + 64, y, cw - 64, m->phonemes[0] ? m->phonemes : "(none)", T.text);

    /* Status bar */
    int sy = c->h - 22;
    hline(c, 0, sy, c->w, T.face_dark);
    fill_rect(c, 0, sy + 1, c->w, 21, T.face);
    draw_text_ellipsis(c, FONT_SMALL, 8, sy + 5, c->w - 16, m->status, T.text);
}

static void sp_key(window_t *w, key_event_t *e) {
    if (!e->pressed) return;
    speech_t *m = w->data;
    if (e->key == KEY_ESC && tts_speaking()) { tts_stop(); m->was_speaking = false; strlcpy(m->status, "Stopped.", sizeof m->status); w->dirty = true; }
    else if ((e->mods & MOD_CTRL) && e->key == KEY_ENTER) { sp_speak(m); w->dirty = true; }
}

static void sp_destroy(window_t *w) {
    kfree(w->data);
    if (sp_win == w) sp_win = NULL;
}

void speech_open(const char *arg) {
    if (sp_win && wm_alive(sp_win)) {
        wm_focus(sp_win);
        if (arg && *arg) {
            speech_t *m = sp_win->data;
            strlcpy(m->text, arg, sizeof m->text);
            sp_update_phonemes(m);
            sp_speak(m);
            sp_win->dirty = true;
        }
        return;
    }
    window_t *w = wm_create("Text to Speech", -1, -1, 470, 392, WF_RESIZABLE);
    if (!w) return;
    speech_t *m = kzalloc(sizeof *m);
    if (!m) { wm_destroy(w); return; }
    if (arg && *arg) {
        vnode_t *n = vfs_resolve(arg, NULL);
        if (n && !n->dir && n->size) {
            uint32_t len = 0; char *raw = (char *)vfs_read_file(arg, &len);
            if (raw) {
                uint32_t take = MIN(len, (uint32_t)sizeof m->text - 1);
                memcpy(m->text, raw, take); m->text[take] = 0;
                kfree(raw);
            }
        } else {
            strlcpy(m->text, arg, sizeof m->text);
        }
    } else {
        strlcpy(m->text, "Welcome to THE WRLD OS. Text to speech is ready.", sizeof m->text);
    }
    sp_update_phonemes(m);
    strlcpy(m->status, audio_present() ? "Ready. Click Speak or press Enter." : "No sound device detected; Save WAV is available.", sizeof m->status);
    w->data = m; w->paint = sp_paint; w->key = sp_key; w->destroy = sp_destroy;
    w->icon = ICON_CP_SOUND;
    w->min_w = 420; w->min_h = 370;
    wm_set_timer(w, 120, sp_tick);
    sp_win = w;
}
