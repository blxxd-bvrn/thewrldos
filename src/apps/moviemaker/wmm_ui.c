/* WRLD Movie Maker: the native Luna/dark-mode application. The project model and
 * renderer live in wmm_proj.c and wmm_fx.c; this file is the media bin, preview,
 * multitrack timeline, guided tour and editing/export dialogs. */
#include "wmm.h"

void file_dialog(const char *title, const char *initial, bool save, const char *ext, void (*cb)(void *, const char *), void *ctx);

#define APP_TITLE "WRLD Movie Maker"
#define TOUR_MARK "C:\\WRLD\\moviemaker-tour.txt"
#define PROJECT_EXT ".wmm"

enum { PANE_MEDIA, PANE_FX, PANE_TRANSITIONS, PANE_GENERATORS, PANE_TITLES, PANE_COUNT };
enum { DLG_TEXT, DLG_PANCROP, DLG_FX, DLG_EXPORT, DLG_DUB, DLG_RECORD };
enum {
    MM_NEW = 1, MM_OPEN, MM_SAVE, MM_SAVEAS, MM_IMPORT, MM_EXPORT, MM_EXIT,
    MM_SPLIT, MM_DELETE, MM_SEPARATE, MM_ADD_VIDEO, MM_ADD_AUDIO,
    MM_PLAY, MM_STOP, MM_ZOOM_IN, MM_ZOOM_OUT,
    MM_TEXT, MM_PANCROP, MM_FX, MM_DUB, MM_RECORD, MM_TOUR, MM_ABOUT
};

typedef struct wmm_app wmm_app_t;
typedef struct {
    wmm_app_t *app;
    int kind, sel, scroll, fx_kind, fx_sel, tpl;
    wmm_text_t text;
    int x, y, zoom, rot, export_fmt, sensitivity;
    char transcript[256];
} dlg_t;

struct wmm_app {
    window_t *win;
    wmm_proj_t proj;
    canvas_t *preview;
    window_t *dialog;
    int pane, pane_sel, pane_scroll;
    int selected_clip, selected_asset;
    int playhead_ms, playing;
    uint32_t play_tick;
    int play_from_ms, audio_ms, stream;
    int scroll_ms, track_scroll, pixels_sec;
    int drag_ti, drag_ci, drag_mode, grab_ms;
    bool modified, frame_dirty, closing;
    int tour, export_fmt, pending_action;
    char status[180];
};

static void app_title(wmm_app_t *a) {
    char s[160];
    snprintf(s, sizeof s, "%s%s - " APP_TITLE, a->modified ? "*" : "", a->proj.name[0] ? a->proj.name : "Untitled");
    wm_set_title(a->win, s);
}
static void changed(wmm_app_t *a) { a->modified = true; a->frame_dirty = true; a->win->dirty = true; app_title(a); }
static void status(wmm_app_t *a, const char *s) { strlcpy(a->status, s, sizeof a->status); a->win->dirty = true; }
static wmm_clip_t *selected(wmm_app_t *a) { return wmm_clip_find(&a->proj, a->selected_clip, NULL, NULL); }
static int selected_track(wmm_app_t *a) { int ti = -1; wmm_clip_find(&a->proj, a->selected_clip, &ti, NULL); return ti; }
static void select_clip(wmm_app_t *a, wmm_clip_t *c) { a->selected_clip = c ? c->id : 0; a->win->dirty = true; }
static void time_text(char *out, int cap, int ms) {
    if (ms < 0) ms = 0;
    snprintf(out, cap, "%02d:%02d:%02d.%03d", ms / 3600000, ms / 60000 % 60, ms / 1000 % 60, ms % 1000);
}
static void stop_playback(wmm_app_t *a) {
    a->playing = false;
    if (a->stream >= 0) audio_stream_close(a->stream);
    a->stream = -1;
}
static void start_playback(wmm_app_t *a) {
    int dur = wmm_proj_duration_ms(&a->proj);
    if (dur <= 0) { status(a, "Add a clip before playing the project."); return; }
    if (a->playhead_ms >= dur) a->playhead_ms = 0;
    stop_playback(a);
    a->playing = true;
    a->play_from_ms = a->playhead_ms;
    a->play_tick = timer_ticks();
    a->audio_ms = a->playhead_ms;
    a->stream = audio_stream_open();
    a->frame_dirty = true;
}
static void seek_to(wmm_app_t *a, int ms) {
    bool resume = a->playing;
    stop_playback(a);                    /* discard audio queued from the old position */
    a->playhead_ms = CLAMP(ms, 0, wmm_proj_duration_ms(&a->proj));
    a->audio_ms = a->play_from_ms = a->playhead_ms;
    a->play_tick = timer_ticks();
    a->frame_dirty = true;
    a->win->dirty = true;
    if (resume) start_playback(a);
}
static int first_track(wmm_app_t *a, int kind, bool create) {
    for (int i = 0; i < a->proj.ntracks; i++) if (a->proj.tracks[i].kind == kind) return i;
    return create ? wmm_track_add(&a->proj, kind, kind == WMM_TRACK_VIDEO ? "Video" : "Audio") : -1;
}
static wmm_clip_t *add_clip(wmm_app_t *a, int track_kind, int clip_kind, const char *name, int dur) {
    int ti = selected_track(a);
    if (ti < 0 || ti >= a->proj.ntracks || a->proj.tracks[ti].kind != track_kind || a->proj.tracks[ti].locked)
        ti = first_track(a, track_kind, true);
    if (ti < 0) { status(a, "There is not enough memory for another track."); return NULL; }
    wmm_clip_t *c = wmm_clip_add(&a->proj, ti, clip_kind, name, a->playhead_ms, dur);
    if (c) { select_clip(a, c); changed(a); }
    else status(a, "There is not enough memory for another clip.");
    return c;
}
static void add_asset_to_timeline(wmm_app_t *a, wmm_asset_t *m) {
    if (!m) return;
    int tk = m->kind == WMM_ASSET_AUDIO ? WMM_TRACK_AUDIO : WMM_TRACK_VIDEO;
    wmm_clip_t *c = add_clip(a, tk, WMM_CLIP_MEDIA, m->name, MAX(250, m->duration_ms));
    if (c) { c->asset_id = m->id; status(a, "Clip added. Drag it to move it, or drag an edge to trim it."); }
}
static void add_generator(wmm_app_t *a, int kind) {
    wmm_clip_t *c = add_clip(a, WMM_TRACK_VIDEO, WMM_CLIP_GENERATOR, wmm_gen_names[kind], 6000);
    if (c) { c->gen_kind = kind; c->gen_col1 = RGB(35, 75, 160); c->gen_col2 = RGB(10, 12, 30); c->gen_speed = 350; }
}
static void add_title(wmm_app_t *a, int tpl) {
    wmm_clip_t *c = add_clip(a, WMM_TRACK_VIDEO, WMM_CLIP_TEXT, wmm_tpl_names[tpl], 6000);
    if (!c) return;
    strlcpy(c->text.text, "WRLD Movie Maker", sizeof c->text.text);
    strlcpy(c->text.subtext, "Tell your story", sizeof c->text.subtext);
    c->text.anim = tpl == WMM_TPL_END_CREDITS ? WMM_TANIM_CREDITS : WMM_TANIM_FLY_LEFT;
    wmm_text_apply_template(&c->text, tpl);
}
static void import_one(wmm_app_t *a, const char *path) {
    uint32_t n = 0;
    uint8_t *d = vfs_read_file(path, &n);
    if (!d) { status(a, "The selected file could not be read."); return; }
    char err[160] = "";
    wmm_asset_t *m = wmm_import_memory(&a->proj, path_basename(path), path, d, n, err, sizeof err);
    kfree(d);
    if (!m) { msgbox(APP_TITLE, err[0] ? err : "This media format could not be imported.", MBI_ERROR, MBX_OK, NULL, NULL); return; }
    a->selected_asset = m->id;
    a->modified = true;
    snprintf(a->status, sizeof a->status, "Imported %s. Double-click it in the media bin to add it.", m->name);
    recent_add(path);
    a->win->dirty = true;
}
static void import_cb(void *ctx, const char *path) { wmm_app_t *a = ctx; if (wm_alive(a->win)) import_one(a, path); }
static void new_project(wmm_app_t *a);
static void open_project_cb(void *ctx, const char *path);
static void save_project_cb(void *ctx, const char *path) {
    wmm_app_t *a = ctx;
    if (!wm_alive(a->win)) return;
    uint32_t n = 0;
    char *txt = wmm_proj_serialize(&a->proj, &n);
    if (!txt || !vfs_write_file(path, txt, n)) {
        kfree(txt);
        msgbox(APP_TITLE, "The project could not be saved.", MBI_ERROR, MBX_OK, NULL, NULL);
        return;
    }
    kfree(txt);
    strlcpy(a->proj.path, path, sizeof a->proj.path);
    strlcpy(a->proj.name, path_basename(path), sizeof a->proj.name);
    a->modified = false;
    app_title(a);
    if (a->closing) { wm_destroy(a->win); return; }
    int pending = a->pending_action;
    a->pending_action = 0;
    if (pending == MM_NEW) new_project(a);
    else if (pending == MM_OPEN) file_dialog("Open Movie Maker Project", USER_DOCS, false, PROJECT_EXT, open_project_cb, a);
    else status(a, "Project saved.");
}
static void save_project(wmm_app_t *a, bool ask) {
    if (!ask && a->proj.path[0]) { save_project_cb(a, a->proj.path); return; }
    file_dialog("Save Movie Maker Project", a->proj.path[0] ? a->proj.path : USER_DOCS "\\Untitled.wmm", true, PROJECT_EXT, save_project_cb, a);
}
static void open_project_cb(void *ctx, const char *path) {
    wmm_app_t *a = ctx;
    if (!wm_alive(a->win)) return;
    uint32_t n = 0;
    char *txt = (char *)vfs_read_file(path, &n);
    if (!txt || !wmm_proj_deserialize(&a->proj, txt, n)) {
        kfree(txt);
        msgbox(APP_TITLE, "This is not a valid WRLD Movie Maker project, or it needs more memory.", MBI_ERROR, MBX_OK, NULL, NULL);
        return;
    }
    kfree(txt);
    stop_playback(a);
    a->proj.audio_hz = audio_rate();
    canvas_t *preview = canvas_new(a->proj.width, a->proj.height);
    if (preview) { canvas_free(a->preview); a->preview = preview; }
    strlcpy(a->proj.path, path, sizeof a->proj.path);
    strlcpy(a->proj.name, path_basename(path), sizeof a->proj.name);
    a->selected_clip = a->selected_asset = 0;
    a->modified = false;
    seek_to(a, 0);
    app_title(a);
    status(a, preview ? "Project and embedded media opened." : "Project opened; the preview is using a smaller canvas because memory is low.");
}
static void new_project(wmm_app_t *a) {
    stop_playback(a);
    wmm_proj_reset_default(&a->proj);
    a->selected_clip = a->selected_asset = 0;
    a->playhead_ms = 0;
    a->modified = false;
    a->frame_dirty = true;
    app_title(a);
    status(a, "New project. Import media or choose a generator to begin.");
}
static void split_selected(wmm_app_t *a) {
    int ti, ci;
    wmm_clip_t *c = wmm_clip_find(&a->proj, a->selected_clip, &ti, &ci);
    if (!c) { status(a, "Select a clip to split."); return; }
    if (a->playhead_ms <= c->start_ms || a->playhead_ms >= c->start_ms + c->duration_ms) {
        status(a, "Put the playhead inside the selected clip before splitting."); return;
    }
    if (wmm_clip_split(&a->proj, ti, ci, a->playhead_ms)) changed(a);
}
static void delete_selected(wmm_app_t *a) {
    int ti, ci;
    if (!wmm_clip_find(&a->proj, a->selected_clip, &ti, &ci)) return;
    if (wmm_clip_remove(&a->proj, ti, ci)) { a->selected_clip = 0; changed(a); }
}
static void separate_selected(wmm_app_t *a) {
    int ti, ci, at, ac;
    if (!wmm_clip_find(&a->proj, a->selected_clip, &ti, &ci)) { status(a, "Select a video clip first."); return; }
    if (wmm_clip_separate_audio(&a->proj, ti, ci, &at, &ac)) {
        wmm_track_t *t = &a->proj.tracks[at];
        if (ac >= 0 && ac < t->nclips) a->selected_clip = t->clips[ac].id;
        changed(a);
        status(a, "Audio separated into a linked clip on an audio track.");
    } else status(a, "This clip has no separable audio, or the operation needs more memory.");
}

/* ---------------- export ---------------- */
static void export_progress(int pct, void *ctx) { (void)pct; (void)ctx; task_yield(); }
static void export_cb(void *ctx, const char *path) {
    wmm_app_t *a = ctx;
    if (!wm_alive(a->win)) return;
    uint32_t size = 0;
    uint8_t *data = NULL;
    int fmt = a->export_fmt;
    if (fmt == WMM_EXP_WAV) data = wmm_export_wav(&a->proj, &size);
    else if (fmt == WMM_EXP_AVI) data = wmm_export_avi(&a->proj, a->proj.width, a->proj.height, a->proj.fps, &size, export_progress, NULL);
    else if (fmt == WMM_EXP_GIF) {
        msgbox(APP_TITLE, "Animated GIF encoding is not available in this build. Choose AVI or a PNG frame instead.", MBI_INFO, MBX_OK, NULL, NULL);
        return;
    }
    else if (fmt == WMM_EXP_PNG_FRAME) {
        wmm_render_frame(&a->proj, a->preview->px, a->preview->w, a->preview->h, a->playhead_ms);
        data = image_encode(a->preview, true, &size);
    } else {
        msgbox(APP_TITLE, "This build has no MP4, WMV, MKV, MP3 or Ogg encoder. Choose AVI, WAV or a PNG frame instead.", MBI_INFO, MBX_OK, NULL, NULL);
        return;
    }
    if (!data || !vfs_write_file(path, data, size)) {
        kfree(data);
        msgbox(APP_TITLE, "Export failed. Check the destination and available memory.", MBI_ERROR, MBX_OK, NULL, NULL);
        return;
    }
    kfree(data);
    char msg[420];
    snprintf(msg, sizeof msg, "Exported %s (%u bytes).", path, (unsigned)size);
    msgbox(APP_TITLE, msg, MBI_INFO, MBX_OK, NULL, NULL);
    status(a, "Export finished.");
}
static void begin_export(wmm_app_t *a, int fmt) {
    a->export_fmt = fmt;
    if (wmm_proj_duration_ms(&a->proj) <= 0) { status(a, "Add something to the timeline before exporting."); return; }
    char initial[320];
    snprintf(initial, sizeof initial, "%s\\Movie.%s", USER_DOCS, wmm_exp_exts[fmt]);
    file_dialog("Export Movie", initial, true, wmm_exp_exts[fmt], export_cb, a);
}

/* ---------------- dialogs ---------------- */
static void dialog_close(window_t *w) {
    dlg_t *d = w->data;
    if (d && d->app && d->app->dialog == w) d->app->dialog = NULL;
    kfree(d);
}
static void open_dialog(wmm_app_t *a, int kind) {
    if (a->dialog && wm_alive(a->dialog)) { wm_focus(a->dialog); return; }
    int w = kind == DLG_FX ? 650 : kind == DLG_TEXT ? 620 : 540;
    int h = kind == DLG_FX ? 450 : kind == DLG_TEXT ? 460 : kind == DLG_PANCROP ? 350 : kind == DLG_DUB ? 350 : 300;
    const char *names[] = { "Titles and Text", "Pan / Crop and Keyframes", "Video Effects and Keyframes", "Export Movie", "Transcript-assisted Auto-subtitles", "Capture Test Sources" };
    window_t *win = wm_create(names[kind], -1, -1, w, h, WF_DIALOG | WF_NO_MAX | WF_NO_MIN);
    dlg_t *d = kzalloc(sizeof *d);
    if (!d) { wm_destroy(win); return; }
    d->app = a; d->kind = kind; d->sel = -1; d->fx_sel = -1; d->sensitivity = 500;
    d->text.font_size = 36; d->text.color1 = WHITE; d->text.color2 = HEX(0x80C0FF);
    d->text.outline_col = BLACK; d->text.outline_px = 1; d->text.pos_y = 500; d->text.align = 1;
    d->text.outer_shadow_col = BLACK; d->text.inner_shadow_col = BLACK; d->text.inner_glow_col = WHITE;
    d->text.outer_glow_col = HEX(0x80C0FF); d->text.bg_bar_col = RGBA(0, 0, 0, 160);
    strlcpy(d->text.text, "WRLD Movie Maker", sizeof d->text.text);
    strlcpy(d->text.subtext, "Tell your story", sizeof d->text.subtext);
    wmm_clip_t *c = selected(a);
    if (c) {
        if (c->kind == WMM_CLIP_TEXT) d->text = c->text;
        wmm_pancrop_eval(c, CLAMP(a->playhead_ms - c->start_ms, 0, c->duration_ms), &d->x, &d->y, &d->zoom, &d->rot);
    } else d->zoom = 1000;
    win->data = d; win->owner = a->win; win->paint = NULL;
    a->dialog = win;
}
static void dlg_label(window_t *w, int x, int y, const char *s) { draw_text(w->surf, FONT_UI, x, y, s, T.text); }
static void dlg_text(window_t *w) {
    dlg_t *d = w->data; wmm_app_t *a = d->app; canvas_t *c = w->surf;
    dlg_label(w, 16, 14, "Text:"); ui_textbox(w, R(92, 10, c->w - 108, 23), d->text.text, sizeof d->text.text);
    dlg_label(w, 16, 44, "Subtitle:"); ui_textbox(w, R(92, 40, c->w - 108, 23), d->text.subtext, sizeof d->text.subtext);
    dlg_label(w, 16, 76, "Template:"); ui_dropdown(w, R(92, 72, 230, 23), (const char **)wmm_tpl_names, WMM_TPL_COUNT, &d->tpl);
    if (ui_button(w, R(332, 72, 100, 23), "Apply")) wmm_text_apply_template(&d->text, d->tpl);
    dlg_label(w, 16, 108, "Animation:"); ui_dropdown(w, R(92, 104, 230, 23), (const char **)wmm_tanim_names, WMM_TANIM_COUNT, &d->text.anim);
    dlg_label(w, 16, 140, "Font size:"); ui_slider(w, R(92, 140, 200, 22), &d->text.font_size, 12, 72);
    char num[48]; snprintf(num, sizeof num, "%d px", d->text.font_size); dlg_label(w, 306, 143, num);
    dlg_label(w, 16, 174, "Vertical:"); ui_slider(w, R(92, 174, 200, 22), &d->text.pos_y, 0, 1000);
    const char *align[] = { "Left", "Center", "Right" };
    const char *fills[] = { "Solid", "Vertical gradient", "Horizontal gradient" };
    dlg_label(w, 16, 207, "Alignment:"); ui_dropdown(w, R(92, 202, 150, 23), align, 3, &d->text.align);
    dlg_label(w, 258, 207, "Fill:"); ui_dropdown(w, R(300, 202, 210, 23), fills, 3, &d->text.fill_mode);
    dlg_label(w, 16, 240, "Outline:"); ui_slider(w, R(92, 238, 200, 22), &d->text.outline_px, 0, 6);
    dlg_label(w, 16, 273, "Outer glow:"); ui_slider(w, R(92, 270, 200, 22), &d->text.outer_glow_px, 0, 6);
    dlg_label(w, 16, 305, "Shadow:"); ui_slider(w, R(92, 302, 200, 22), &d->text.outer_shadow_px, 0, 8);
    ui_checkbox(w, 330, 240, "Background bar", &d->text.bg_bar);
    ui_checkbox(w, 330, 266, "Inner shadow", &d->text.inner_shadow);
    ui_checkbox(w, 330, 292, "Inner glow", &d->text.inner_glow);
    draw_text_wrapped(c, FONT_SMALL, 16, 335, c->w - 32, "Colours come from the selected title template. Use another template for a different accessible palette.", T.gray_text, 2);
    if (ui_button_ex(w, R(c->w - 226, c->h - 40, 104, 26), "Add / Apply", true, true)) {
        wmm_clip_t *clip = selected(a);
        if (!clip || clip->kind != WMM_CLIP_TEXT) clip = add_clip(a, WMM_TRACK_VIDEO, WMM_CLIP_TEXT, "Title", 6000);
        if (clip) { clip->text = d->text; changed(a); }
        wm_destroy(w); return;
    }
    if (ui_button(w, R(c->w - 112, c->h - 40, 96, 26), "Close")) { wm_destroy(w); return; }
}
static void dlg_pancrop(window_t *w) {
    dlg_t *d = w->data; wmm_app_t *a = d->app; wmm_clip_t *clip = selected(a);
    if (!clip) { dlg_label(w, 20, 20, "Select a clip on the timeline first."); if (ui_button(w, R(w->surf->w - 112, w->surf->h - 40, 96, 26), "Close")) wm_destroy(w); return; }
    dlg_label(w, 20, 22, "Pan X:"); ui_slider(w, R(110, 18, 280, 23), &d->x, -2000, 2000);
    dlg_label(w, 20, 60, "Pan Y:"); ui_slider(w, R(110, 56, 280, 23), &d->y, -2000, 2000);
    dlg_label(w, 20, 98, "Zoom:"); ui_slider(w, R(110, 94, 280, 23), &d->zoom, 100, 5000);
    dlg_label(w, 20, 136, "Rotation:"); ui_slider(w, R(110, 132, 280, 23), &d->rot, -3600, 3600);
    char s[160];
    snprintf(s, sizeof s, "X %d  Y %d  Zoom %d.%03dx  Rotation %d.%01d degrees", d->x, d->y, d->zoom / 1000, d->zoom % 1000, d->rot / 10, d->rot % 10 < 0 ? -(d->rot % 10) : d->rot % 10);
    dlg_label(w, 20, 170, s);
    int local = CLAMP(a->playhead_ms - clip->start_ms, 0, clip->duration_ms);
    char tm[32]; time_text(tm, sizeof tm, local); dlg_label(w, 20, 198, tm);
    if (ui_button(w, R(20, 226, 140, 26), "Preview values")) { wmm_pancrop_eval(clip, local, &d->x, &d->y, &d->zoom, &d->rot); }
    if (ui_button(w, R(170, 226, 160, 26), "Add keyframe")) {
        if (wmm_clip_add_pc_kf(clip, local, d->x, d->y, d->zoom, d->rot)) changed(a);
    }
    if (ui_button(w, R(340, 226, 150, 26), "Remove latest") && clip->npc_kfs > 0) {
        if (wmm_clip_del_pc_kf(clip, clip->npc_kfs - 1)) changed(a);
    }
    draw_text_wrapped(w->surf, FONT_SMALL, 20, 264, w->surf->w - 40, "Move the playhead, change the values, then add another keyframe. Values interpolate smoothly between keys.", T.gray_text, 2);
    if (ui_button(w, R(w->surf->w - 112, w->surf->h - 40, 96, 26), "Close")) wm_destroy(w);
}
static void dlg_fx(window_t *w) {
    dlg_t *d = w->data; wmm_app_t *a = d->app; canvas_t *c = w->surf; wmm_clip_t *clip = selected(a);
    if (!clip) { dlg_label(w, 20, 20, "Select a clip on the timeline first."); if (ui_button(w, R(c->w - 112, c->h - 40, 96, 26), "Close")) wm_destroy(w); return; }
    dlg_label(w, 16, 14, "Effect chain (applied top to bottom):");
    rect_t lr = R(16, 38, 220, c->h - 100); draw_sunken_box(c, lr, T.window_bg);
    int rowh = 24, vis = (lr.h - 4) / rowh;
    ui_vscroll(w, R(lr.x + lr.w - 18, lr.y + 1, 17, lr.h - 2), &d->scroll, clip->nfx, vis);
    for (int i = d->scroll; i < clip->nfx && i < d->scroll + vis; i++) {
        rect_t r = R(lr.x + 2, lr.y + 2 + (i - d->scroll) * rowh, lr.w - 22, rowh);
        if (ui_click_area(w, r)) d->fx_sel = i;
        if (i == d->fx_sel) fill_rect(c, r.x, r.y, r.w, r.h, T.select);
        draw_text_ellipsis(c, FONT_UI, r.x + 5, r.y + 4, r.w - 10, wmm_fx_names[clip->fx[i].kind], i == d->fx_sel ? T.select_text : T.text);
    }
    dlg_label(w, 252, 42, "Add effect:"); ui_dropdown(w, R(342, 38, c->w - 358, 23), (const char **)wmm_fx_names, WMM_FX_COUNT, &d->fx_kind);
    if (ui_button(w, R(252, 70, 110, 25), "Add")) { if (wmm_clip_add_fx(clip, d->fx_kind)) { d->fx_sel = clip->nfx - 1; changed(a); } }
    if (ui_button(w, R(370, 70, 110, 25), "Remove") && d->fx_sel >= 0 && d->fx_sel < clip->nfx) {
        if (wmm_clip_del_fx(clip, d->fx_sel)) { d->fx_sel = -1; changed(a); }
    }
    if (d->fx_sel >= 0 && d->fx_sel < clip->nfx) {
        wmm_fx_inst_t *fx = &clip->fx[d->fx_sel];
        if (ui_checkbox(w, 252, 110, "Enabled", &fx->enabled)) changed(a);
        const char *n1 = wmm_fx_p1_names[fx->kind], *n2 = wmm_fx_p2_names[fx->kind], *n3 = wmm_fx_p3_names[fx->kind];
        if (n1 && *n1) { dlg_label(w, 252, 148, n1); if (ui_slider(w, R(360, 144, c->w - 378, 22), &fx->p1, -1000, 1000)) changed(a); }
        if (n2 && *n2) { dlg_label(w, 252, 184, n2); if (ui_slider(w, R(360, 180, c->w - 378, 22), &fx->p2, -1000, 1000)) changed(a); }
        if (n3 && *n3) { dlg_label(w, 252, 220, n3); if (ui_slider(w, R(360, 216, c->w - 378, 22), &fx->p3, -1000, 1000)) changed(a); }
        int local = CLAMP(a->playhead_ms - clip->start_ms, 0, clip->duration_ms);
        if (ui_button(w, R(252, 260, 160, 26), "Add FX keyframe")) {
            if (wmm_fx_add_kf(fx, local, fx->p1, fx->p2, fx->p3)) changed(a);
        }
        if (ui_button(w, R(422, 260, 150, 26), "Remove latest") && fx->nkfs) if (wmm_fx_del_kf(fx, fx->nkfs - 1)) changed(a);
        draw_text_wrapped(c, FONT_SMALL, 252, 300, c->w - 268, "Effect parameters and keyframes take effect immediately in the preview. Negative parameter ranges are used only by effects that need them.", T.gray_text, 2);
    }
    if (ui_button(w, R(c->w - 112, c->h - 40, 96, 26), "Close")) wm_destroy(w);
}
static void dlg_export(window_t *w) {
    dlg_t *d = w->data; wmm_app_t *a = d->app; canvas_t *c = w->surf;
    dlg_label(w, 20, 22, "Format:"); ui_dropdown(w, R(100, 18, c->w - 120, 24), (const char **)wmm_exp_names, WMM_EXP_COUNT, &d->export_fmt);
    draw_text_wrapped(c, FONT_UI, 20, 62, c->w - 40, "Available now: uncompressed AVI, PCM WAV and the current frame as PNG. Other listed containers need an encoder that WRLD does not currently provide.", T.text, 3);
    draw_text_wrapped(c, FONT_SMALL, 20, 126, c->w - 40, "AVI is best for editing and lossless frames, with PCM sound. WAV exports the stereo audio mix.", T.gray_text, 2);
    if (ui_button_ex(w, R(c->w - 226, c->h - 44, 104, 27), "Export...", true, true)) {
        int fmt = d->export_fmt;
        wm_destroy(w);                    /* the file dialog must be owned by the main window, not this one */
        begin_export(a, fmt);
        return;
    }
    if (ui_button(w, R(c->w - 112, c->h - 44, 96, 27), "Cancel")) { wm_destroy(w); return; }
}
static void dlg_dub(window_t *w) {
    dlg_t *d = w->data; wmm_app_t *a = d->app; canvas_t *c = w->surf;
    draw_text_wrapped(c, FONT_UI, 18, 16, c->w - 36, "Type or paste a transcript. Movie Maker aligns its words with audio energy to create editable text clips; this is transcript-assisted subtitling, not a cloud speech-recognition service.", T.text, 3);
    dlg_label(w, 18, 100, "Transcript:"); ui_textbox(w, R(18, 124, c->w - 36, 25), d->transcript, sizeof d->transcript);
    dlg_label(w, 18, 164, "Sensitivity:"); ui_slider(w, R(110, 160, c->w - 140, 23), &d->sensitivity, 0, 1000);
    if (ui_button_ex(w, R(c->w - 226, c->h - 44, 104, 27), "Create clips", true, true)) {
        char st[160] = "";
        int n = wmm_autodub_run(&a->proj, d->transcript, d->sensitivity, st, sizeof st);
        if (n > 0) { changed(a); status(a, st); wm_destroy(w); return; }
        status(a, st[0] ? st : "No subtitles were created.");
    }
    if (ui_button(w, R(c->w - 112, c->h - 44, 96, 27), "Close")) { wm_destroy(w); return; }
}
static void dlg_record(window_t *w) {
    dlg_t *d = w->data; wmm_app_t *a = d->app; canvas_t *c = w->surf;
    draw_text_wrapped(c, FONT_UI, 20, 20, c->w - 40, "WRLD currently exposes no webcam, DV or microphone capture API. These deterministic test sources let you develop and test camera/voice edits without pretending hardware was recorded.", T.text, 3);
    if (ui_button(w, R(20, 128, 220, 30), "Create camera test clip")) {
        wmm_asset_t *m = wmm_record_synthetic_cam(&a->proj, 640, 360, a->proj.fps, 5000, "Camera test");
        if (m) { add_asset_to_timeline(a, m); wm_destroy(w); return; }
    }
    if (ui_button(w, R(20, 168, 220, 30), "Create voice test clip")) {
        wmm_asset_t *m = wmm_record_synthetic_voice(&a->proj, 5000, "Voice test");
        if (m) { add_asset_to_timeline(a, m); wm_destroy(w); return; }
    }
    if (ui_button(w, R(c->w - 112, c->h - 44, 96, 27), "Close")) { wm_destroy(w); return; }
}
static void dialog_paint(window_t *w) {
    dlg_t *d = w->data;
    if (!d || !wm_alive(d->app->win)) { wm_destroy(w); return; }
    gfx_clear(w->surf, T.face);
    ui_begin(w);
    switch (d->kind) {
    case DLG_TEXT: dlg_text(w); break;
    case DLG_PANCROP: dlg_pancrop(w); break;
    case DLG_FX: dlg_fx(w); break;
    case DLG_EXPORT: dlg_export(w); break;
    case DLG_DUB: dlg_dub(w); break;
    default: dlg_record(w); break;
    }
    if (wm_alive(w)) ui_end(w);
}
static void dialog_destroy(window_t *w) { dialog_close(w); }
static void finish_open_dialog(wmm_app_t *a, int kind) {
    open_dialog(a, kind);
    if (a->dialog) { a->dialog->paint = dialog_paint; a->dialog->destroy = dialog_destroy; a->dialog->icon = ICON_MEDIA_PLAYER; wm_center(a->dialog); }
}

/* ---------------- commands ---------------- */
static void discard_cb(void *ctx, int result) {
    wmm_app_t *a = ctx;
    if (!wm_alive(a->win)) return;
    if (result == IDCANCEL) { a->pending_action = 0; return; }
    if (result == IDYES) { save_project(a, !a->proj.path[0]); return; }
    int action = a->pending_action;
    a->pending_action = 0;
    if (action == MM_NEW) new_project(a);
    else if (action == MM_OPEN) file_dialog("Open Movie Maker Project", USER_DOCS, false, PROJECT_EXT, open_project_cb, a);
}
static void request_project_action(wmm_app_t *a, int action) {
    if (!a->modified) {
        if (action == MM_NEW) new_project(a);
        else file_dialog("Open Movie Maker Project", USER_DOCS, false, PROJECT_EXT, open_project_cb, a);
        return;
    }
    a->pending_action = action;
    msgbox(APP_TITLE, "Save changes to the current project first?", MBI_WARNING, MBX_YESNOCANCEL, discard_cb, a);
}
static void app_cmd(window_t *w, int id) {
    wmm_app_t *a = w->data;
    switch (id) {
    case MM_NEW: request_project_action(a, MM_NEW); break;
    case MM_OPEN: request_project_action(a, MM_OPEN); break;
    case MM_SAVE: save_project(a, false); break;
    case MM_SAVEAS: save_project(a, true); break;
    case MM_IMPORT: file_dialog("Import Media", USER_DOCS, false, NULL, import_cb, a); break;
    case MM_EXPORT: finish_open_dialog(a, DLG_EXPORT); break;
    case MM_EXIT: wm_close(w); return;
    case MM_SPLIT: split_selected(a); break;
    case MM_DELETE: delete_selected(a); break;
    case MM_SEPARATE: separate_selected(a); break;
    case MM_ADD_VIDEO: if (wmm_track_add(&a->proj, WMM_TRACK_VIDEO, "Video") >= 0) changed(a); break;
    case MM_ADD_AUDIO: if (wmm_track_add(&a->proj, WMM_TRACK_AUDIO, "Audio") >= 0) changed(a); break;
    case MM_PLAY: a->playing ? stop_playback(a) : start_playback(a); break;
    case MM_STOP: stop_playback(a); a->playhead_ms = 0; a->frame_dirty = true; break;
    case MM_ZOOM_IN: a->pixels_sec = MIN(800, a->pixels_sec * 2); break;
    case MM_ZOOM_OUT: a->pixels_sec = MAX(10, a->pixels_sec / 2); break;
    case MM_TEXT: finish_open_dialog(a, DLG_TEXT); break;
    case MM_PANCROP: finish_open_dialog(a, DLG_PANCROP); break;
    case MM_FX: finish_open_dialog(a, DLG_FX); break;
    case MM_DUB: finish_open_dialog(a, DLG_DUB); break;
    case MM_RECORD: finish_open_dialog(a, DLG_RECORD); break;
    case MM_TOUR: a->tour = 0; break;
    case MM_ABOUT: msgbox(APP_TITLE, "WRLD Movie Maker\nA native multitrack video and audio editor.\n\nAVI/WAV/PNG export; transcript-assisted subtitles.\nUses the active WRLD visual style and dark mode.", MBI_INFO, MBX_OK, NULL, NULL); break;
    }
    w->dirty = true;
}
static const menu_t app_menus[] = {
    { "File", { { "New\tCtrl+N", MM_NEW, 0 }, { "Open Project...\tCtrl+O", MM_OPEN, 0 }, { "Save Project\tCtrl+S", MM_SAVE, 0 }, { "Save Project As...", MM_SAVEAS, 0 }, { "-", 0, 0 },
                { "Import Media...\tCtrl+I", MM_IMPORT, 0 }, { "Export Movie...\tCtrl+E", MM_EXPORT, 0 }, { "-", 0, 0 }, { "Exit", MM_EXIT, 0 }, { NULL } } },
    { "Edit", { { "Split at Playhead\tS", MM_SPLIT, 0 }, { "Delete Clip\tDel", MM_DELETE, 0 }, { "Separate Audio from Video", MM_SEPARATE, 0 }, { "-", 0, 0 },
                { "Pan / Crop...", MM_PANCROP, 0 }, { "Effects and Keyframes...", MM_FX, 0 }, { NULL } } },
    { "Insert", { { "Import Media...", MM_IMPORT, 0 }, { "Title or Text...", MM_TEXT, 0 }, { "-", 0, 0 }, { "Add Video Track", MM_ADD_VIDEO, 0 }, { "Add Audio Track", MM_ADD_AUDIO, 0 }, { NULL } } },
    { "Play", { { "Play / Pause\tSpace", MM_PLAY, 0 }, { "Stop and Rewind", MM_STOP, 0 }, { "-", 0, 0 }, { "Zoom Timeline In\t+", MM_ZOOM_IN, 0 }, { "Zoom Timeline Out\t-", MM_ZOOM_OUT, 0 }, { NULL } } },
    { "Tools", { { "Transcript-assisted Auto-subtitles...", MM_DUB, 0 }, { "Capture Test Sources...", MM_RECORD, 0 }, { NULL } } },
    { "Help", { { "Guided Tour", MM_TOUR, 0 }, { "About WRLD Movie Maker", MM_ABOUT, 0 }, { NULL } } },
};

/* ---------------- media bin ---------------- */
static void media_row(wmm_app_t *a, wmm_asset_t *m, rect_t r) {
    window_t *w = a->win; canvas_t *c = w->surf;
    bool clicked = ui_click_area(w, r), add = clicked && w->ui.dblclick;
    if (clicked) a->selected_asset = m->id;
    if (m->id == a->selected_asset) fill_rect(c, r.x, r.y, r.w, r.h, T.select);
    uint32_t fg = m->id == a->selected_asset ? T.select_text : T.text;
    if (m->img) blit_scaled_alpha(c, R(r.x + 3, r.y + 3, 48, 36), m->img, 255);
    else draw_icon(c, m->kind == WMM_ASSET_AUDIO ? ICON_MUSIC_FILE : ICON_MEDIA_PLAYER, 32, r.x + 10, r.y + 5);
    draw_text_ellipsis(c, FONT_UI, r.x + 58, r.y + 5, r.w - 64, m->name, fg);
    char info[100];
    snprintf(info, sizeof info, "%s  %d.%03d s", m->kind == WMM_ASSET_AUDIO ? "Audio" : m->kind == WMM_ASSET_VIDEO ? "Video" : "Image", m->duration_ms / 1000, m->duration_ms % 1000);
    draw_text_ellipsis(c, FONT_SMALL, r.x + 58, r.y + 24, r.w - 64, info, fg);
    if (add) add_asset_to_timeline(a, m);
}
static void media_bin_paint(wmm_app_t *a, rect_t area) {
    window_t *w = a->win; canvas_t *c = w->surf;
    const char *tabs[PANE_COUNT] = { "Media", "FX", "Trans.", "Gen.", "Titles" };
    for (int i = 0; i < PANE_COUNT; i++) {
        int tw = MAX(48, text_width(FONT_SMALL, tabs[i]) + 12);
        if (ui_tab(w, R(area.x + i * (area.w / PANE_COUNT), area.y, area.w / PANE_COUNT, 24), tabs[i], a->pane == i)) { a->pane = i; a->pane_scroll = 0; a->pane_sel = -1; }
        (void)tw;
    }
    rect_t body = R(area.x, area.y + 26, area.w, area.h - 56);
    draw_sunken_box(c, body, T.window_bg);
    if (a->pane == PANE_MEDIA) {
        if (ui_button(w, R(body.x + 5, body.y + 5, 92, 24), "Import...")) app_cmd(w, MM_IMPORT);
        if (ui_button(w, R(body.x + 103, body.y + 5, body.w - 110, 24), "Add to timeline")) add_asset_to_timeline(a, wmm_asset_find(&a->proj, a->selected_asset));
        int y = body.y + 36, vis = (body.h - 40) / 46;
        ui_vscroll(w, R(body.x + body.w - 17, y, 16, body.h - 40), &a->pane_scroll, a->proj.nassets, vis);
        rect_t old = canvas_push_clip(c, R(body.x + 1, y, body.w - 19, body.h - 40));
        for (int i = a->pane_scroll; i < a->proj.nassets && i < a->pane_scroll + vis; i++)
            media_row(a, &a->proj.assets[i], R(body.x + 2, y + (i - a->pane_scroll) * 46, body.w - 22, 44));
        c->clip = old;
        if (!a->proj.nassets) draw_text_wrapped(c, FONT_UI, body.x + 12, y + 12, body.w - 42, "Import pictures, audio or MPEG video. You can also drag files onto this window.", T.gray_text, 3);
    } else if (a->pane == PANE_FX) {
        int chosen = ui_list(w, R(body.x + 2, body.y + 2, body.w - 4, body.h - 36), (const char **)wmm_fx_names, WMM_FX_COUNT, &a->pane_sel, &a->pane_scroll);
        if (chosen >= 0) {
            wmm_clip_t *clip = selected(a);
            if (clip && wmm_clip_add_fx(clip, chosen)) changed(a);
        }
        if (ui_button(w, R(body.x + 4, body.y + body.h - 30, body.w - 8, 25), "Edit effect chain...")) app_cmd(w, MM_FX);
    } else if (a->pane == PANE_TRANSITIONS) {
        int chosen = ui_list(w, R(body.x + 2, body.y + 2, body.w - 4, body.h - 4), (const char **)wmm_tr_names, WMM_TR_COUNT, &a->pane_sel, &a->pane_scroll);
        if (chosen > 0) {
            wmm_clip_t *clip = selected(a);
            if (clip) { clip->tr_in = chosen; clip->tr_in_ms = MIN(1000, clip->duration_ms / 2); clip->tr_color = WHITE; changed(a); }
        }
    } else if (a->pane == PANE_GENERATORS) {
        int chosen = ui_list(w, R(body.x + 2, body.y + 2, body.w - 4, body.h - 4), (const char **)wmm_gen_names, WMM_GEN_COUNT, &a->pane_sel, &a->pane_scroll);
        if (chosen >= 0) add_generator(a, chosen);
    } else {
        int chosen = ui_list(w, R(body.x + 2, body.y + 2, body.w - 4, body.h - 36), (const char **)wmm_tpl_names, WMM_TPL_COUNT, &a->pane_sel, &a->pane_scroll);
        if (chosen >= 0) add_title(a, chosen);
        if (ui_button(w, R(body.x + 4, body.y + body.h - 30, body.w - 8, 25), "Text editor...")) app_cmd(w, MM_TEXT);
    }
    draw_text_ellipsis(c, FONT_SMALL, area.x + 3, area.y + area.h - 25, area.w - 6, "Double-click a list item to apply or add it.", T.gray_text);
}

/* ---------------- timeline ---------------- */
static int track_height(const wmm_track_t *t) { return t->kind == WMM_TRACK_VIDEO ? 52 : 44; }
static rect_t timeline_rect(wmm_app_t *a) {
    canvas_t *c = a->win->surf;
    int h = CLAMP(c->h * 34 / 100, 175, 285);
    return R(0, c->h - 24 - h, c->w, h);
}
static int track_y(wmm_app_t *a, int ti) {
    rect_t tr = timeline_rect(a);
    int y = tr.y + 28;
    for (int i = a->track_scroll; i < ti && i < a->proj.ntracks; i++) y += track_height(&a->proj.tracks[i]);
    return y;
}
static int clip_x(wmm_app_t *a, int ms) {
    return 154 + (int)((int64_t)(ms - a->scroll_ms) * a->pixels_sec / 1000);
}
static int clip_time_at(wmm_app_t *a, int x) {
    return a->scroll_ms + (int)((int64_t)(x - 154) * 1000 / a->pixels_sec);
}
static void clip_paint(wmm_app_t *a, wmm_track_t *t, wmm_clip_t *c, int y) {
    window_t *w = a->win; canvas_t *cv = w->surf;
    int x0 = clip_x(a, c->start_ms), x1 = clip_x(a, c->start_ms + c->duration_ms);
    rect_t r = R(x0, y + 3, x1 - x0, track_height(t) - 6);
    if (x1 < 154 || x0 > cv->w || r.w <= 0) return;
    bool sel = c->id == a->selected_clip;
    uint32_t base = t->kind == WMM_TRACK_AUDIO ? (dark_mode ? HEX(0x286858) : HEX(0x80C8B0)) :
                    c->kind == WMM_CLIP_TEXT ? (dark_mode ? HEX(0x765080) : HEX(0xD8B0E0)) :
                    c->kind == WMM_CLIP_GENERATOR ? (dark_mode ? HEX(0x685A28) : HEX(0xE0C878)) :
                    (dark_mode ? HEX(0x355E92) : HEX(0x90B8E8));
    fill_rect(cv, r.x, r.y, r.w, r.h, base);
    draw_rect(cv, r.x, r.y, r.w, r.h, sel ? HEX(0xFFB000) : darken(base, 60));
    if (sel) draw_rect(cv, r.x + 1, r.y + 1, r.w - 2, r.h - 2, WHITE);
    if (r.w > 12) draw_text_ellipsis(cv, FONT_SMALL, r.x + 5, r.y + 5, r.w - 10, c->name, theme_text_on(base));
    if (t->kind == WMM_TRACK_AUDIO || (c->kind == WMM_CLIP_MEDIA && !c->audio_muted)) {
        int mid = r.y + r.h / 2 + 6;
        for (int x = MAX(154, r.x + 2); x < MIN(cv->w, r.x + r.w - 2); x += 3) {
            int amp = 2 + ((x * 17 + c->id * 13) & 7);
            vline(cv, x, mid - amp, amp * 2, darken(base, 80));
        }
    }
    if (c->tr_in && r.w > 8) {
        int tw = MIN(r.w / 2, c->tr_in_ms * a->pixels_sec / 1000);
        gradient_h(cv, r.x + 1, r.y + r.h - 7, tw, 5, HEX(0xFFFFFF), base);
    }
}
static void timeline_paint(wmm_app_t *a, rect_t tr) {
    window_t *w = a->win; canvas_t *c = w->surf;
    fill_rect(c, tr.x, tr.y, tr.w, tr.h, dark_mode ? HEX(0x20242C) : HEX(0xE8EDF5));
    fill_rect(c, 0, tr.y, tr.w, 26, T.face);
    if (ui_button(w, R(4, tr.y + 2, 70, 22), "+ Video")) app_cmd(w, MM_ADD_VIDEO);
    if (ui_button(w, R(78, tr.y + 2, 70, 22), "+ Audio")) app_cmd(w, MM_ADD_AUDIO);
    if (ui_button(w, R(154, tr.y + 2, 58, 22), "Split")) app_cmd(w, MM_SPLIT);
    if (ui_button(w, R(216, tr.y + 2, 60, 22), "Delete")) app_cmd(w, MM_DELETE);
    if (ui_button(w, R(282, tr.y + 2, 78, 22), "Separate")) app_cmd(w, MM_SEPARATE);
    if (ui_button(w, R(tr.w - 100, tr.y + 2, 44, 22), "+")) app_cmd(w, MM_ZOOM_IN);
    if (ui_button(w, R(tr.w - 52, tr.y + 2, 44, 22), "-")) app_cmd(w, MM_ZOOM_OUT);
    int visible_h = tr.h - 30, used = 0, count = 0;
    for (int i = a->track_scroll; i < a->proj.ntracks; i++) {
        int th = track_height(&a->proj.tracks[i]);
        if (used + th > visible_h) break;
        used += th; count++;
    }
    ui_vscroll(w, R(tr.w - 16, tr.y + 28, 15, tr.h - 30), &a->track_scroll, a->proj.ntracks, MAX(1, count));
    int y = tr.y + 28;
    for (int i = a->track_scroll; i < a->proj.ntracks && y < tr.y + tr.h - 2; i++, y += track_height(&a->proj.tracks[i])) {
        wmm_track_t *t = &a->proj.tracks[i]; int th = track_height(t);
        fill_rect(c, 0, y, 153, th - 1, i & 1 ? T.face : mix(T.face, T.window_bg, 35));
        draw_icon(c, t->kind == WMM_TRACK_VIDEO ? ICON_MEDIA_PLAYER : ICON_MUSIC_FILE, 16, 7, y + 7);
        draw_text_ellipsis(c, FONT_UI, 29, y + 6, 110, t->name, T.text);
        draw_text(c, FONT_SMALL, 29, y + 24, t->kind == WMM_TRACK_VIDEO ? "VIDEO" : "AUDIO", T.gray_text);
        if (ui_button(w, R(104, y + 23, 38, 18), t->muted ? "Muted" : "Mute")) { t->muted = !t->muted; changed(a); }
        fill_rect(c, 154, y, c->w - 170, th - 1, i & 1 ? (dark_mode ? HEX(0x252A34) : HEX(0xF4F6FA)) : (dark_mode ? HEX(0x222731) : HEX(0xEAF0F8)));
        rect_t old = canvas_push_clip(c, R(154, y, c->w - 170, th));
        for (int k = 0; k < t->nclips; k++) clip_paint(a, t, &t->clips[k], y);
        c->clip = old;
        hline(c, 0, y + th - 1, c->w, T.face_dark);
    }
    /* ruler and playhead */
    int py = tr.y + 26;
    for (int sec = a->scroll_ms / 1000; ; sec++) {
        int x = clip_x(a, sec * 1000);
        if (x > c->w) break;
        if (x >= 154) { vline(c, x, py, MIN(6, tr.y + tr.h - py), T.gray_text); char b[20]; snprintf(b, sizeof b, "%d:%02d", sec / 60, sec % 60); draw_text(c, FONT_SMALL, x + 3, py + 2, b, T.gray_text); }
        if (sec > a->scroll_ms / 1000 + 10000) break;
    }
    int px = clip_x(a, a->playhead_ms);
    if (px >= 154 && px < c->w - 16) {
        vline(c, px, tr.y + 24, tr.h - 24, HEX(0xE02040));
        fill_rect(c, px - 4, tr.y + 24, 9, 4, HEX(0xE02040));
    }
    if (!a->proj.ntracks) draw_text_centered(c, FONT_UI, R(160, tr.y + 65, c->w - 180, 60), "Import media or choose a generator/title above to create your first clip.", T.gray_text);
}
static void timeline_mouse(wmm_app_t *a, int type, int x, int y) {
    rect_t tr = timeline_rect(a);
    if (type == ME_WHEEL) { a->scroll_ms = MAX(0, a->scroll_ms + a->win->ui.wheel * 1000); return; }
    if (type == ME_DOWN && y >= tr.y + 26 && x >= 154) {
        a->drag_ti = a->drag_ci = -1; a->drag_mode = 0;
        for (int i = a->track_scroll; i < a->proj.ntracks; i++) {
            int ty = track_y(a, i); wmm_track_t *t = &a->proj.tracks[i];
            if (y < ty || y >= ty + track_height(t)) continue;
            for (int k = 0; k < t->nclips; k++) {
                wmm_clip_t *c = &t->clips[k]; int x0 = clip_x(a, c->start_ms), x1 = clip_x(a, c->start_ms + c->duration_ms);
                if (x >= x0 && x <= x1) {
                    a->selected_clip = c->id; a->drag_ti = i; a->drag_ci = k; a->grab_ms = clip_time_at(a, x) - c->start_ms;
                    a->drag_mode = t->locked ? 0 : x - x0 <= 5 ? 2 : x1 - x <= 5 ? 3 : 1;
                    break;
                }
            }
            break;
        }
        if (a->drag_ti < 0) { a->selected_clip = 0; seek_to(a, MAX(0, clip_time_at(a, x))); }
        a->win->dirty = true;
    } else if (type == ME_MOVE && a->drag_ti >= 0 && a->drag_ci >= 0 && a->drag_ti < a->proj.ntracks) {
        wmm_track_t *t = &a->proj.tracks[a->drag_ti];
        if (a->drag_ci >= t->nclips) { a->drag_ti = -1; return; }
        wmm_clip_t *c = &t->clips[a->drag_ci]; int tm = clip_time_at(a, x);
        if (a->drag_mode == 1) c->start_ms = MAX(0, tm - a->grab_ms);
        else if (a->drag_mode == 2) {
            int old_end = c->start_ms + c->duration_ms, ns = CLAMP(tm - a->grab_ms, 0, old_end - 100), delta = ns - c->start_ms;
            c->start_ms = ns; c->duration_ms -= delta; c->trim_in_ms = MAX(0, c->trim_in_ms + delta);
        } else if (a->drag_mode == 3) c->duration_ms = MAX(100, tm - c->start_ms);
        changed(a);
    } else if (type == ME_UP) { a->drag_ti = a->drag_ci = -1; a->drag_mode = 0; }
}

/* ---------------- preview, tour and main window ---------------- */
static void preview_paint(wmm_app_t *a, rect_t r) {
    window_t *w = a->win; canvas_t *c = w->surf;
    fill_rect(c, r.x, r.y, r.w, r.h, BLACK);
    int pw = r.w, ph = pw * a->proj.height / a->proj.width;
    if (ph > r.h - 54) { ph = r.h - 54; pw = ph * a->proj.width / a->proj.height; }
    rect_t pr = R(r.x + (r.w - pw) / 2, r.y + (r.h - 54 - ph) / 2, pw, ph);
    if (a->frame_dirty) {
        wmm_render_frame(&a->proj, a->preview->px, a->preview->w, a->preview->h, a->playhead_ms);
        a->frame_dirty = false;
    }
    blit_scaled_alpha(c, pr, a->preview, 255);
    draw_rect(c, pr.x, pr.y, pr.w, pr.h, T.face_dark);
    if (ui_button(w, R(r.x + 8, r.y + r.h - 42, 70, 28), a->playing ? "Pause" : "Play")) app_cmd(w, MM_PLAY);
    if (ui_button(w, R(r.x + 84, r.y + r.h - 42, 70, 28), "Stop")) app_cmd(w, MM_STOP);
    char now[32], total[32]; time_text(now, sizeof now, a->playhead_ms); time_text(total, sizeof total, wmm_proj_duration_ms(&a->proj));
    char tm[90]; snprintf(tm, sizeof tm, "%s / %s", now, total);
    draw_text(c, FONT_UI, r.x + 166, r.y + r.h - 35, tm, T.text);
    int seek_w = MAX(80, r.w - 180);
    int old = a->playhead_ms, max = MAX(1, wmm_proj_duration_ms(&a->proj));
    if (ui_slider(w, R(r.x + 8, r.y + r.h - 12, seek_w, 10), &a->playhead_ms, 0, max) || old != a->playhead_ms)
        seek_to(a, a->playhead_ms);
}
static const char *tour_title(int s) {
    static const char *const v[] = { "Welcome to WRLD Movie Maker", "1. Your media bin", "2. Preview and playback", "3. The multitrack timeline", "4. Finish your movie" };
    return v[CLAMP(s, 0, 4)];
}
static const char *tour_body(int s) {
    static const char *const v[] = {
        "This short tour shows how to assemble a movie. You can skip it now and reopen it later from Help > Guided Tour.",
        "Import pictures, audio and supported video. Double-click an asset to put it at the playhead. The other tabs add effects, transitions, generated backgrounds and animated titles.",
        "Play and pause with Space. Drag the seek bar to preview any frame. The preview follows the project dimensions and renders through the actual compositor.",
        "Drag clips to move them and drag their edges to trim. Add as many video/audio tracks as memory permits. Split at the playhead, or separate a video's audio for independent editing.",
        "Save the editable .wmm project, then export AVI, WAV or a PNG frame. Effects and Pan/Crop support keyframes. You are ready to make a movie!"
    };
    return v[CLAMP(s, 0, 4)];
}
static void tour_paint(wmm_app_t *a) {
    window_t *w = a->win; canvas_t *c = w->surf;
    blend_rect(c, 0, 0, c->w, c->h, BLACK, 150);
    int tw = MIN(570, c->w - 40), th = MIN(310, c->h - 40), x = (c->w - tw) / 2, y = (c->h - th) / 2;
    gradient_round_rect(c, x, y, tw, th, 8, dark_mode ? HEX(0x28364C) : HEX(0xFFFFFF), dark_mode ? HEX(0x182334) : HEX(0xD8E8FC));
    draw_round_rect(c, x, y, tw, th, 8, T.select);
    draw_icon(c, ICON_MEDIA_PLAYER, 48, x + 22, y + 22);
    draw_text(c, FONT_LARGE_BOLD, x + 84, y + 30, tour_title(a->tour), T.text);
    draw_text_wrapped(c, FONT_UI, x + 24, y + 98, tw - 48, tour_body(a->tour), T.text, 6);
    char step[40]; snprintf(step, sizeof step, "Step %d of 5", a->tour + 1); draw_text(c, FONT_SMALL, x + 24, y + th - 70, step, T.gray_text);
    if (ui_button(w, R(x + 24, y + th - 42, 90, 27), "Skip tour")) a->tour = -1;
    if (a->tour > 0 && ui_button(w, R(x + tw - 250, y + th - 42, 90, 27), "Back")) a->tour--;
    if (ui_button_ex(w, R(x + tw - 142, y + th - 42, 118, 27), a->tour == 4 ? "Start editing" : "Next", true, true)) {
        if (++a->tour > 4) a->tour = -1;
    }
}
static void app_paint(window_t *w) {
    wmm_app_t *a = w->data; canvas_t *c = w->surf;
    gfx_clear(c, T.face);
    ui_begin(w);
    fill_rect(c, 0, 0, c->w, 38, T.face);
    if (ui_button(w, R(5, 6, 72, 26), "Import")) app_cmd(w, MM_IMPORT);
    if (ui_button(w, R(82, 6, 70, 26), "Title")) app_cmd(w, MM_TEXT);
    if (ui_button(w, R(157, 6, 74, 26), "Pan/Crop")) app_cmd(w, MM_PANCROP);
    if (ui_button(w, R(236, 6, 66, 26), "Effects")) app_cmd(w, MM_FX);
    if (ui_button(w, R(307, 6, 70, 26), "Export")) app_cmd(w, MM_EXPORT);
    draw_text_ellipsis(c, FONT_SMALL, 388, 12, c->w - 398, a->status, T.gray_text);
    rect_t tr = timeline_rect(a);
    int pane_w = CLAMP(c->w / 4, 205, 285);
    media_bin_paint(a, R(0, 40, pane_w, tr.y - 42));
    preview_paint(a, R(pane_w + 2, 40, c->w - pane_w - 2, tr.y - 42));
    timeline_paint(a, tr);
    fill_rect(c, 0, c->h - 23, c->w, 23, T.face);
    char info[240];
    wmm_clip_t *sel = selected(a);
    snprintf(info, sizeof info, "%d x %d, %d fps  |  %d tracks  |  %s", a->proj.width, a->proj.height, a->proj.fps, a->proj.ntracks,
             sel ? sel->name : "No clip selected");
    draw_text_ellipsis(c, FONT_SMALL, 7, c->h - 18, c->w - 14, info, T.text);
    if (a->tour >= 0) tour_paint(a);
    ui_end(w);
}
static void app_mouse(window_t *w, int type, int x, int y, int btn) {
    (void)btn;
    wmm_app_t *a = w->data;
    if (a->tour >= 0) return;
    if (pt_in(timeline_rect(a), x, y)) timeline_mouse(a, type, x, y);
}
static void app_key(window_t *w, key_event_t *e) {
    wmm_app_t *a = w->data;
    bool handled = true;
    if (!e->pressed) return;
    if (a->tour >= 0) {
        if (e->key == KEY_ESC) a->tour = -1;
        else if (e->key == KEY_ENTER && ++a->tour > 4) a->tour = -1;
        else if (e->key == KEY_LEFT && a->tour > 0) a->tour--;
        else if (e->key != KEY_RIGHT) return;
        else if (++a->tour > 4) a->tour = -1;
        w->dirty = true;
        e->key = 0; e->ch = 0;             /* do not also activate the focused tour button */
        return;
    }
    if (e->mods & MOD_CTRL) {
        switch (tolower(e->key)) {
        case 'n': app_cmd(w, MM_NEW); break; case 'o': app_cmd(w, MM_OPEN); break;
        case 's': app_cmd(w, MM_SAVE); break; case 'i': app_cmd(w, MM_IMPORT); break;
        case 'e': app_cmd(w, MM_EXPORT); break; default: handled = false; break;
        }
    } else if (e->key == ' ') app_cmd(w, MM_PLAY);
    else if (e->key == 's' || e->key == 'S') app_cmd(w, MM_SPLIT);
    else if (e->key == KEY_DELETE) app_cmd(w, MM_DELETE);
    else if (e->key == '+' || e->key == '=') app_cmd(w, MM_ZOOM_IN);
    else if (e->key == '-') app_cmd(w, MM_ZOOM_OUT);
    else if (e->key == KEY_HOME) seek_to(a, 0);
    else if (e->key == KEY_LEFT || e->key == KEY_RIGHT)
        seek_to(a, a->playhead_ms + (e->key == KEY_LEFT ? -1000 : 1000) / a->proj.fps);
    else handled = false;
    if (handled) {
        e->key = 0; e->ch = 0;             /* WM must not deliver the shortcut to a widget too */
        w->dirty = true;
    }
}
static void app_timer(window_t *w) {
    wmm_app_t *a = w->data;
    if (!a->playing) return;
    uint32_t now = timer_ticks();
    a->playhead_ms = a->play_from_ms + (int)(now - a->play_tick);
    int dur = wmm_proj_duration_ms(&a->proj);
    if (a->playhead_ms >= dur) { a->playhead_ms = dur; stop_playback(a); }
    if (a->stream >= 0) {
        int room = audio_stream_room(a->stream), rate = audio_rate();
        int frames = (int)((int64_t)(a->playhead_ms - a->audio_ms) * rate / 1000);
        if (frames > room) frames = room;
        if (frames > 2048) frames = 2048;
        if (frames > 0) {
            int16_t pcm[2048 * 2];
            wmm_mix_audio(&a->proj, pcm, frames, a->audio_ms);
            int wrote = audio_stream_write(a->stream, pcm, frames);
            a->audio_ms += (int)((int64_t)MAX(0, wrote) * 1000 / rate);
        }
    }
    a->frame_dirty = true;
    w->dirty = true;
}
static void app_destroy(window_t *w) {
    wmm_app_t *a = w->data;
    stop_playback(a);
    if (a->dialog && wm_alive(a->dialog)) wm_destroy(a->dialog);
    canvas_free(a->preview);
    wmm_proj_free(&a->proj);
    kfree(a);
}
static void close_cb(void *ctx, int result) {
    wmm_app_t *a = ctx;
    if (!wm_alive(a->win)) return;
    if (result == IDNO) wm_destroy(a->win);
    else if (result == IDYES) { a->closing = true; save_project(a, !a->proj.path[0]); }
}
static bool app_close(window_t *w) {
    wmm_app_t *a = w->data;
    if (!a->modified) return true;
    msgbox(APP_TITLE, "Save changes to this project before closing?", MBI_WARNING, MBX_YESNOCANCEL, close_cb, a);
    return false;
}
static bool app_drop(window_t *w, int x, int y, const char *paths, bool copy) {
    (void)x; (void)y; (void)copy;
    wmm_app_t *a = w->data;
    const char *p = paths;
    while (*p) {
        const char *e = strchr(p, '\n'); int n = e ? (int)(e - p) : (int)strlen(p);
        char path[400]; snprintf(path, sizeof path, "%.*s", MIN(n, (int)sizeof path - 1), p);
        if (path[0]) import_one(a, path);
        if (!e) break; p = e + 1;
    }
    return true;
}
static void tour_mark_seen(void) { vfs_write_file(TOUR_MARK, "seen=1\n", 7); }

void moviemaker_open(const char *path) {
    wmm_fx_init_tables();
    window_t *w = wm_create("Untitled - " APP_TITLE, -1, -1, 1120, 720, WF_RESIZABLE);
    wmm_app_t *a = kzalloc(sizeof *a);
    canvas_t *preview = canvas_new(640, 360);
    if (!a || !preview) {
        kfree(a); canvas_free(preview); wm_destroy(w);
        msgbox(APP_TITLE, "There is not enough memory to start Movie Maker.", MBI_ERROR, MBX_OK, NULL, NULL);
        return;
    }
    a->win = w; a->preview = preview; a->stream = -1; a->pixels_sec = 100; a->pane_sel = -1;
    a->drag_ti = a->drag_ci = -1; a->frame_dirty = true;
    wmm_proj_init(&a->proj, audio_rate());
    wmm_proj_reset_default(&a->proj);
    a->tour = vfs_resolve(TOUR_MARK, NULL) ? -1 : 0;
    w->data = a; w->icon = ICON_MEDIA_PLAYER; w->min_w = 760; w->min_h = 500;
    w->paint = app_paint; w->mouse = app_mouse; w->key = app_key; w->timer = app_timer;
    w->menu_cmd = app_cmd; w->close = app_close; w->destroy = app_destroy; w->drop = app_drop;
    w->menus = kmalloc(sizeof app_menus); memcpy(w->menus, app_menus, sizeof app_menus); w->nmenus = ARRAY_LEN(app_menus);
    wm_set_timer(w, 33, app_timer);
    rect_t cr = wm_client_rect(w); wm_resize_client(w, cr.w, cr.h);
    if (path && *path) {
        if (str_ends_with_ci(path, PROJECT_EXT)) open_project_cb(a, path); else import_one(a, path);
    }
    if (a->tour >= 0) tour_mark_seen();
}
