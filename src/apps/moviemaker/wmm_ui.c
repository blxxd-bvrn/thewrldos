/* WRLD Movie Maker: native multitrack video & audio editor with a blue
 * Windows XP Luna-inspired theme (preserving full OS Dark Mode support),
 * crisp toolbar/transport icons, Windows Movie Maker-style titles & effects,
 * and comprehensive keyboard shortcuts. */
#include "wmm.h"

void file_dialog(const char *title, const char *initial, bool save, const char *ext, void (*cb)(void *, const char *), void *ctx);

#define APP_TITLE "WRLD Movie Maker"
#define TOUR_MARK "C:\\WRLD\\moviemaker-tour.txt"
#define PROJECT_EXT ".wmm"
#define WMM_HDR_W 166

enum { PANE_MEDIA, PANE_FX, PANE_TRANSITIONS, PANE_GENERATORS, PANE_TITLES, PANE_COUNT };
enum { DLG_TEXT, DLG_PANCROP, DLG_FX, DLG_EXPORT, DLG_DUB, DLG_RECORD, DLG_KEYS };
enum {
    MM_NEW = 1, MM_OPEN, MM_SAVE, MM_SAVEAS, MM_IMPORT, MM_EXPORT, MM_SNAPSHOT, MM_EXIT,
    MM_SPLIT, MM_DUPLICATE, MM_DELETE, MM_SEPARATE, MM_ADD_VIDEO, MM_ADD_AUDIO,
    MM_TRIM_IN, MM_TRIM_OUT, MM_MUTE_TRACK,
    MM_PLAY, MM_STOP, MM_STEP_BACK, MM_STEP_FWD, MM_JUMP_START, MM_JUMP_END,
    MM_PREV_CUT, MM_NEXT_CUT, MM_ZOOM_IN, MM_ZOOM_OUT, MM_ZOOM_FIT,
    MM_TEXT, MM_PANCROP, MM_FX, MM_DUB, MM_RECORD, MM_KEYS, MM_TOUR, MM_ABOUT
};

/* Custom 16x16 crisp vector glyphs drawn directly on canvas_t */
enum {
    G_NONE = 0,
    G_NEW, G_OPEN, G_SAVE, G_IMPORT, G_EXPORT, G_SNAP,
    G_TITLE, G_PANCROP, G_FX, G_TRANS, G_GEN, G_MEDIA,
    G_PLAY, G_PAUSE, G_STOP, G_REWIND, G_END, G_STEP_BACK, G_STEP_FWD,
    G_SPLIT, G_DUP, G_DEL, G_SEPARATE,
    G_VID_TRACK, G_AUD_TRACK, G_ZOOM_IN, G_ZOOM_OUT, G_ZOOM_FIT,
    G_KEYS
};

/* Dynamic Blue XP Luna / Dark Mode palette */
typedef struct {
    uint32_t bg;
    uint32_t tb_top, tb_mid, tb_bot, tb_border, tb_sep;
    uint32_t hdr_top, hdr_bot, hdr_text, hdr_border, hdr_hi;
    uint32_t pane_bg, pane_border;
    uint32_t tab_top, tab_bot, tab_act_top, tab_act_bot, tab_border, tab_accent;
    uint32_t mon_top, mon_bot, mon_frame, mon_hi;
    uint32_t trans_top, trans_bot, trans_border;
    uint32_t lcd_bg, lcd_border, lcd_text;
    uint32_t tl_bar_top, tl_bar_bot, tl_bg, tl_ruler_bg, tl_ruler_line, tl_ruler_text;
    uint32_t tl_hdr_a, tl_hdr_b, tl_lane_a, tl_lane_b, tl_div;
    uint32_t playhead, playhead_hi;
    uint32_t btn_top, btn_bot, btn_hot_top, btn_hot_bot, btn_dn_top, btn_dn_bot;
    uint32_t btn_border, btn_hot_border, btn_text, btn_glyph;
    uint32_t vid_top, vid_bot, aud_top, aud_bot, txt_top, txt_bot, gen_top, gen_bot;
    uint32_t clip_sel_out, clip_sel_in;
    uint32_t status_top, status_bot, status_border, status_cell;
} wmm_pal_t;

static wmm_pal_t wmm_palette(void) {
    wmm_pal_t p;
    if (dark_mode) {
        p.bg             = HEX(0x191D26);
        p.tb_top         = HEX(0x272F3E); p.tb_mid = HEX(0x212835); p.tb_bot = HEX(0x1B212C);
        p.tb_border      = HEX(0x364258); p.tb_sep = HEX(0x3B4760);
        p.hdr_top        = HEX(0x21447A); p.hdr_bot = HEX(0x17325C);
        p.hdr_text       = HEX(0xF0F6FF); p.hdr_border = HEX(0x3764A8); p.hdr_hi = HEX(0x4679C4);
        p.pane_bg        = HEX(0x1E2430); p.pane_border = HEX(0x333E52);
        p.tab_top        = HEX(0x283040); p.tab_bot = HEX(0x1F2634);
        p.tab_act_top    = HEX(0x314566); p.tab_act_bot = HEX(0x23334E);
        p.tab_border     = HEX(0x425270); p.tab_accent = HEX(0x52A8FF);
        p.mon_top        = HEX(0x121722); p.mon_bot = HEX(0x0B0E15);
        p.mon_frame      = HEX(0x394C6E); p.mon_hi = HEX(0x4B6796);
        p.trans_top      = HEX(0x252D3C); p.trans_bot = HEX(0x1B212D); p.trans_border = HEX(0x37435A);
        p.lcd_bg         = HEX(0x0D1420); p.lcd_border = HEX(0x354B6E); p.lcd_text = HEX(0x7CC4FF);
        p.tl_bar_top     = HEX(0x252D3C); p.tl_bar_bot = HEX(0x1C222E);
        p.tl_bg          = HEX(0x171B24); p.tl_ruler_bg = HEX(0x1F2633);
        p.tl_ruler_line  = HEX(0x3C4B66); p.tl_ruler_text = HEX(0xA6B8D4);
        p.tl_hdr_a       = HEX(0x222938); p.tl_hdr_b = HEX(0x1D2330);
        p.tl_lane_a      = HEX(0x1B202B); p.tl_lane_b = HEX(0x1F2532); p.tl_div = HEX(0x2E384A);
        p.playhead       = HEX(0xFF425E); p.playhead_hi = HEX(0xFF94A4);
        p.btn_top        = HEX(0x2E384A); p.btn_bot = HEX(0x232B39);
        p.btn_hot_top    = HEX(0x38527D); p.btn_hot_bot = HEX(0x2A3F63);
        p.btn_dn_top     = HEX(0x203250); p.btn_dn_bot = HEX(0x2A436B);
        p.btn_border     = HEX(0x43516B); p.btn_hot_border = HEX(0x6BA6F0);
        p.btn_text       = HEX(0xE8F0FC); p.btn_glyph = HEX(0x9CC8FF);
        p.vid_top        = HEX(0x3B72B8); p.vid_bot = HEX(0x254E85);
        p.aud_top        = HEX(0x2E8468); p.aud_bot = HEX(0x1D5C48);
        p.txt_top        = HEX(0x7856A8); p.txt_bot = HEX(0x54387C);
        p.gen_top        = HEX(0xA07B32); p.gen_bot = HEX(0x74561E);
        p.clip_sel_out   = HEX(0xFFB424); p.clip_sel_in = HEX(0xFFF6D6);
        p.status_top     = HEX(0x232A38); p.status_bot = HEX(0x1A202B);
        p.status_border  = HEX(0x364258); p.status_cell = HEX(0x181D27);
    } else {
        /* Authentic Windows XP Luna Blue Movie Maker aesthetic */
        p.bg             = HEX(0xD6E4F8);
        p.tb_top         = HEX(0xF1F7FF); p.tb_mid = HEX(0xD8E8FC); p.tb_bot = HEX(0xBDD6F6);
        p.tb_border      = HEX(0x7B9ED4); p.tb_sep = HEX(0x8FAFD9);
        p.hdr_top        = HEX(0x3A7CE8); p.hdr_bot = HEX(0x1E56BE);
        p.hdr_text       = HEX(0xFFFFFF); p.hdr_border = HEX(0x16449E); p.hdr_hi = HEX(0x76AEFF);
        p.pane_bg        = HEX(0xE3EEFC); p.pane_border = HEX(0x7D9FD6);
        p.tab_top        = HEX(0xEEF5FF); p.tab_bot = HEX(0xCEE0F8);
        p.tab_act_top    = HEX(0xFFFFFF); p.tab_act_bot = HEX(0xE8F2FF);
        p.tab_border     = HEX(0x7C9FD4); p.tab_accent = HEX(0xE68B2C);
        p.mon_top        = HEX(0x1A3B74); p.mon_bot = HEX(0x0D1F42);
        p.mon_frame      = HEX(0x5A8AD4); p.mon_hi = HEX(0x88B4F2);
        p.trans_top      = HEX(0xE6F0FD); p.trans_bot = HEX(0xBED5F4); p.trans_border = HEX(0x7A9ED2);
        p.lcd_bg         = HEX(0x0C2248); p.lcd_border = HEX(0x527FC4); p.lcd_text = HEX(0xA6D8FF);
        p.tl_bar_top     = HEX(0xE8F2FD); p.tl_bar_bot = HEX(0xC3D9F6);
        p.tl_bg          = HEX(0xDCE8F8); p.tl_ruler_bg = HEX(0xF3F8FF);
        p.tl_ruler_line  = HEX(0x8EADD8); p.tl_ruler_text = HEX(0x284A7E);
        p.tl_hdr_a       = HEX(0xE5EFFC); p.tl_hdr_b = HEX(0xD7E6FA);
        p.tl_lane_a      = HEX(0xF7FAFF); p.tl_lane_b = HEX(0xEDF4FD); p.tl_div = HEX(0xA8C1E4);
        p.playhead       = HEX(0xDC223E); p.playhead_hi = HEX(0xFF8C9E);
        p.btn_top        = HEX(0xFFFFFF); p.btn_bot = HEX(0xD7E6FA);
        p.btn_hot_top    = HEX(0xFFF6DC); p.btn_hot_bot = HEX(0xC8DFFA);
        p.btn_dn_top     = HEX(0xB8D2F5); p.btn_dn_bot = HEX(0xDFECFD);
        p.btn_border     = HEX(0x7599CE); p.btn_hot_border = HEX(0xE68B2C);
        p.btn_text       = HEX(0x102A54); p.btn_glyph = HEX(0x1A52B4);
        p.vid_top        = HEX(0x6CA9F6); p.vid_bot = HEX(0x3673CB);
        p.aud_top        = HEX(0x62C498); p.aud_bot = HEX(0x338E64);
        p.txt_top        = HEX(0x9486E4); p.txt_bot = HEX(0x6052B4);
        p.gen_top        = HEX(0xF0C460); p.gen_bot = HEX(0xC68E28);
        p.clip_sel_out   = HEX(0xFF9400); p.clip_sel_in = HEX(0xFFFFFF);
        p.status_top     = HEX(0xE4EFFC); p.status_bot = HEX(0xC6DBF6);
        p.status_border  = HEX(0x7C9FD4); p.status_cell = HEX(0xF2F7FF);
    }
    return p;
}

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
    int play_from_ms, stream;
    int64_t audio_frame;
    int scroll_ms, track_scroll, pixels_sec;
    int drag_ti, drag_ci, drag_mode, grab_ms;
    bool modified, frame_dirty, closing;
    int tour, export_fmt, pending_action;
    char status[180];
};

/* ---------------- crisp 16x16 custom vector glyphs ---------------- */
static void wmm_draw_glyph(canvas_t *c, int g, int x, int y, uint32_t col, uint32_t accent) {
    switch (g) {
    case G_NEW:
        fill_rect(c, x + 3, y + 2, 9, 12, WHITE);
        draw_rect(c, x + 3, y + 2, 9, 12, col);
        fill_rect(c, x + 9, y + 2, 3, 3, accent);
        hline(c, x + 5, y + 7, 5, col); hline(c, x + 5, y + 10, 5, col);
        break;
    case G_OPEN:
        fill_rect(c, x + 2, y + 4, 5, 2, accent);
        fill_rect(c, x + 2, y + 6, 12, 8, accent);
        draw_rect(c, x + 2, y + 6, 12, 8, col);
        fill_rect(c, x + 4, y + 8, 10, 5, lighten(accent, 45));
        break;
    case G_SAVE:
        fill_rect(c, x + 2, y + 2, 12, 12, col);
        fill_rect(c, x + 4, y + 2, 7, 5, WHITE);
        fill_rect(c, x + 8, y + 3, 2, 3, col);
        fill_rect(c, x + 4, y + 9, 8, 5, lighten(col, 90));
        hline(c, x + 5, y + 11, 6, col);
        break;
    case G_IMPORT:
        fill_rect(c, x + 2, y + 4, 12, 9, col);
        fill_rect(c, x + 4, y + 6, 8, 5, WHITE);
        for (int k = 0; k < 3; k++) {
            put_pixel(c, x + 3 + k * 4, y + 5, WHITE);
            put_pixel(c, x + 3 + k * 4, y + 11, WHITE);
        }
        /* bright import arrow */
        vline(c, x + 8, y + 1, 6, accent);
        hline(c, x + 6, y + 5, 5, accent);
        hline(c, x + 7, y + 6, 3, accent);
        break;
    case G_EXPORT:
        fill_rect(c, x + 2, y + 3, 11, 10, col);
        fill_rect(c, x + 4, y + 5, 7, 6, WHITE);
        hline(c, x + 7, y + 8, 7, accent);
        vline(c, x + 12, y + 6, 5, accent);
        vline(c, x + 13, y + 7, 3, accent);
        break;
    case G_SNAP:
        fill_rect(c, x + 2, y + 5, 12, 8, col);
        fill_rect(c, x + 5, y + 3, 5, 2, col);
        fill_circle(c, x + 8, y + 9, 3, WHITE);
        fill_circle(c, x + 8, y + 9, 1, accent);
        break;
    case G_TITLE:
        fill_rect(c, x + 2, y + 2, 12, 3, col);
        fill_rect(c, x + 6, y + 5, 4, 9, col);
        hline(c, x + 4, y + 13, 8, accent);
        break;
    case G_PANCROP:
        draw_rect(c, x + 3, y + 3, 10, 10, col);
        fill_rect(c, x + 2, y + 2, 3, 3, accent);
        fill_rect(c, x + 11, y + 2, 3, 3, accent);
        fill_rect(c, x + 2, y + 11, 3, 3, accent);
        fill_rect(c, x + 11, y + 11, 3, 3, accent);
        break;
    case G_FX:
        /* 4-point sparkle star */
        vline(c, x + 8, y + 2, 12, col);
        hline(c, x + 2, y + 8, 12, col);
        draw_line(c, x + 4, y + 4, x + 12, y + 12, accent);
        draw_line(c, x + 12, y + 4, x + 4, y + 12, accent);
        fill_rect(c, x + 6, y + 6, 5, 5, accent);
        fill_rect(c, x + 7, y + 7, 3, 3, WHITE);
        break;
    case G_TRANS:
        /* Classic NLE bowtie transition */
        for (int k = 0; k < 6; k++) {
            vline(c, x + 2 + k, y + 3 + k / 2, 10 - k, col);
            vline(c, x + 13 - k, y + 3 + k / 2, 10 - k, accent);
        }
        break;
    case G_GEN:
        fill_rect(c, x + 2, y + 2, 6, 6, col);
        fill_rect(c, x + 8, y + 2, 6, 6, accent);
        fill_rect(c, x + 2, y + 8, 6, 6, accent);
        fill_rect(c, x + 8, y + 8, 6, 6, col);
        draw_rect(c, x + 2, y + 2, 12, 12, darken(col, 40));
        break;
    case G_MEDIA:
        fill_rect(c, x + 2, y + 2, 12, 12, col);
        fill_rect(c, x + 5, y + 4, 6, 3, WHITE);
        fill_rect(c, x + 5, y + 9, 6, 3, WHITE);
        for (int k = 0; k < 4; k++) {
            put_pixel(c, x + 3, y + 3 + k * 3, WHITE);
            put_pixel(c, x + 12, y + 3 + k * 3, WHITE);
        }
        break;
    case G_PLAY:
        for (int k = 0; k < 7; k++) vline(c, x + 4 + k, y + 2 + k, 12 - k * 2, col);
        break;
    case G_PAUSE:
        fill_rect(c, x + 4, y + 3, 3, 10, col);
        fill_rect(c, x + 9, y + 3, 3, 10, col);
        break;
    case G_STOP:
        fill_rect(c, x + 4, y + 4, 8, 8, col);
        break;
    case G_REWIND:
        fill_rect(c, x + 2, y + 3, 2, 10, col);
        for (int k = 0; k < 5; k++) vline(c, x + 9 - k, y + 3 + k, 10 - k * 2, col);
        for (int k = 0; k < 5; k++) vline(c, x + 14 - k, y + 3 + k, 10 - k * 2, col);
        break;
    case G_END:
        for (int k = 0; k < 5; k++) vline(c, x + 2 + k, y + 3 + k, 10 - k * 2, col);
        for (int k = 0; k < 5; k++) vline(c, x + 7 + k, y + 3 + k, 10 - k * 2, col);
        fill_rect(c, x + 12, y + 3, 2, 10, col);
        break;
    case G_STEP_BACK:
        fill_rect(c, x + 3, y + 3, 2, 10, col);
        for (int k = 0; k < 6; k++) vline(c, x + 12 - k, y + 2 + k, 12 - k * 2, col);
        break;
    case G_STEP_FWD:
        for (int k = 0; k < 6; k++) vline(c, x + 3 + k, y + 2 + k, 12 - k * 2, col);
        fill_rect(c, x + 11, y + 3, 2, 10, col);
        break;
    case G_SPLIT:
        /* Scissors / razor cut */
        draw_circle(c, x + 4, y + 4, 2, col);
        draw_circle(c, x + 4, y + 11, 2, col);
        draw_line(c, x + 6, y + 5, x + 13, y + 11, col);
        draw_line(c, x + 6, y + 10, x + 13, y + 4, col);
        vline(c, x + 8, y + 2, 12, accent);
        break;
    case G_DUP:
        draw_rect(c, x + 2, y + 2, 8, 9, col);
        fill_rect(c, x + 6, y + 5, 8, 9, accent);
        draw_rect(c, x + 6, y + 5, 8, 9, col);
        break;
    case G_DEL:
        hline(c, x + 3, y + 4, 10, col);
        fill_rect(c, x + 6, y + 2, 4, 2, col);
        draw_rect(c, x + 4, y + 5, 8, 9, col);
        vline(c, x + 6, y + 7, 5, accent);
        vline(c, x + 9, y + 7, 5, accent);
        break;
    case G_SEPARATE:
        fill_rect(c, x + 2, y + 2, 12, 5, col);
        hline(c, x + 2, y + 8, 12, accent);
        fill_rect(c, x + 2, y + 10, 12, 4, accent);
        break;
    case G_VID_TRACK:
        fill_rect(c, x + 1, y + 3, 9, 10, col);
        fill_rect(c, x + 3, y + 5, 5, 6, WHITE);
        hline(c, x + 11, y + 8, 5, accent); vline(c, x + 13, y + 6, 5, accent);
        break;
    case G_AUD_TRACK:
        vline(c, x + 2, y + 6, 4, col);
        vline(c, x + 4, y + 4, 8, col);
        vline(c, x + 6, y + 2, 12, col);
        vline(c, x + 8, y + 5, 6, col);
        hline(c, x + 11, y + 8, 5, accent); vline(c, x + 13, y + 6, 5, accent);
        break;
    case G_ZOOM_IN:
        draw_circle(c, x + 6, y + 6, 4, col);
        draw_line(c, x + 9, y + 9, x + 13, y + 13, col);
        hline(c, x + 4, y + 6, 5, accent); vline(c, x + 6, y + 4, 5, accent);
        break;
    case G_ZOOM_OUT:
        draw_circle(c, x + 6, y + 6, 4, col);
        draw_line(c, x + 9, y + 9, x + 13, y + 13, col);
        hline(c, x + 4, y + 6, 5, accent);
        break;
    case G_ZOOM_FIT:
        draw_rect(c, x + 2, y + 3, 12, 10, col);
        hline(c, x + 4, y + 8, 8, accent);
        put_pixel(c, x + 5, y + 7, accent); put_pixel(c, x + 5, y + 9, accent);
        put_pixel(c, x + 10, y + 7, accent); put_pixel(c, x + 10, y + 9, accent);
        break;
    case G_KEYS:
        fill_rect(c, x + 1, y + 4, 14, 8, WHITE);
        draw_rect(c, x + 1, y + 4, 14, 8, col);
        for (int kx = 3; kx <= 12; kx += 3) {
            fill_rect(c, x + kx, y + 6, 2, 2, col);
            fill_rect(c, x + kx, y + 9, 2, 1, accent);
        }
        break;
    default: break;
    }
}

/* XP Luna / Dark Mode glossy icon + label button */
static bool wmm_btn(window_t *w, rect_t r, int glyph, const char *label, bool active, const wmm_pal_t *p) {
    canvas_t *c = w->surf;
    bool hot = ui_hover(w, r);
    bool held = hot && w->ui.down;
    bool clicked = ui_click_area(w, r);
    uint32_t top = held || active ? p->btn_dn_top : hot ? p->btn_hot_top : p->btn_top;
    uint32_t bot = held || active ? p->btn_dn_bot : hot ? p->btn_hot_bot : p->btn_bot;
    uint32_t bdr = active || hot ? p->btn_hot_border : p->btn_border;
    gradient_round_rect(c, r.x, r.y, r.w, r.h, 3, top, bot);
    draw_round_rect(c, r.x, r.y, r.w, r.h, 3, bdr);
    if (!held && !active && r.w > 6) hline(c, r.x + 2, r.y + 1, r.w - 4, mix(top, WHITE, dark_mode ? 30 : 120));
    int o = held ? 1 : 0;
    uint32_t gcol = active ? p->tab_accent : p->btn_glyph;
    uint32_t gacc = p->tab_accent;
    if (glyph && label && *label) {
        int tw = text_width(FONT_SMALL, label);
        int tot = 16 + 4 + tw;
        int sx = r.x + MAX(4, (r.w - tot) / 2) + o;
        int gy = r.y + (r.h - 16) / 2 + o;
        int ty = r.y + (r.h - font_height(FONT_SMALL)) / 2 + o;
        wmm_draw_glyph(c, glyph, sx, gy, gcol, gacc);
        draw_text_ellipsis(c, FONT_SMALL, sx + 19, ty, r.x + r.w - (sx + 22), label, p->btn_text);
    } else if (glyph) {
        wmm_draw_glyph(c, glyph, r.x + (r.w - 16) / 2 + o, r.y + (r.h - 16) / 2 + o, gcol, gacc);
    } else if (label && *label) {
        draw_text_centered(c, FONT_SMALL, R(r.x + o, r.y + o, r.w, r.h), label, p->btn_text);
    }
    return clicked;
}

static void wmm_xp_banner(canvas_t *c, int x, int y, int w, int h, int icon, const char *title, const char *sub, const wmm_pal_t *p) {
    gradient_v(c, x, y, w, h, p->hdr_top, p->hdr_bot);
    hline(c, x, y, w, p->hdr_hi);
    hline(c, x, y + h - 1, w, p->hdr_border);
    int tx = x + 10;
    if (icon >= 0) {
        int isz = h >= 38 ? 32 : 16;
        draw_icon(c, icon, isz, x + 8, y + (h - isz) / 2);
        tx = x + isz + 16;
    }
    if (sub && *sub) {
        draw_text_ellipsis(c, FONT_UI_BOLD, tx, y + 6, w - (tx - x) - 10, title, p->hdr_text);
        draw_text_ellipsis(c, FONT_SMALL, tx, y + 23, w - (tx - x) - 10, sub, mix(p->hdr_text, p->hdr_top, 70));
    } else {
        draw_text_ellipsis(c, FONT_UI_BOLD, tx, y + (h - font_height(FONT_UI_BOLD)) / 2, w - (tx - x) - 10, title, p->hdr_text);
    }
}

/* ---------------- helpers ---------------- */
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
    a->audio_frame = (int64_t)a->playhead_ms * audio_rate() / 1000;
    a->stream = audio_stream_open();
    a->frame_dirty = true;
}
static void seek_to(wmm_app_t *a, int ms) {
    bool resume = a->playing;
    stop_playback(a);
    a->playhead_ms = CLAMP(ms, 0, wmm_proj_duration_ms(&a->proj));
    a->play_from_ms = a->playhead_ms;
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
    if (c) { c->asset_id = m->id; status(a, "Clip added. Drag to move, drag edges to trim, or press S to split."); }
}
static void add_generator(wmm_app_t *a, int kind) {
    wmm_clip_t *c = add_clip(a, WMM_TRACK_VIDEO, WMM_CLIP_GENERATOR, wmm_gen_names[kind], 6000);
    if (c) { c->gen_kind = kind; c->gen_col1 = RGB(28, 84, 184); c->gen_col2 = RGB(8, 18, 44); c->gen_speed = 350; status(a, "Generator clip added."); }
}
static void add_title(wmm_app_t *a, int tpl) {
    wmm_clip_t *c = add_clip(a, WMM_TRACK_VIDEO, WMM_CLIP_TEXT, wmm_tpl_names[tpl], 6000);
    if (!c) return;
    if (tpl == WMM_TPL_WMM_NEWSPAPER) {
        strlcpy(c->text.text, "EXTRA! EXTRA!", sizeof c->text.text);
        strlcpy(c->text.subtext, "The WRLD Daily Chronicle", sizeof c->text.subtext);
    } else if (tpl == WMM_TPL_SPORTS_BANNER) {
        strlcpy(c->text.text, "CHAMPIONSHIP FINAL", sizeof c->text.text);
        strlcpy(c->text.subtext, "HOME 3  -  GUEST 2", sizeof c->text.subtext);
    } else if (tpl == WMM_TPL_END_CREDITS) {
        strlcpy(c->text.text, "Directed & Edited by\nTHE WRLD Studio", sizeof c->text.text);
        strlcpy(c->text.subtext, "Made with WRLD Movie Maker", sizeof c->text.subtext);
    } else if (tpl == WMM_TPL_GALAXY_CRAWL) {
        strlcpy(c->text.text, "EPISODE I\nA NEW JOURNEY", sizeof c->text.text);
        strlcpy(c->text.subtext, "In a studio not so far away...", sizeof c->text.subtext);
    } else if (tpl == WMM_TPL_NEWS_TICKER) {
        strlcpy(c->text.text, "BREAKING NEWS: Welcome to WRLD Movie Maker!", sizeof c->text.text);
        strlcpy(c->text.subtext, "", sizeof c->text.subtext);
    } else if (tpl == WMM_TPL_VHS_TIMESTAMP) {
        strlcpy(c->text.text, "REC  DEC 09 2026", sizeof c->text.text);
        strlcpy(c->text.subtext, "SP  00:01:24", sizeof c->text.subtext);
    } else {
        strlcpy(c->text.text, "WRLD Movie Maker", sizeof c->text.text);
        strlcpy(c->text.subtext, "Tell your story", sizeof c->text.subtext);
    }
    wmm_text_apply_template(&c->text, tpl);
    status(a, "Title added. Press T to customize text, colors and animations.");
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
    snprintf(a->status, sizeof a->status, "Imported %s. Double-click it in Media to add to timeline.", m->name);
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
    /* Keep the project's saved sample rate; don't override with the current hardware rate. */
    canvas_t *preview = canvas_new(a->proj.width, a->proj.height);
    if (preview) { canvas_free(a->preview); a->preview = preview; }
    strlcpy(a->proj.path, path, sizeof a->proj.path);
    strlcpy(a->proj.name, path_basename(path), sizeof a->proj.name);
    a->selected_clip = a->selected_asset = 0;
    a->modified = false;
    seek_to(a, 0);
    app_title(a);
    status(a, preview ? "Project and embedded media opened." : "Project opened; using smaller preview canvas due to low memory.");
}
static void new_project(wmm_app_t *a) {
    stop_playback(a);
    wmm_proj_reset_default(&a->proj);
    a->selected_clip = a->selected_asset = 0;
    a->playhead_ms = 0;
    a->scroll_ms = 0;
    a->modified = false;
    a->frame_dirty = true;
    app_title(a);
    status(a, "New project ready. Press Ctrl+I to import media, or T to add a title.");
}
static void split_selected(wmm_app_t *a) {
    int ti, ci;
    wmm_clip_t *c = wmm_clip_find(&a->proj, a->selected_clip, &ti, &ci);
    if (!c) { status(a, "Select a clip to split (S)."); return; }
    if (a->proj.tracks[ti].locked) { status(a, "Unlock the track before splitting."); return; }
    if (a->playhead_ms <= c->start_ms || a->playhead_ms >= c->start_ms + c->duration_ms) {
        status(a, "Put the playhead inside the selected clip before splitting."); return;
    }
    if (wmm_clip_split(&a->proj, ti, ci, a->playhead_ms)) { changed(a); status(a, "Clip split at playhead."); }
}
static void duplicate_selected(wmm_app_t *a) {
    int ti, ci;
    if (!wmm_clip_find(&a->proj, a->selected_clip, &ti, &ci)) { status(a, "Select a clip to duplicate (Ctrl+D)."); return; }
    if (a->proj.tracks[ti].locked) { status(a, "Unlock the track before duplicating."); return; }
    wmm_clip_t *dup = wmm_clip_duplicate(&a->proj, ti, ci);
    if (dup) { select_clip(a, dup); changed(a); status(a, "Clip duplicated."); }
    else status(a, "Could not duplicate clip.");
}
static void delete_selected(wmm_app_t *a) {
    int ti, ci;
    if (!wmm_clip_find(&a->proj, a->selected_clip, &ti, &ci)) return;
    if (a->proj.tracks[ti].locked) { status(a, "Unlock the track before deleting."); return; }
    if (wmm_clip_remove(&a->proj, ti, ci)) { a->selected_clip = 0; changed(a); status(a, "Clip deleted."); }
}
static void separate_selected(wmm_app_t *a) {
    int ti, ci, at, ac;
    if (!wmm_clip_find(&a->proj, a->selected_clip, &ti, &ci)) { status(a, "Select a video clip first."); return; }
    if (wmm_clip_separate_audio(&a->proj, ti, ci, &at, &ac)) {
        wmm_track_t *t = &a->proj.tracks[at];
        if (ac >= 0 && ac < t->nclips) a->selected_clip = t->clips[ac].id;
        changed(a);
        status(a, "Audio separated onto an audio track.");
    } else status(a, "This clip has no separable audio.");
}
static void trim_selected_to_playhead(wmm_app_t *a, bool trim_start) {
    int ti, ci;
    wmm_clip_t *c = wmm_clip_find(&a->proj, a->selected_clip, &ti, &ci);
    if (!c) { status(a, "Select a clip to trim."); return; }
    if (a->proj.tracks[ti].locked) { status(a, "Track is locked."); return; }
    int end = c->start_ms + c->duration_ms;
    if (trim_start) {
        if (a->playhead_ms <= c->start_ms || a->playhead_ms >= end - 100) {
            status(a, "Place playhead inside clip to trim start ([)."); return;
        }
        int delta = a->playhead_ms - c->start_ms;
        c->start_ms = a->playhead_ms;
        c->duration_ms -= delta;
        c->trim_in_ms += delta;
        changed(a); status(a, "Trimmed clip start to playhead.");
    } else {
        if (a->playhead_ms <= c->start_ms + 100 || a->playhead_ms >= end) {
            status(a, "Place playhead inside clip to trim end (])."); return;
        }
        c->duration_ms = a->playhead_ms - c->start_ms;
        changed(a); status(a, "Trimmed clip end to playhead.");
    }
}
static void jump_cut_point(wmm_app_t *a, int dir) {
    int best = dir > 0 ? wmm_proj_duration_ms(&a->proj) : 0;
    for (int ti = 0; ti < a->proj.ntracks; ti++) {
        wmm_track_t *t = &a->proj.tracks[ti];
        for (int ci = 0; ci < t->nclips; ci++) {
            int pts[2] = { t->clips[ci].start_ms, t->clips[ci].start_ms + t->clips[ci].duration_ms };
            for (int k = 0; k < 2; k++) {
                if (dir > 0 && pts[k] > a->playhead_ms && pts[k] < best) best = pts[k];
                if (dir < 0 && pts[k] < a->playhead_ms && pts[k] > best) best = pts[k];
            }
        }
    }
    seek_to(a, best);
}
static void cycle_selected_clip(wmm_app_t *a, int dir) {
    int total = 0, cur = -1;
    for (int ti = 0; ti < a->proj.ntracks; ti++)
        for (int ci = 0; ci < a->proj.tracks[ti].nclips; ci++) {
            if (a->proj.tracks[ti].clips[ci].id == a->selected_clip) cur = total;
            total++;
        }
    if (!total) return;
    int target = cur < 0 ? 0 : (cur + dir + total) % total;
    int idx = 0;
    for (int ti = 0; ti < a->proj.ntracks; ti++)
        for (int ci = 0; ci < a->proj.tracks[ti].nclips; ci++) {
            if (idx++ == target) { select_clip(a, &a->proj.tracks[ti].clips[ci]); return; }
        }
}
static void zoom_fit_timeline(wmm_app_t *a) {
    int dur = MAX(3000, wmm_proj_duration_ms(&a->proj));
    int avail = MAX(120, a->win->surf->w - WMM_HDR_W - 36);
    a->scroll_ms = 0;
    a->pixels_sec = CLAMP((int)((int64_t)avail * 1000 / dur), 10, 400);
    status(a, "Timeline zoomed to fit project.");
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
    else if (fmt == WMM_EXP_GIF) data = wmm_export_gif(&a->proj, MIN(480, a->proj.width), MIN(270, a->proj.height), MIN(15, a->proj.fps), &size, export_progress, NULL);
    else if (fmt == WMM_EXP_MP4) data = wmm_export_mp4(&a->proj, a->proj.width, a->proj.height, a->proj.fps, &size, export_progress, NULL);
    else if (fmt == WMM_EXP_WMV) {
        msgbox(APP_TITLE, "WMV/ASF export is not available in this build. MP4 (H.264 + PCM), Matroska and uncompressed AVI are available instead.", MBI_INFO, MBX_OK, NULL, NULL);
        return;
    }
    else if (fmt == WMM_EXP_MKV) data = wmm_export_mkv(&a->proj, a->proj.width, a->proj.height, a->proj.fps, &size, export_progress, NULL);
    else if (fmt == WMM_EXP_MP3) data = wmm_export_mp3(&a->proj, &size, export_progress, NULL);
    else if (fmt == WMM_EXP_OGG) data = wmm_export_ogg(&a->proj, &size, export_progress, NULL);
    else if (fmt == WMM_EXP_PNG_FRAME) {
        wmm_render_frame(&a->proj, a->preview->px, a->preview->w, a->preview->h, a->playhead_ms);
        data = image_encode(a->preview, true, &size);
    } else {
        msgbox(APP_TITLE, "The selected export format is not available.", MBI_INFO, MBX_OK, NULL, NULL);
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
    snprintf(initial, sizeof initial, "%s\\%s.%s", USER_DOCS, fmt == WMM_EXP_PNG_FRAME ? "Snapshot" : "Movie", wmm_exp_exts[fmt]);
    file_dialog(fmt == WMM_EXP_PNG_FRAME ? "Save Current Frame (PNG)" : "Export Movie", initial, true, wmm_exp_exts[fmt], export_cb, a);
}

/* ---------------- dialogs ---------------- */
static void dialog_close(window_t *w) {
    dlg_t *d = w->data;
    if (d && d->app && d->app->dialog == w) d->app->dialog = NULL;
    kfree(d);
}
static void dialog_key(window_t *w, key_event_t *e) {
    if (e->pressed && e->key == KEY_ESC) {
        e->key = 0; e->ch = 0;
        wm_destroy(w);
    }
}
static void open_dialog(wmm_app_t *a, int kind) {
    if (a->dialog && wm_alive(a->dialog)) { wm_focus(a->dialog); return; }
    int w = kind == DLG_FX ? 680 : kind == DLG_TEXT ? 650 : kind == DLG_KEYS ? 620 : 550;
    int h = kind == DLG_FX ? 485 : kind == DLG_TEXT ? 515 : kind == DLG_PANCROP ? 395 : kind == DLG_KEYS ? 430 : kind == DLG_DUB ? 380 : 330;
    const char *names[] = {
        "Titles and Credits Studio", "Pan / Crop and Keyframes",
        "Video Effects and Keyframes", "Export Movie",
        "Transcript-assisted Auto-subtitles", "Capture Test Sources",
        "Keyboard Shortcuts"
    };
    window_t *win = wm_create(names[kind], -1, -1, w, h, WF_DIALOG | WF_NO_MAX | WF_NO_MIN);
    dlg_t *d = kzalloc(sizeof *d);
    if (!d) { wm_destroy(win); return; }
    d->app = a; d->kind = kind; d->sel = -1; d->fx_sel = -1; d->sensitivity = 500;
    d->tpl = WMM_TPL_XP_BLUE_CARD;
    strlcpy(d->text.text, "WRLD Movie Maker", sizeof d->text.text);
    strlcpy(d->text.subtext, "Tell your story", sizeof d->text.subtext);
    wmm_text_apply_template(&d->text, d->tpl);
    wmm_clip_t *c = selected(a);
    if (c) {
        if (c->kind == WMM_CLIP_TEXT) d->text = c->text;
        wmm_pancrop_eval(c, CLAMP(a->playhead_ms - c->start_ms, 0, c->duration_ms), &d->x, &d->y, &d->zoom, &d->rot);
        if (c->nfx > 0) d->fx_sel = 0;
    } else d->zoom = 1000;
    win->data = d; win->owner = a->win; win->paint = NULL; win->key = dialog_key;
    a->dialog = win;
}
static void dlg_label(window_t *w, int x, int y, const char *s) { draw_text(w->surf, FONT_UI, x, y, s, T.text); }

static bool dlg_color_swatches(window_t *w, int x, int y, uint32_t *col) {
    static const uint32_t sw[8] = {
        0xFFFFFFFFu, 0xFFFFE048u, 0xFF58B8FFu, 0xFF1452B8u,
        0xFF00F0FFu, 0xFFFF4858u, 0xFF4CE088u, 0xFF141820u
    };
    bool hit = false;
    for (int i = 0; i < 8; i++) {
        rect_t r = R(x + i * 26, y, 22, 20);
        if (ui_click_area(w, r)) { *col = sw[i]; hit = true; }
        fill_rect(w->surf, r.x + 1, r.y + 1, r.w - 2, r.h - 2, sw[i]);
        draw_rect(w->surf, r.x, r.y, r.w, r.h, (*col & 0xFFFFFFu) == (sw[i] & 0xFFFFFFu) ? HEX(0xFF9400) : T.face_dark);
    }
    return hit;
}

static void dlg_text(window_t *w, const wmm_pal_t *p) {
    dlg_t *d = w->data; wmm_app_t *a = d->app; canvas_t *c = w->surf;
    wmm_xp_banner(c, 0, 0, c->w, 44, ICON_WORDPAD, "Titles and Credits Studio", "Windows Movie Maker-style templates, colors and animations", p);
    int y0 = 54;
    dlg_label(w, 16, y0 + 4, "Main Title:"); ui_textbox(w, R(102, y0, c->w - 118, 23), d->text.text, sizeof d->text.text);
    dlg_label(w, 16, y0 + 34, "Subtitle:"); ui_textbox(w, R(102, y0 + 30, c->w - 118, 23), d->text.subtext, sizeof d->text.subtext);
    dlg_label(w, 16, y0 + 66, "Template:"); ui_dropdown(w, R(102, y0 + 62, 250, 23), (const char **)wmm_tpl_names, WMM_TPL_COUNT, &d->tpl);
    if (ui_button(w, R(360, y0 + 62, 118, 23), "Apply Template")) wmm_text_apply_template(&d->text, d->tpl);
    dlg_label(w, 16, y0 + 98, "Animation:"); ui_dropdown(w, R(102, y0 + 94, 250, 23), (const char **)wmm_tanim_names, WMM_TANIM_COUNT, &d->text.anim);
    ui_checkbox(w, 366, y0 + 96, "Bold text", &d->text.bold);
    dlg_label(w, 16, y0 + 130, "Font size:"); ui_slider(w, R(102, y0 + 130, 196, 22), &d->text.font_size, 12, 72);
    char num[48]; snprintf(num, sizeof num, "%d px", d->text.font_size); dlg_label(w, 306, y0 + 132, num);
    dlg_label(w, 366, y0 + 132, "Vertical:"); ui_slider(w, R(432, y0 + 130, c->w - 448, 22), &d->text.pos_y, 0, 1000);
    const char *align[] = { "Left", "Center", "Right" };
    const char *fills[] = { "Solid", "Vertical gradient", "Horizontal gradient" };
    dlg_label(w, 16, y0 + 165, "Alignment:"); ui_dropdown(w, R(102, y0 + 160, 140, 23), align, 3, &d->text.align);
    dlg_label(w, 256, y0 + 165, "Fill:"); ui_dropdown(w, R(296, y0 + 160, 200, 23), fills, 3, &d->text.fill_mode);
    dlg_label(w, 16, y0 + 198, "Outline:"); ui_slider(w, R(102, y0 + 196, 196, 22), &d->text.outline_px, 0, 6);
    dlg_label(w, 16, y0 + 228, "Outer glow:"); ui_slider(w, R(102, y0 + 226, 196, 22), &d->text.outer_glow_px, 0, 6);
    dlg_label(w, 16, y0 + 258, "Shadow:"); ui_slider(w, R(102, y0 + 256, 196, 22), &d->text.outer_shadow_px, 0, 8);
    ui_checkbox(w, 330, y0 + 198, "Background bar / card", &d->text.bg_bar);
    ui_checkbox(w, 330, y0 + 226, "Inner shadow", &d->text.inner_shadow);
    ui_checkbox(w, 330, y0 + 254, "Inner glow", &d->text.inner_glow);
    dlg_label(w, 16, y0 + 294, "Text color:");
    dlg_color_swatches(w, 102, y0 + 290, &d->text.color1);
    dlg_label(w, 330, y0 + 294, "Accent:");
    dlg_color_swatches(w, 388, y0 + 290, &d->text.color2);
    draw_text_wrapped(c, FONT_SMALL, 16, y0 + 328, c->w - 32,
        "Tip: Pick 'XP Movie Maker Classic', 'Front Page Newspaper', 'Sports Scoreboard', or 'Space Crawl' for iconic animated titles.", T.gray_text, 2);
    if (ui_button(w, R(16, c->h - 40, 118, 26), "Live Preview")) {
        wmm_clip_t *clip = selected(a);
        if (!clip || clip->kind != WMM_CLIP_TEXT) clip = add_clip(a, WMM_TRACK_VIDEO, WMM_CLIP_TEXT, wmm_tpl_names[d->tpl], 6000);
        if (clip) { clip->text = d->text; changed(a); }
    }
    if (ui_button_ex(w, R(c->w - 226, c->h - 40, 106, 26), "Add / Apply", true, true)) {
        wmm_clip_t *clip = selected(a);
        if (!clip || clip->kind != WMM_CLIP_TEXT) clip = add_clip(a, WMM_TRACK_VIDEO, WMM_CLIP_TEXT, wmm_tpl_names[d->tpl], 6000);
        if (clip) { clip->text = d->text; changed(a); }
        wm_destroy(w); return;
    }
    if (ui_button(w, R(c->w - 112, c->h - 40, 96, 26), "Close")) { wm_destroy(w); return; }
}

static void dlg_pancrop(window_t *w, const wmm_pal_t *p) {
    dlg_t *d = w->data; wmm_app_t *a = d->app; canvas_t *c = w->surf; wmm_clip_t *clip = selected(a);
    wmm_xp_banner(c, 0, 0, c->w, 44, ICON_CP_DISPLAY, "Pan / Crop and Keyframes", "Animate camera zoom, pan and rotation over time", p);
    if (!clip) {
        dlg_label(w, 20, 66, "Select a clip on the timeline first.");
        if (ui_button(w, R(c->w - 112, c->h - 40, 96, 26), "Close")) wm_destroy(w);
        return;
    }
    int y0 = 60;
    dlg_label(w, 20, y0 + 4, "Pan X:"); ui_slider(w, R(110, y0, 290, 23), &d->x, -2000, 2000);
    dlg_label(w, 20, y0 + 38, "Pan Y:"); ui_slider(w, R(110, y0 + 34, 290, 23), &d->y, -2000, 2000);
    dlg_label(w, 20, y0 + 72, "Zoom:"); ui_slider(w, R(110, y0 + 68, 290, 23), &d->zoom, 100, 5000);
    dlg_label(w, 20, y0 + 106, "Rotation:"); ui_slider(w, R(110, y0 + 102, 290, 23), &d->rot, -3600, 3600);
    if (ui_button(w, R(416, y0 + 34, 110, 25), "Reset Values")) { d->x = 0; d->y = 0; d->zoom = 1000; d->rot = 0; }
    char s[180];
    snprintf(s, sizeof s, "X %d  |  Y %d  |  Zoom %d.%03dx  |  Rot %d.%01d deg  |  %d keys",
             d->x, d->y, d->zoom / 1000, d->zoom % 1000, d->rot / 10, d->rot % 10 < 0 ? -(d->rot % 10) : d->rot % 10, clip->npc_kfs);
    dlg_label(w, 20, y0 + 142, s);
    int local = CLAMP(a->playhead_ms - clip->start_ms, 0, clip->duration_ms);
    char tm[48]; snprintf(tm, sizeof tm, "Clip time: %02d:%02d.%03d", local / 60000, local / 1000 % 60, local % 1000);
    dlg_label(w, 20, y0 + 168, tm);
    if (ui_button(w, R(20, y0 + 198, 138, 26), "Read at Playhead")) wmm_pancrop_eval(clip, local, &d->x, &d->y, &d->zoom, &d->rot);
    if (ui_button_ex(w, R(166, y0 + 198, 160, 26), "Add / Update Keyframe", true, true)) {
        if (wmm_clip_add_pc_kf(clip, local, d->x, d->y, d->zoom, d->rot)) changed(a);
    }
    if (ui_button(w, R(334, y0 + 198, 146, 26), "Remove Latest") && clip->npc_kfs > 0) {
        if (wmm_clip_del_pc_kf(clip, clip->npc_kfs - 1)) changed(a);
    }
    draw_text_wrapped(c, FONT_SMALL, 20, y0 + 236, c->w - 40, "Move the playhead, adjust sliders, then add another keyframe. Values interpolate smoothly between keyframes.", T.gray_text, 2);
    if (ui_button(w, R(c->w - 112, c->h - 40, 96, 26), "Close")) wm_destroy(w);
}

static void dlg_fx(window_t *w, const wmm_pal_t *p) {
    dlg_t *d = w->data; wmm_app_t *a = d->app; canvas_t *c = w->surf; wmm_clip_t *clip = selected(a);
    wmm_xp_banner(c, 0, 0, c->w, 44, ICON_PAINT, "Video Effects and Keyframes", "Stack effects top-to-bottom and animate parameters over time", p);
    if (!clip) {
        dlg_label(w, 20, 66, "Select a clip on the timeline first.");
        if (ui_button(w, R(c->w - 112, c->h - 40, 96, 26), "Close")) wm_destroy(w);
        return;
    }
    int y0 = 54;
    dlg_label(w, 16, y0, "Active effect chain:");
    rect_t lr = R(16, y0 + 22, 224, c->h - y0 - 76); draw_sunken_box(c, lr, T.window_bg);
    int rowh = 24, vis = (lr.h - 4) / rowh;
    ui_vscroll(w, R(lr.x + lr.w - 18, lr.y + 1, 17, lr.h - 2), &d->scroll, clip->nfx, vis);
    for (int i = d->scroll; i < clip->nfx && i < d->scroll + vis; i++) {
        rect_t r = R(lr.x + 2, lr.y + 2 + (i - d->scroll) * rowh, lr.w - 22, rowh);
        if (ui_click_area(w, r)) d->fx_sel = i;
        if (i == d->fx_sel) fill_rect(c, r.x, r.y, r.w, r.h, T.select);
        char lbl[96];
        snprintf(lbl, sizeof lbl, "%s %s", clip->fx[i].enabled ? "[On]" : "[Off]", wmm_fx_names[clip->fx[i].kind]);
        draw_text_ellipsis(c, FONT_UI, r.x + 5, r.y + 4, r.w - 10, lbl, i == d->fx_sel ? T.select_text : T.text);
    }
    dlg_label(w, 256, y0 + 4, "Add effect:"); ui_dropdown(w, R(342, y0, c->w - 358, 23), (const char **)wmm_fx_names, WMM_FX_COUNT, &d->fx_kind);
    if (ui_button(w, R(256, y0 + 32, 92, 25), "Add FX")) {
        if (wmm_clip_add_fx(clip, d->fx_kind)) { d->fx_sel = clip->nfx - 1; changed(a); }
    }
    if (ui_button(w, R(354, y0 + 32, 92, 25), "Remove") && d->fx_sel >= 0 && d->fx_sel < clip->nfx) {
        if (wmm_clip_del_fx(clip, d->fx_sel)) { d->fx_sel = MIN(d->fx_sel, clip->nfx - 1); changed(a); }
    }
    if (d->fx_sel >= 0 && d->fx_sel < clip->nfx) {
        wmm_fx_inst_t *fx = &clip->fx[d->fx_sel];
        if (ui_button(w, R(452, y0 + 32, 114, 25), "Reset Defaults")) {
            wmm_fx_defaults(fx->kind, &fx->p1, &fx->p2, &fx->p3, &fx->color);
            changed(a);
        }
        if (ui_checkbox(w, 256, y0 + 70, "Effect enabled", &fx->enabled)) changed(a);
        const char *n1 = wmm_fx_p1_names[fx->kind], *n2 = wmm_fx_p2_names[fx->kind], *n3 = wmm_fx_p3_names[fx->kind];
        char vbuf[24];
        if (n1 && *n1) {
            dlg_label(w, 256, y0 + 106, n1);
            if (ui_slider(w, R(366, y0 + 102, c->w - 434, 22), &fx->p1, -1000, 1000)) changed(a);
            snprintf(vbuf, sizeof vbuf, "%d", fx->p1); dlg_label(w, c->w - 60, y0 + 106, vbuf);
        }
        if (n2 && *n2) {
            dlg_label(w, 256, y0 + 140, n2);
            if (ui_slider(w, R(366, y0 + 136, c->w - 434, 22), &fx->p2, -1000, 1000)) changed(a);
            snprintf(vbuf, sizeof vbuf, "%d", fx->p2); dlg_label(w, c->w - 60, y0 + 140, vbuf);
        }
        if (n3 && *n3) {
            dlg_label(w, 256, y0 + 174, n3);
            if (ui_slider(w, R(366, y0 + 170, c->w - 434, 22), &fx->p3, -1000, 1000)) changed(a);
            snprintf(vbuf, sizeof vbuf, "%d", fx->p3); dlg_label(w, c->w - 60, y0 + 174, vbuf);
        }
        dlg_label(w, 256, y0 + 212, "Tint / Key:");
        if (dlg_color_swatches(w, 366, y0 + 208, &fx->color)) changed(a);
        int local = CLAMP(a->playhead_ms - clip->start_ms, 0, clip->duration_ms);
        if (ui_button(w, R(256, y0 + 248, 160, 26), "Add FX Keyframe")) {
            if (wmm_fx_add_kf(fx, local, fx->p1, fx->p2, fx->p3)) changed(a);
        }
        if (ui_button(w, R(424, y0 + 248, 146, 26), "Remove Latest") && fx->nkfs) {
            if (wmm_fx_del_kf(fx, fx->nkfs - 1)) changed(a);
        }
        char kinfo[80]; snprintf(kinfo, sizeof kinfo, "Keyframes on this effect: %d (updates live in preview)", fx->nkfs);
        draw_text(c, FONT_SMALL, 256, y0 + 286, kinfo, T.gray_text);
    }
    if (ui_button(w, R(c->w - 112, c->h - 40, 96, 26), "Close")) wm_destroy(w);
}

static void dlg_export(window_t *w, const wmm_pal_t *p) {
    dlg_t *d = w->data; wmm_app_t *a = d->app; canvas_t *c = w->surf;
    wmm_xp_banner(c, 0, 0, c->w, 44, ICON_MEDIA_PLAYER, "Export Movie", "Render your timeline to video, stereo audio or a PNG frame", p);
    dlg_label(w, 20, 66, "Format:"); ui_dropdown(w, R(100, 62, c->w - 120, 24), (const char **)wmm_exp_names, WMM_EXP_COUNT, &d->export_fmt);
    draw_text_wrapped(c, FONT_UI, 20, 104, c->w - 40, "Export H.264/PCM MP4, uncompressed AVI or Matroska, animated GIF, MP3, Ogg Vorbis, PCM WAV, or the current frame as PNG. WMV/ASF is not available.", T.text, 3);
    draw_text_wrapped(c, FONT_SMALL, 20, 166, c->w - 40, "AVI and MKV are lossless but large. MP4 is compressed and convenient to share. MP3 and Ogg export only the stereo audio mix; GIF is silent and uses 256 colours.", T.gray_text, 3);
    if (ui_button_ex(w, R(c->w - 226, c->h - 44, 104, 27), "Export...", true, true)) {
        int fmt = d->export_fmt;
        wm_destroy(w);
        begin_export(a, fmt);
        return;
    }
    if (ui_button(w, R(c->w - 112, c->h - 44, 96, 27), "Cancel")) { wm_destroy(w); return; }
}

static void dlg_dub(window_t *w, const wmm_pal_t *p) {
    dlg_t *d = w->data; wmm_app_t *a = d->app; canvas_t *c = w->surf;
    wmm_xp_banner(c, 0, 0, c->w, 44, ICON_CP_SOUND, "Transcript-assisted Auto-subtitles", "Align transcript phrases with audio energy into editable title clips", p);
    draw_text_wrapped(c, FONT_UI, 18, 56, c->w - 36, "Type or paste a transcript. Movie Maker aligns its words with audio energy to create editable text clips; this is transcript-assisted subtitling, not cloud speech recognition.", T.text, 3);
    dlg_label(w, 18, 134, "Transcript:"); ui_textbox(w, R(18, 158, c->w - 36, 25), d->transcript, sizeof d->transcript);
    dlg_label(w, 18, 198, "Sensitivity:"); ui_slider(w, R(110, 194, c->w - 140, 23), &d->sensitivity, 0, 1000);
    if (ui_button_ex(w, R(c->w - 226, c->h - 44, 104, 27), "Create clips", true, true)) {
        char st[160] = "";
        int n = wmm_autodub_run(&a->proj, d->transcript, d->sensitivity, st, sizeof st);
        if (n > 0) { changed(a); status(a, st); wm_destroy(w); return; }
        status(a, st[0] ? st : "No subtitles were created.");
    }
    if (ui_button(w, R(c->w - 112, c->h - 44, 96, 27), "Close")) { wm_destroy(w); return; }
}

static void dlg_record(window_t *w, const wmm_pal_t *p) {
    dlg_t *d = w->data; wmm_app_t *a = d->app; canvas_t *c = w->surf;
    wmm_xp_banner(c, 0, 0, c->w, 44, ICON_CP_HARDWARE, "Capture Test Sources", "Deterministic camera & voice test clips for editing practice", p);
    draw_text_wrapped(c, FONT_UI, 20, 60, c->w - 40, "WRLD currently exposes no webcam, DV or microphone capture API. These deterministic test sources let you develop and test camera/voice edits without pretending hardware was recorded.", T.text, 3);
    if (ui_button(w, R(20, 158, 224, 30), "Create camera test clip")) {
        wmm_asset_t *m = wmm_record_synthetic_cam(&a->proj, 640, 360, a->proj.fps, 5000, "Camera test");
        if (m) { add_asset_to_timeline(a, m); wm_destroy(w); return; }
    }
    if (ui_button(w, R(20, 198, 224, 30), "Create voice test clip")) {
        wmm_asset_t *m = wmm_record_synthetic_voice(&a->proj, 5000, "Voice test");
        if (m) { add_asset_to_timeline(a, m); wm_destroy(w); return; }
    }
    if (ui_button(w, R(c->w - 112, c->h - 44, 96, 27), "Close")) { wm_destroy(w); return; }
}

static void dlg_keys(window_t *w, const wmm_pal_t *p) {
    canvas_t *c = w->surf;
    wmm_xp_banner(c, 0, 0, c->w, 44, ICON_CP_KEYBOARD, "Keyboard Shortcuts", "Speed up editing in WRLD Movie Maker", p);
    static const char *const left_keys[][2] = {
        { "Space / K",     "Play / Pause" },
        { "Esc",           "Stop playback / Close dialog" },
        { "J / L",         "Jump back / forward 1 sec" },
        { "Left / Right",  "Step back / forward 1 frame" },
        { "Shift+L / R",   "Jump back / forward 1 sec" },
        { "Ctrl+L / R",    "Jump to prev / next clip edge" },
        { "Home / End",    "Rewind to start / Jump to end" },
        { "Ctrl+N / O",    "New / Open project" },
        { "Ctrl+S",        "Save project (Shift: Save As)" },
        { "Ctrl+I / E",    "Import media / Export movie" },
        { "Ctrl+P",        "Save PNG frame snapshot" }
    };
    static const char *const right_keys[][2] = {
        { "S",             "Split clip at playhead" },
        { "Ctrl+D",        "Duplicate selected clip" },
        { "Del / Bksp",    "Delete selected clip" },
        { "U",             "Separate audio from video" },
        { "M",             "Mute selected clip's track" },
        { "[  /  ]",       "Trim clip start / end to playhead" },
        { ",  /  .",       "Nudge clip left / right (+Shift: 0.5s)" },
        { "Up / Down",     "Select previous / next clip" },
        { "T / F / P",     "Titles / Effects / Pan & Crop" },
        { "1 - 5",         "Switch left pane tab" },
        { "+  /  -  /  0", "Zoom in / out / Fit timeline" }
    };
    int y0 = 58, row = 28;
    for (int i = 0; i < (int)ARRAY_LEN(left_keys); i++) {
        int y = y0 + i * row;
        fill_round_rect(c, 16, y, 92, 20, 3, p->status_cell);
        draw_round_rect(c, 16, y, 92, 20, 3, p->pane_border);
        draw_text_centered(c, FONT_SMALL, R(16, y, 92, 20), left_keys[i][0], p->btn_text);
        draw_text(c, FONT_SMALL, 116, y + 3, left_keys[i][1], T.text);

        fill_round_rect(c, 316, y, 92, 20, 3, p->status_cell);
        draw_round_rect(c, 316, y, 92, 20, 3, p->pane_border);
        draw_text_centered(c, FONT_SMALL, R(316, y, 92, 20), right_keys[i][0], p->btn_text);
        draw_text(c, FONT_SMALL, 416, y + 3, right_keys[i][1], T.text);
    }
    if (ui_button_ex(w, R(c->w - 112, c->h - 40, 96, 26), "Close", true, true)) wm_destroy(w);
}

static void dialog_paint(window_t *w) {
    dlg_t *d = w->data;
    if (!d || !wm_alive(d->app->win)) { wm_destroy(w); return; }
    wmm_pal_t p = wmm_palette();
    gfx_clear(w->surf, dark_mode ? T.face : HEX(0xEEF4FC));
    ui_begin(w);
    switch (d->kind) {
    case DLG_TEXT: dlg_text(w, &p); break;
    case DLG_PANCROP: dlg_pancrop(w, &p); break;
    case DLG_FX: dlg_fx(w, &p); break;
    case DLG_EXPORT: dlg_export(w, &p); break;
    case DLG_DUB: dlg_dub(w, &p); break;
    case DLG_KEYS: dlg_keys(w, &p); break;
    default: dlg_record(w, &p); break;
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
    case MM_SNAPSHOT: begin_export(a, WMM_EXP_PNG_FRAME); break;
    case MM_EXIT: wm_close(w); return;
    case MM_SPLIT: split_selected(a); break;
    case MM_DUPLICATE: duplicate_selected(a); break;
    case MM_DELETE: delete_selected(a); break;
    case MM_SEPARATE: separate_selected(a); break;
    case MM_TRIM_IN: trim_selected_to_playhead(a, true); break;
    case MM_TRIM_OUT: trim_selected_to_playhead(a, false); break;
    case MM_MUTE_TRACK: {
        int ti = selected_track(a);
        if (ti < 0 && a->proj.ntracks > 0) ti = 0;
        if (ti >= 0) { a->proj.tracks[ti].muted = !a->proj.tracks[ti].muted; changed(a); status(a, a->proj.tracks[ti].muted ? "Track muted." : "Track unmuted."); }
        break;
    }
    case MM_ADD_VIDEO: if (wmm_track_add(&a->proj, WMM_TRACK_VIDEO, "Video") >= 0) { changed(a); status(a, "Added video track."); } break;
    case MM_ADD_AUDIO: if (wmm_track_add(&a->proj, WMM_TRACK_AUDIO, "Audio") >= 0) { changed(a); status(a, "Added audio track."); } break;
    case MM_PLAY: a->playing ? stop_playback(a) : start_playback(a); break;
    case MM_STOP: stop_playback(a); a->playhead_ms = 0; a->frame_dirty = true; break;
    case MM_STEP_BACK: seek_to(a, a->playhead_ms - 1000 / MAX(1, a->proj.fps)); break;
    case MM_STEP_FWD: seek_to(a, a->playhead_ms + 1000 / MAX(1, a->proj.fps)); break;
    case MM_JUMP_START: seek_to(a, 0); break;
    case MM_JUMP_END: seek_to(a, wmm_proj_duration_ms(&a->proj)); break;
    case MM_PREV_CUT: jump_cut_point(a, -1); break;
    case MM_NEXT_CUT: jump_cut_point(a, 1); break;
    case MM_ZOOM_IN: a->pixels_sec = MIN(800, a->pixels_sec * 2); break;
    case MM_ZOOM_OUT: a->pixels_sec = MAX(10, a->pixels_sec / 2); break;
    case MM_ZOOM_FIT: zoom_fit_timeline(a); break;
    case MM_TEXT: finish_open_dialog(a, DLG_TEXT); break;
    case MM_PANCROP: finish_open_dialog(a, DLG_PANCROP); break;
    case MM_FX: finish_open_dialog(a, DLG_FX); break;
    case MM_DUB: finish_open_dialog(a, DLG_DUB); break;
    case MM_RECORD: finish_open_dialog(a, DLG_RECORD); break;
    case MM_KEYS: finish_open_dialog(a, DLG_KEYS); break;
    case MM_TOUR: a->tour = 0; break;
    case MM_ABOUT: msgbox(APP_TITLE, "WRLD Movie Maker\nA native multitrack video and audio editor.\n\n32 video effects, 25 transitions, 14 title templates & 25 WMM animations.\nAVI/WAV/PNG export; transcript-assisted subtitles.\nBlue XP Luna theme with full Dark Mode support.", MBI_INFO, MBX_OK, NULL, NULL); break;
    }
    w->dirty = true;
}

static const menu_t app_menus[] = {
    { "File", { { "New Project\tCtrl+N", MM_NEW, 0 }, { "Open Project...\tCtrl+O", MM_OPEN, 0 },
                { "Save Project\tCtrl+S", MM_SAVE, 0 }, { "Save Project As...\tCtrl+Shift+S", MM_SAVEAS, 0 }, { "-", 0, 0 },
                { "Import Media...\tCtrl+I", MM_IMPORT, 0 }, { "Export Movie...\tCtrl+E", MM_EXPORT, 0 },
                { "Save Frame Snapshot (PNG)...\tCtrl+P", MM_SNAPSHOT, 0 }, { "-", 0, 0 }, { "Exit", MM_EXIT, 0 }, { NULL } } },
    { "Edit", { { "Split at Playhead\tS", MM_SPLIT, 0 }, { "Duplicate Clip\tCtrl+D", MM_DUPLICATE, 0 },
                { "Delete Clip\tDel", MM_DELETE, 0 }, { "Separate Audio from Video\tU", MM_SEPARATE, 0 }, { "-", 0, 0 },
                { "Trim Start to Playhead\t[", MM_TRIM_IN, 0 }, { "Trim End to Playhead\t]", MM_TRIM_OUT, 0 },
                { "Toggle Track Mute\tM", MM_MUTE_TRACK, 0 }, { "-", 0, 0 },
                { "Pan / Crop...\tP", MM_PANCROP, 0 }, { "Effects and Keyframes...\tF", MM_FX, 0 }, { NULL } } },
    { "Insert", { { "Import Media...\tCtrl+I", MM_IMPORT, 0 }, { "Title or Credits...\tT", MM_TEXT, 0 }, { "-", 0, 0 },
                  { "Add Video Track\tCtrl+Shift+V", MM_ADD_VIDEO, 0 }, { "Add Audio Track\tCtrl+Shift+A", MM_ADD_AUDIO, 0 }, { NULL } } },
    { "Play", { { "Play / Pause\tSpace", MM_PLAY, 0 }, { "Stop and Rewind\tEsc", MM_STOP, 0 },
                { "Step Back 1 Frame\tLeft", MM_STEP_BACK, 0 }, { "Step Forward 1 Frame\tRight", MM_STEP_FWD, 0 },
                { "Previous Cut Point\tCtrl+Left", MM_PREV_CUT, 0 }, { "Next Cut Point\tCtrl+Right", MM_NEXT_CUT, 0 },
                { "Go to Start\tHome", MM_JUMP_START, 0 }, { "Go to End\tEnd", MM_JUMP_END, 0 }, { "-", 0, 0 },
                { "Zoom Timeline In\t+", MM_ZOOM_IN, 0 }, { "Zoom Timeline Out\t-", MM_ZOOM_OUT, 0 },
                { "Fit Project in Timeline\t0", MM_ZOOM_FIT, 0 }, { NULL } } },
    { "Tools", { { "Transcript-assisted Auto-subtitles...", MM_DUB, 0 }, { "Capture Test Sources...", MM_RECORD, 0 }, { NULL } } },
    { "Help", { { "Keyboard Shortcuts...\tF1", MM_KEYS, 0 }, { "Guided Tour", MM_TOUR, 0 }, { "-", 0, 0 },
                { "About WRLD Movie Maker", MM_ABOUT, 0 }, { NULL } } },
};

/* ---------------- left collections & tasks pane ---------------- */
static void media_row(wmm_app_t *a, wmm_asset_t *m, rect_t r, const wmm_pal_t *p) {
    window_t *w = a->win; canvas_t *c = w->surf;
    bool clicked = ui_click_area(w, r), add = clicked && w->ui.dblclick;
    if (clicked) a->selected_asset = m->id;
    bool sel = m->id == a->selected_asset;
    if (sel) fill_round_rect(c, r.x, r.y, r.w, r.h, 3, T.select);
    else if (ui_hover(w, r)) fill_round_rect(c, r.x, r.y, r.w, r.h, 3, mix(T.window_bg, p->pane_bg, 120));
    uint32_t fg = sel ? T.select_text : T.text;
    if (m->img) {
        blit_scaled_alpha(c, R(r.x + 4, r.y + 4, 48, 36), m->img, 255);
        draw_rect(c, r.x + 4, r.y + 4, 48, 36, p->pane_border);
    } else draw_icon(c, m->kind == WMM_ASSET_AUDIO ? ICON_MUSIC_FILE : ICON_MEDIA_PLAYER, 32, r.x + 12, r.y + 6);
    draw_text_ellipsis(c, FONT_UI, r.x + 58, r.y + 6, r.w - 64, m->name, fg);
    char info[100];
    snprintf(info, sizeof info, "%s  %d.%02d s", m->kind == WMM_ASSET_AUDIO ? "Audio" : m->kind == WMM_ASSET_VIDEO ? "Video" : "Image",
             m->duration_ms / 1000, (m->duration_ms % 1000) / 10);
    draw_text_ellipsis(c, FONT_SMALL, r.x + 58, r.y + 24, r.w - 64, info, sel ? fg : T.gray_text);
    if (add) add_asset_to_timeline(a, m);
}

static void media_bin_paint(wmm_app_t *a, rect_t area, const wmm_pal_t *p) {
    window_t *w = a->win; canvas_t *c = w->surf;
    static const char *const titles[PANE_COUNT] = {
        "Collections - Media", "Video Effects (32)", "Video Transitions (25)",
        "Media Generators (9)", "Titles & Credits (14)"
    };
    static const int hdr_icons[PANE_COUNT] = {
        ICON_FOLDER_OPEN, ICON_PAINT, ICON_MEDIA_PLAYER, ICON_IMAGE_FILE, ICON_WORDPAD
    };
    static const char *const tabs[PANE_COUNT] = { "Media", "FX", "Trans", "Gen", "Titles" };
    static const int tab_glyphs[PANE_COUNT] = { G_MEDIA, G_FX, G_TRANS, G_GEN, G_TITLE };

    fill_rect(c, area.x, area.y, area.w, area.h, p->pane_bg);
    draw_rect(c, area.x, area.y, area.w, area.h, p->pane_border);
    wmm_xp_banner(c, area.x + 1, area.y + 1, area.w - 2, 24, hdr_icons[a->pane], titles[a->pane], NULL, p);

    /* XP Luna style tabs with orange/cobalt active top strip & mini-icons */
    int ty = area.y + 27, th = 26, tw = (area.w - 6) / PANE_COUNT;
    for (int i = 0; i < PANE_COUNT; i++) {
        rect_t tr = R(area.x + 3 + i * tw, ty, i == PANE_COUNT - 1 ? area.w - 6 - i * tw : tw - 1, th);
        bool act = a->pane == i;
        bool hot = ui_hover(w, tr);
        if (ui_click_area(w, tr)) { a->pane = i; a->pane_scroll = 0; a->pane_sel = -1; }
        gradient_round_rect(c, tr.x, act ? tr.y : tr.y + 2, tr.w, act ? tr.h + 1 : tr.h - 2, 3,
                            act ? p->tab_act_top : hot ? p->btn_hot_top : p->tab_top,
                            act ? p->tab_act_bot : p->tab_bot);
        draw_round_rect(c, tr.x, act ? tr.y : tr.y + 2, tr.w, act ? tr.h : tr.h - 2, 3, p->tab_border);
        if (act) {
            fill_rect(c, tr.x + 1, tr.y + 1, tr.w - 2, 3, p->tab_accent);
            hline(c, tr.x + 1, tr.y + tr.h - 1, tr.w - 2, T.window_bg);
        }
        if (tr.w >= 54) {
            wmm_draw_glyph(c, tab_glyphs[i], tr.x + 3, tr.y + (act ? 6 : 7), act ? p->btn_glyph : T.gray_text, p->tab_accent);
            draw_text_ellipsis(c, FONT_SMALL, tr.x + 20, tr.y + (act ? 7 : 8), tr.w - 22, tabs[i], act ? p->btn_text : T.text);
        } else {
            draw_text_centered(c, FONT_SMALL, R(tr.x, tr.y + (act ? 2 : 3), tr.w, tr.h - 2), tabs[i], act ? p->btn_text : T.text);
        }
    }

    rect_t body = R(area.x + 3, ty + th - 1, area.w - 6, area.h - (ty + th - area.y) - 22);
    draw_sunken_box(c, body, T.window_bg);

    if (a->pane == PANE_MEDIA) {
        if (wmm_btn(w, R(body.x + 5, body.y + 5, 84, 24), G_IMPORT, "Import", false, p)) app_cmd(w, MM_IMPORT);
        if (wmm_btn(w, R(body.x + 93, body.y + 5, body.w - 98, 24), G_VID_TRACK, "Add Clip", false, p))
            add_asset_to_timeline(a, wmm_asset_find(&a->proj, a->selected_asset));
        int y = body.y + 34, vis = MAX(1, (body.h - 38) / 46);
        ui_vscroll(w, R(body.x + body.w - 17, y, 16, body.h - 38), &a->pane_scroll, a->proj.nassets, vis);
        rect_t old = canvas_push_clip(c, R(body.x + 1, y, body.w - 19, body.h - 38));
        for (int i = a->pane_scroll; i < a->proj.nassets && i < a->pane_scroll + vis; i++)
            media_row(a, &a->proj.assets[i], R(body.x + 2, y + (i - a->pane_scroll) * 46, body.w - 22, 44), p);
        c->clip = old;
        if (!a->proj.nassets) {
            draw_icon(c, ICON_MEDIA_PLAYER, 32, body.x + (body.w - 32) / 2, y + 18);
            draw_text_wrapped(c, FONT_SMALL, body.x + 14, y + 58, body.w - 36,
                              "Import images, WAV audio or MPEG/AVI video, or drop files onto this window.", T.gray_text, 3);
        }
    } else if (a->pane == PANE_FX) {
        int chosen = ui_list(w, R(body.x + 2, body.y + 2, body.w - 4, body.h - 34), (const char **)wmm_fx_names, WMM_FX_COUNT, &a->pane_sel, &a->pane_scroll);
        if (chosen >= 0) {
            wmm_clip_t *clip = selected(a);
            if (clip && wmm_clip_add_fx(clip, chosen)) { changed(a); status(a, "Effect added! Press F to tune parameters."); }
            else if (!clip) status(a, "Select a clip on the timeline before applying an effect.");
        }
        int bw = (body.w - 12) / 2;
        if (wmm_btn(w, R(body.x + 4, body.y + body.h - 28, bw, 24), G_FX, "Apply", false, p) && a->pane_sel >= 0) {
            wmm_clip_t *clip = selected(a);
            if (clip && wmm_clip_add_fx(clip, a->pane_sel)) { changed(a); status(a, "Effect applied to selected clip."); }
            else status(a, "Select a clip on the timeline first.");
        }
        if (wmm_btn(w, R(body.x + 8 + bw, body.y + body.h - 28, body.w - 12 - bw, 24), G_FX, "Chain (F)", false, p)) app_cmd(w, MM_FX);
    } else if (a->pane == PANE_TRANSITIONS) {
        int chosen = ui_list(w, R(body.x + 2, body.y + 2, body.w - 4, body.h - 34), (const char **)wmm_tr_names, WMM_TR_COUNT, &a->pane_sel, &a->pane_scroll);
        if (chosen > 0) {
            wmm_clip_t *clip = selected(a);
            if (clip) { clip->tr_in = chosen; clip->tr_in_ms = MIN(1000, clip->duration_ms / 2); clip->tr_color = WHITE; changed(a); status(a, "Intro transition applied."); }
            else status(a, "Select a clip on the timeline first.");
        }
        int bw = (body.w - 12) / 2;
        if (wmm_btn(w, R(body.x + 4, body.y + body.h - 28, bw, 24), G_TRANS, "Trans In", false, p) && a->pane_sel >= 0) {
            wmm_clip_t *clip = selected(a);
            if (clip) { clip->tr_in = a->pane_sel; clip->tr_in_ms = MIN(1000, clip->duration_ms / 2); clip->tr_color = WHITE; changed(a); status(a, "Intro transition updated."); }
            else status(a, "Select a clip on the timeline first.");
        }
        if (wmm_btn(w, R(body.x + 8 + bw, body.y + body.h - 28, body.w - 12 - bw, 24), G_TRANS, "Trans Out", false, p) && a->pane_sel >= 0) {
            wmm_clip_t *clip = selected(a);
            if (clip) { clip->tr_out = a->pane_sel; clip->tr_out_ms = MIN(1000, clip->duration_ms / 2); clip->tr_color = WHITE; changed(a); status(a, "Outro transition updated."); }
            else status(a, "Select a clip on the timeline first.");
        }
    } else if (a->pane == PANE_GENERATORS) {
        int chosen = ui_list(w, R(body.x + 2, body.y + 2, body.w - 4, body.h - 34), (const char **)wmm_gen_names, WMM_GEN_COUNT, &a->pane_sel, &a->pane_scroll);
        if (chosen >= 0) add_generator(a, chosen);
        if (wmm_btn(w, R(body.x + 4, body.y + body.h - 28, body.w - 8, 24), G_GEN, "Add Generator to Timeline", false, p) && a->pane_sel >= 0)
            add_generator(a, a->pane_sel);
    } else {
        int chosen = ui_list(w, R(body.x + 2, body.y + 2, body.w - 4, body.h - 34), (const char **)wmm_tpl_names, WMM_TPL_COUNT, &a->pane_sel, &a->pane_scroll);
        if (chosen >= 0) add_title(a, chosen);
        int bw = (body.w - 12) / 2;
        if (wmm_btn(w, R(body.x + 4, body.y + body.h - 28, bw, 24), G_TITLE, "Add Title", false, p) && a->pane_sel >= 0)
            add_title(a, a->pane_sel);
        if (wmm_btn(w, R(body.x + 8 + bw, body.y + body.h - 28, body.w - 12 - bw, 24), G_TITLE, "Studio (T)", false, p))
            app_cmd(w, MM_TEXT);
    }
    draw_text_ellipsis(c, FONT_SMALL, area.x + 6, area.y + area.h - 17, area.w - 12,
                       "Double-click any item to add/apply (Keys 1-5 switch tabs).", T.gray_text);
}

/* ---------------- multitrack timeline ---------------- */
static int track_height(const wmm_track_t *t) { return t->kind == WMM_TRACK_VIDEO ? 54 : 46; }
static rect_t timeline_rect(wmm_app_t *a) {
    canvas_t *c = a->win->surf;
    int h = CLAMP(c->h * 35 / 100, 185, 295);
    return R(0, c->h - 24 - h, c->w, h);
}
static int track_y(wmm_app_t *a, int ti) {
    rect_t tr = timeline_rect(a);
    int y = tr.y + 48;
    for (int i = a->track_scroll; i < ti && i < a->proj.ntracks; i++) y += track_height(&a->proj.tracks[i]);
    return y;
}
static int clip_x(wmm_app_t *a, int ms) {
    return WMM_HDR_W + (int)((int64_t)(ms - a->scroll_ms) * a->pixels_sec / 1000);
}
static int clip_time_at(wmm_app_t *a, int x) {
    return a->scroll_ms + (int)((int64_t)(x - WMM_HDR_W) * 1000 / a->pixels_sec);
}

static void clip_paint(wmm_app_t *a, wmm_track_t *t, wmm_clip_t *c, int y, const wmm_pal_t *p) {
    window_t *w = a->win; canvas_t *cv = w->surf;
    int x0 = clip_x(a, c->start_ms), x1 = clip_x(a, c->start_ms + c->duration_ms);
    rect_t r = R(x0, y + 3, x1 - x0, track_height(t) - 6);
    if (x1 < WMM_HDR_W || x0 > cv->w || r.w <= 0) return;
    bool sel = c->id == a->selected_clip;
    uint32_t top = t->kind == WMM_TRACK_AUDIO ? p->aud_top :
                   c->kind == WMM_CLIP_TEXT ? p->txt_top :
                   c->kind == WMM_CLIP_GENERATOR ? p->gen_top : p->vid_top;
    uint32_t bot = t->kind == WMM_TRACK_AUDIO ? p->aud_bot :
                   c->kind == WMM_CLIP_TEXT ? p->txt_bot :
                   c->kind == WMM_CLIP_GENERATOR ? p->gen_bot : p->vid_bot;
    gradient_round_rect(cv, r.x, r.y, r.w, r.h, 4, top, bot);
    if (r.w > 8) hline(cv, r.x + 3, r.y + 1, r.w - 6, lighten(top, 45));
    draw_round_rect(cv, r.x, r.y, r.w, r.h, 4, sel ? p->clip_sel_out : darken(bot, 55));
    if (sel && r.w > 4 && r.h > 4) draw_round_rect(cv, r.x + 1, r.y + 1, r.w - 2, r.h - 2, 3, p->clip_sel_in);

    /* Clip-type mini glyph + name */
    int tx = r.x + 5;
    if (r.w > 26) {
        int g = t->kind == WMM_TRACK_AUDIO ? G_AUD_TRACK :
                c->kind == WMM_CLIP_TEXT ? G_TITLE :
                c->kind == WMM_CLIP_GENERATOR ? G_GEN : G_MEDIA;
        wmm_draw_glyph(cv, g, r.x + 4, r.y + 3, WHITE, HEX(0xFFE070));
        tx = r.x + 22;
    }
    if (r.w > 14) draw_text_ellipsis(cv, FONT_SMALL, tx, r.y + 4, r.x + r.w - tx - 6, c->name, WHITE);

    /* FX badge when clip has effects */
    if (c->nfx > 0 && r.w > 52) {
        char fxtag[16]; snprintf(fxtag, sizeof fxtag, "FX:%d", c->nfx);
        int bw = text_width(FONT_SMALL, fxtag) + 8;
        int bx = r.x + r.w - bw - 4, by = r.y + 3;
        fill_round_rect(cv, bx, by, bw, 14, 2, HEX(0x142A52));
        draw_text(cv, FONT_SMALL, bx + 4, by + 1, fxtag, HEX(0x9CD4FF));
    }

    /* Waveform peaks (real asset peaks if available) */
    if (t->kind == WMM_TRACK_AUDIO || (c->kind == WMM_CLIP_MEDIA && !c->audio_muted)) {
        wmm_asset_t *asset = wmm_asset_find(&a->proj, c->asset_id);
        int mid = r.y + r.h * 2 / 3 + 1;
        int max_h = MAX(4, r.h / 4);
        int sx0 = MAX(WMM_HDR_W, r.x + 3), sx1 = MIN(cv->w, r.x + r.w - 3);
        for (int x = sx0; x < sx1; x += 3) {
            int amp = 2 + ((x * 17 + c->id * 13) & 6);
            if (asset && asset->snd) {
                int frac = r.w > 1 ? CLAMP((x - r.x) * 127 / r.w, 0, 127) : 0;
                amp = 1 + (int)asset->peaks[frac] * max_h / 255;
            }
            vline(cv, x, mid - amp, amp * 2, mix(WHITE, bot, 110));
        }
    }

    /* Transition-in & Transition-out markers */
    if (c->tr_in && r.w > 10) {
        int tw = CLAMP(c->tr_in_ms * a->pixels_sec / 1000, 6, r.w / 2);
        gradient_h(cv, r.x + 2, r.y + r.h - 7, tw, 5, HEX(0xFFE890), bot);
    }
    if (c->tr_out && r.w > 10) {
        int tw = CLAMP(c->tr_out_ms * a->pixels_sec / 1000, 6, r.w / 2);
        gradient_h(cv, r.x + r.w - tw - 2, r.y + r.h - 7, tw, 5, bot, HEX(0xFFE890));
    }
}

static void timeline_paint(wmm_app_t *a, rect_t tr, const wmm_pal_t *p) {
    window_t *w = a->win; canvas_t *c = w->surf;
    fill_rect(c, tr.x, tr.y, tr.w, tr.h, p->tl_bg);

    /* Timeline toolbar (28px tall) */
    gradient_v(c, 0, tr.y, tr.w, 28, p->tl_bar_top, p->tl_bar_bot);
    hline(c, 0, tr.y, tr.w, p->tb_border);
    hline(c, 0, tr.y + 27, tr.w, p->tb_border);
    int bx = 6, by = tr.y + 3;
    if (wmm_btn(w, R(bx, by, 72, 22), G_VID_TRACK, "Video", false, p)) app_cmd(w, MM_ADD_VIDEO); bx += 76;
    if (wmm_btn(w, R(bx, by, 72, 22), G_AUD_TRACK, "Audio", false, p)) app_cmd(w, MM_ADD_AUDIO); bx += 80;
    vline(c, bx - 4, by + 2, 18, p->tb_sep);
    if (wmm_btn(w, R(bx, by, 68, 22), G_SPLIT, "Split", false, p)) app_cmd(w, MM_SPLIT); bx += 72;
    if (wmm_btn(w, R(bx, by, 64, 22), G_DUP, "Dup", false, p)) app_cmd(w, MM_DUPLICATE); bx += 68;
    if (wmm_btn(w, R(bx, by, 66, 22), G_DEL, "Del", false, p)) app_cmd(w, MM_DELETE); bx += 70;
    if (wmm_btn(w, R(bx, by, 84, 22), G_SEPARATE, "Unlink", false, p)) app_cmd(w, MM_SEPARATE);

    /* Right-aligned zoom controls */
    if (wmm_btn(w, R(tr.w - 134, by, 34, 22), G_ZOOM_OUT, NULL, false, p)) app_cmd(w, MM_ZOOM_OUT);
    if (wmm_btn(w, R(tr.w - 96, by, 54, 22), G_ZOOM_FIT, "Fit", false, p)) app_cmd(w, MM_ZOOM_FIT);
    if (wmm_btn(w, R(tr.w - 38, by, 34, 22), G_ZOOM_IN, NULL, false, p)) app_cmd(w, MM_ZOOM_IN);

    /* Time ruler bar (20px tall) */
    int ry = tr.y + 28;
    fill_rect(c, 0, ry, WMM_HDR_W, 20, p->tl_hdr_b);
    draw_text(c, FONT_SMALL, 10, ry + 4, "TRACKS", p->tl_ruler_text);
    fill_rect(c, WMM_HDR_W, ry, tr.w - WMM_HDR_W, 20, p->tl_ruler_bg);
    hline(c, 0, ry + 19, tr.w, p->tl_ruler_line);
    vline(c, WMM_HDR_W - 1, ry, tr.h - 28, p->tl_ruler_line);

    int step_sec = a->pixels_sec < 25 ? 5 : a->pixels_sec < 55 ? 2 : 1;
    int first_sec = (a->scroll_ms / 1000 / step_sec) * step_sec;
    for (int sec = first_sec; ; sec += step_sec) {
        int x = clip_x(a, sec * 1000);
        if (x > c->w - 16) break;
        if (x >= WMM_HDR_W) {
            vline(c, x, ry + 10, 10, p->tl_ruler_line);
            char b[20]; snprintf(b, sizeof b, "%d:%02d", sec / 60, sec % 60);
            draw_text(c, FONT_SMALL, x + 3, ry + 3, b, p->tl_ruler_text);
        }
        int half_x = clip_x(a, sec * 1000 + step_sec * 500);
        if (half_x >= WMM_HDR_W && half_x < c->w - 16) vline(c, half_x, ry + 14, 6, p->tl_ruler_line);
        if (sec > first_sec + 10000) break;
    }

    int visible_h = tr.h - 50, used = 0, count = 0;
    for (int i = a->track_scroll; i < a->proj.ntracks; i++) {
        int th = track_height(&a->proj.tracks[i]);
        if (used + th > visible_h) break;
        used += th; count++;
    }
    ui_vscroll(w, R(tr.w - 16, ry + 20, 15, tr.h - 48), &a->track_scroll, a->proj.ntracks, MAX(1, count));

    int y = ry + 20;
    for (int i = a->track_scroll; i < a->proj.ntracks && y < tr.y + tr.h - 2; i++, y += track_height(&a->proj.tracks[i])) {
        wmm_track_t *t = &a->proj.tracks[i]; int th = track_height(t);
        fill_rect(c, 0, y, WMM_HDR_W - 1, th - 1, i & 1 ? p->tl_hdr_b : p->tl_hdr_a);
        /* Track type accent bar on far left */
        fill_rect(c, 0, y, 4, th - 1, t->kind == WMM_TRACK_VIDEO ? p->vid_bot : p->aud_bot);
        draw_icon(c, t->kind == WMM_TRACK_VIDEO ? ICON_MEDIA_PLAYER : ICON_MUSIC_FILE, 16, 8, y + 6);
        draw_text_ellipsis(c, FONT_UI_BOLD, 28, y + 5, WMM_HDR_W - 36, t->name, T.text);
        draw_text(c, FONT_SMALL, 28, y + 23, t->kind == WMM_TRACK_VIDEO ? "VIDEO" : "AUDIO", T.gray_text);
        /* Compact M / S / L toggle pills */
        if (wmm_btn(w, R(84, y + 22, 24, 18), G_NONE, "M", t->muted, p)) { t->muted = !t->muted; changed(a); }
        if (wmm_btn(w, R(110, y + 22, 24, 18), G_NONE, "S", t->solo, p)) { t->solo = !t->solo; changed(a); }
        if (wmm_btn(w, R(136, y + 22, 24, 18), G_NONE, "L", t->locked, p)) { t->locked = !t->locked; a->win->dirty = true; }

        fill_rect(c, WMM_HDR_W, y, c->w - WMM_HDR_W - 16, th - 1, i & 1 ? p->tl_lane_b : p->tl_lane_a);
        rect_t old = canvas_push_clip(c, R(WMM_HDR_W, y, c->w - WMM_HDR_W - 16, th));
        for (int k = 0; k < t->nclips; k++) clip_paint(a, t, &t->clips[k], y, p);
        c->clip = old;
        hline(c, 0, y + th - 1, c->w - 16, p->tl_div);
    }

    /* Classic XP Movie Maker Playhead handle + vertical cursor line */
    int px = clip_x(a, a->playhead_ms);
    if (px >= WMM_HDR_W && px < c->w - 16) {
        vline(c, px, ry + 10, tr.y + tr.h - (ry + 10), p->playhead);
        /* Shield / pentagon scrub handle on the ruler */
        fill_rect(c, px - 5, ry + 2, 11, 8, p->playhead);
        hline(c, px - 4, ry + 3, 9, p->playhead_hi);
        for (int k = 0; k < 5; k++) hline(c, px - 4 + k, ry + 10 + k, 9 - k * 2, p->playhead);
    }
    if (!a->proj.ntracks)
        draw_text_centered(c, FONT_UI, R(WMM_HDR_W + 10, ry + 40, c->w - WMM_HDR_W - 30, 60),
                           "Import media or double-click a generator/title above to create your first clip.", T.gray_text);
}

static void timeline_mouse(wmm_app_t *a, int type, int x, int y) {
    rect_t tr = timeline_rect(a);
    if (type == ME_WHEEL) { a->scroll_ms = MAX(0, a->scroll_ms + a->win->ui.wheel * 1000); return; }
    if (type == ME_DOWN && y >= tr.y + 28 && x >= WMM_HDR_W) {
        a->drag_ti = a->drag_ci = -1; a->drag_mode = 0;
        /* Clicking in the ruler (y < tr.y + 48) always scrubs playhead */
        if (y < tr.y + 48) {
            a->drag_mode = 4;
            seek_to(a, MAX(0, clip_time_at(a, x)));
            return;
        }
        for (int i = a->track_scroll; i < a->proj.ntracks; i++) {
            int ty = track_y(a, i); wmm_track_t *t = &a->proj.tracks[i];
            if (y < ty || y >= ty + track_height(t)) continue;
            for (int k = 0; k < t->nclips; k++) {
                wmm_clip_t *c = &t->clips[k]; int x0 = clip_x(a, c->start_ms), x1 = clip_x(a, c->start_ms + c->duration_ms);
                if (x >= x0 && x <= x1) {
                    a->selected_clip = c->id; a->drag_ti = i; a->drag_ci = k; a->grab_ms = clip_time_at(a, x) - c->start_ms;
                    a->drag_mode = t->locked ? 0 : x - x0 <= 6 ? 2 : x1 - x <= 6 ? 3 : 1;
                    break;
                }
            }
            break;
        }
        if (a->drag_ti < 0) { a->selected_clip = 0; a->drag_mode = 4; seek_to(a, MAX(0, clip_time_at(a, x))); }
        a->win->dirty = true;
    } else if (type == ME_MOVE) {
        if (a->drag_mode == 4) { seek_to(a, MAX(0, clip_time_at(a, x))); return; }
        if (a->drag_ti >= 0 && a->drag_ci >= 0 && a->drag_ti < a->proj.ntracks) {
            wmm_track_t *t = &a->proj.tracks[a->drag_ti];
            if (a->drag_ci >= t->nclips) { a->drag_ti = -1; return; }
            wmm_clip_t *c = &t->clips[a->drag_ci]; int tm = clip_time_at(a, x);
            if (a->drag_mode == 1) c->start_ms = MAX(0, tm - a->grab_ms);
            else if (a->drag_mode == 2) {
                int old_end = c->start_ms + c->duration_ms, ns = CLAMP(tm - a->grab_ms, 0, old_end - 100), delta = ns - c->start_ms;
                c->start_ms = ns; c->duration_ms -= delta; c->trim_in_ms = MAX(0, c->trim_in_ms + delta);
            } else if (a->drag_mode == 3) c->duration_ms = MAX(100, tm - c->start_ms);
            changed(a);
        }
    } else if (type == ME_UP) { a->drag_ti = a->drag_ci = -1; a->drag_mode = 0; }
}

/* ---------------- preview monitor, tour and main window ---------------- */
static void preview_paint(wmm_app_t *a, rect_t r, const wmm_pal_t *p) {
    window_t *w = a->win; canvas_t *c = w->surf;
    int bar_h = 54;
    int mon_h = MAX(40, r.h - bar_h);

    /* XP Movie Maker deep midnight-blue monitor bezel */
    gradient_v(c, r.x, r.y, r.w, mon_h, p->mon_top, p->mon_bot);
    draw_rect(c, r.x, r.y, r.w, mon_h, p->pane_border);

    int pad = 10;
    int max_w = MAX(32, r.w - pad * 2), max_h = MAX(24, mon_h - pad * 2);
    int pw = max_w, ph = pw * a->proj.height / MAX(1, a->proj.width);
    if (ph > max_h) { ph = max_h; pw = ph * a->proj.width / MAX(1, a->proj.height); }
    rect_t pr = R(r.x + (r.w - pw) / 2, r.y + (mon_h - ph) / 2, pw, ph);
    if (a->frame_dirty) {
        wmm_render_frame(&a->proj, a->preview->px, a->preview->w, a->preview->h, a->playhead_ms);
        a->frame_dirty = false;
    }
    fill_rect(c, pr.x - 2, pr.y - 2, pr.w + 4, pr.h + 4, p->mon_frame);
    blit_scaled_alpha(c, pr, a->preview, 255);
    draw_rect(c, pr.x - 1, pr.y - 1, pr.w + 2, pr.h + 2, p->mon_hi);

    /* Glossy XP / Dark transport deck */
    int ty = r.y + mon_h;
    gradient_v(c, r.x, ty, r.w, bar_h, p->trans_top, p->trans_bot);
    draw_rect(c, r.x, ty, r.w, bar_h, p->trans_border);
    hline(c, r.x + 1, ty + 1, r.w - 2, mix(p->trans_top, WHITE, dark_mode ? 25 : 140));

    /* Seek bar across top of transport deck */
    int old = a->playhead_ms, max = MAX(1, wmm_proj_duration_ms(&a->proj));
    if (ui_slider(w, R(r.x + 10, ty + 5, MAX(80, r.w - 20), 12), &a->playhead_ms, 0, max) || old != a->playhead_ms)
        seek_to(a, a->playhead_ms);

    /* Crisp vector-icon transport controls */
    int bx = r.x + 10, by = ty + 22;
    if (wmm_btn(w, R(bx, by, 28, 26), G_REWIND, NULL, false, p)) app_cmd(w, MM_JUMP_START); bx += 31;
    if (wmm_btn(w, R(bx, by, 28, 26), G_STEP_BACK, NULL, false, p)) app_cmd(w, MM_STEP_BACK); bx += 31;
    if (wmm_btn(w, R(bx, by, 72, 26), a->playing ? G_PAUSE : G_PLAY, a->playing ? "Pause" : "Play", a->playing, p)) app_cmd(w, MM_PLAY); bx += 75;
    if (wmm_btn(w, R(bx, by, 28, 26), G_STOP, NULL, false, p)) app_cmd(w, MM_STOP); bx += 31;
    if (wmm_btn(w, R(bx, by, 28, 26), G_STEP_FWD, NULL, false, p)) app_cmd(w, MM_STEP_FWD); bx += 31;
    if (wmm_btn(w, R(bx, by, 28, 26), G_END, NULL, false, p)) app_cmd(w, MM_JUMP_END); bx += 34;

    /* Snapshot PNG quick button on right side */
    int snap_w = 78;
    if (r.w > bx - r.x + snap_w + 170) {
        if (wmm_btn(w, R(r.x + r.w - snap_w - 10, by, snap_w, 26), G_SNAP, "Snap", false, p)) app_cmd(w, MM_SNAPSHOT);
    }

    /* Recessed LCD timecode readout */
    int lcd_w = MIN(192, r.x + r.w - snap_w - 18 - bx);
    if (lcd_w >= 110) {
        fill_round_rect(c, bx, by + 1, lcd_w, 24, 3, p->lcd_bg);
        draw_round_rect(c, bx, by + 1, lcd_w, 24, 3, p->lcd_border);
        char now[32], total[32], tm[80];
        time_text(now, sizeof now, a->playhead_ms);
        time_text(total, sizeof total, wmm_proj_duration_ms(&a->proj));
        snprintf(tm, sizeof tm, "%s / %s", now, total);
        draw_text_centered(c, FONT_SMALL, R(bx + 4, by + 1, lcd_w - 8, 24), tm, p->lcd_text);
    }
}

static const char *tour_title(int s) {
    static const char *const v[] = {
        "Welcome to WRLD Movie Maker", "1. Collections, Effects & Titles",
        "2. Preview Monitor & Transport", "3. Multitrack Timeline", "4. Shortcuts & Exporting"
    };
    return v[CLAMP(s, 0, 4)];
}
static const char *tour_body(int s) {
    static const char *const v[] = {
        "This short tour shows how to assemble a movie. You can skip it now and reopen it later from Help > Guided Tour.",
        "Import pictures, WAV audio or MPEG/AVI video. Use tabs 1-5 to browse 32 Video Effects, 25 Transitions, 9 Generators, and 14 Windows Movie Maker-style Title Templates.",
        "Press Space or K to Play/Pause, Left/Right to step frames, J/L to jump seconds, and Snap (Ctrl+P) to capture any frame as PNG.",
        "Drag clips to move or drag edges to trim. Use M/S/L on track headers to Mute, Solo or Lock tracks. Press S to split, Ctrl+D to duplicate, and U to separate audio.",
        "Press F1 anytime for the full keyboard shortcuts card. Save editable .wmm projects and export uncompressed AVI, PCM WAV or PNG frames!"
    };
    return v[CLAMP(s, 0, 4)];
}
static void tour_paint(wmm_app_t *a, const wmm_pal_t *p) {
    window_t *w = a->win; canvas_t *c = w->surf;
    blend_rect(c, 0, 0, c->w, c->h, BLACK, 150);
    int tw = MIN(580, c->w - 40), th = MIN(315, c->h - 40), x = (c->w - tw) / 2, y = (c->h - th) / 2;
    gradient_round_rect(c, x, y, tw, th, 8, dark_mode ? HEX(0x28364C) : HEX(0xFFFFFF), dark_mode ? HEX(0x182334) : HEX(0xD8E8FC));
    draw_round_rect(c, x, y, tw, th, 8, p->hdr_top);
    wmm_xp_banner(c, x + 1, y + 1, tw - 2, 50, ICON_MEDIA_PLAYER, tour_title(a->tour), "WRLD Movie Maker Guided Tour", p);
    draw_text_wrapped(c, FONT_UI, x + 24, y + 70, tw - 48, tour_body(a->tour), T.text, 6);
    char step[40]; snprintf(step, sizeof step, "Step %d of 5", a->tour + 1); draw_text(c, FONT_SMALL, x + 24, y + th - 68, step, T.gray_text);
    if (ui_button(w, R(x + 24, y + th - 40, 90, 27), "Skip tour")) a->tour = -1;
    if (a->tour > 0 && ui_button(w, R(x + tw - 250, y + th - 40, 90, 27), "Back")) a->tour--;
    if (ui_button_ex(w, R(x + tw - 142, y + th - 40, 118, 27), a->tour == 4 ? "Start editing" : "Next", true, true)) {
        if (++a->tour > 4) a->tour = -1;
    }
}

static void app_paint(window_t *w) {
    wmm_app_t *a = w->data; canvas_t *c = w->surf;
    wmm_pal_t p = wmm_palette();
    gfx_clear(c, p.bg);
    ui_begin(w);

    /* Top XP Luna / Dark Mode icon toolbar (40px tall) */
    gradient_v3(c, 0, 0, c->w, 40, p.tb_top, p.tb_mid, p.tb_bot, 18);
    hline(c, 0, 39, c->w, p.tb_border);
    int bx = 6, by = 6;
    if (wmm_btn(w, R(bx, by, 28, 28), G_NEW, NULL, false, &p)) app_cmd(w, MM_NEW); bx += 31;
    if (wmm_btn(w, R(bx, by, 28, 28), G_OPEN, NULL, false, &p)) app_cmd(w, MM_OPEN); bx += 31;
    if (wmm_btn(w, R(bx, by, 28, 28), G_SAVE, NULL, false, &p)) app_cmd(w, MM_SAVE); bx += 35;
    vline(c, bx - 3, by + 3, 22, p.tb_sep);
    if (wmm_btn(w, R(bx, by, 76, 28), G_IMPORT, "Import", false, &p)) app_cmd(w, MM_IMPORT); bx += 80;
    if (wmm_btn(w, R(bx, by, 68, 28), G_TITLE, "Titles", false, &p)) app_cmd(w, MM_TEXT); bx += 72;
    if (wmm_btn(w, R(bx, by, 84, 28), G_PANCROP, "Pan/Crop", false, &p)) app_cmd(w, MM_PANCROP); bx += 88;
    if (wmm_btn(w, R(bx, by, 74, 28), G_FX, "Effects", false, &p)) app_cmd(w, MM_FX); bx += 80;
    vline(c, bx - 3, by + 3, 22, p.tb_sep);
    if (wmm_btn(w, R(bx, by, 76, 28), G_EXPORT, "Export", false, &p)) app_cmd(w, MM_EXPORT); bx += 80;
    if (wmm_btn(w, R(bx, by, 66, 28), G_KEYS, "Keys", false, &p)) app_cmd(w, MM_KEYS); bx += 72;

    if (c->w - bx > 90) {
        fill_round_rect(c, bx, by + 3, c->w - bx - 8, 22, 3, p.status_cell);
        draw_round_rect(c, bx, by + 3, c->w - bx - 8, 22, 3, p.status_border);
        draw_text_ellipsis(c, FONT_SMALL, bx + 7, by + 7, c->w - bx - 22, a->status, T.text);
    }

    rect_t tr = timeline_rect(a);
    int pane_w = CLAMP(c->w * 28 / 100, 235, 315);
    media_bin_paint(a, R(2, 42, pane_w, tr.y - 44), &p);
    preview_paint(a, R(pane_w + 5, 42, c->w - pane_w - 7, tr.y - 44), &p);
    timeline_paint(a, tr, &p);

    /* Bottom XP / Dark recessed status bar */
    int sy = c->h - 24;
    gradient_v(c, 0, sy, c->w, 24, p.status_top, p.status_bot);
    hline(c, 0, sy, c->w, p.status_border);
    wmm_clip_t *sel = selected(a);
    char spec[96], clip_info[140];
    snprintf(spec, sizeof spec, "%dx%d @ %dfps | %d tracks", a->proj.width, a->proj.height, a->proj.fps, a->proj.ntracks);
    if (sel) snprintf(clip_info, sizeof clip_info, "Clip: %s (%d.%01ds, %d FX)", sel->name, sel->duration_ms / 1000, (sel->duration_ms % 1000) / 100, sel->nfx);
    else strlcpy(clip_info, "No clip selected", sizeof clip_info);

    fill_rect(c, 4, sy + 3, 185, 18, p.status_cell); draw_rect(c, 4, sy + 3, 185, 18, p.status_border);
    draw_text_ellipsis(c, FONT_SMALL, 9, sy + 5, 175, spec, T.text);

    int mid_w = MAX(140, c->w - 490);
    fill_rect(c, 193, sy + 3, mid_w, 18, p.status_cell); draw_rect(c, 193, sy + 3, mid_w, 18, p.status_border);
    draw_text_ellipsis(c, FONT_SMALL, 198, sy + 5, mid_w - 10, clip_info, T.text);

    int hx = 197 + mid_w, hw = c->w - hx - 4;
    if (hw > 80) {
        fill_rect(c, hx, sy + 3, hw, 18, p.status_cell); draw_rect(c, hx, sy + 3, hw, 18, p.status_border);
        draw_text_ellipsis(c, FONT_SMALL, hx + 6, sy + 5, hw - 12, "Space:Play  S:Split  T:Title  F:FX  F1:Keys", p.btn_glyph);
    }

    if (a->tour >= 0) tour_paint(a, &p);
    ui_end(w);
}

static void app_mouse(window_t *w, int type, int x, int y, int btn) {
    (void)btn;
    wmm_app_t *a = w->data;
    if (a->tour >= 0) return;
    if (pt_in(timeline_rect(a), x, y) || (a->drag_mode && (type == ME_MOVE || type == ME_UP)))
        timeline_mouse(a, type, x, y);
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
        e->key = 0; e->ch = 0;
        return;
    }
    int k = e->key;
    int kl = (k >= 'A' && k <= 'Z') ? (k + 32) : k;
    bool ctrl = (e->mods & MOD_CTRL) != 0;
    bool shift = (e->mods & MOD_SHIFT) != 0;

    if (ctrl && shift) {
        if (kl == 's') app_cmd(w, MM_SAVEAS);
        else if (kl == 'v') app_cmd(w, MM_ADD_VIDEO);
        else if (kl == 'a') app_cmd(w, MM_ADD_AUDIO);
        else handled = false;
    } else if (ctrl) {
        switch (kl) {
        case 'n': app_cmd(w, MM_NEW); break;
        case 'o': app_cmd(w, MM_OPEN); break;
        case 's': app_cmd(w, MM_SAVE); break;
        case 'i': app_cmd(w, MM_IMPORT); break;
        case 'e': app_cmd(w, MM_EXPORT); break;
        case 'p': app_cmd(w, MM_SNAPSHOT); break;
        case 'd': app_cmd(w, MM_DUPLICATE); break;
        case '0': app_cmd(w, MM_ZOOM_FIT); break;
        case KEY_LEFT: app_cmd(w, MM_PREV_CUT); break;
        case KEY_RIGHT: app_cmd(w, MM_NEXT_CUT); break;
        default: handled = false; break;
        }
    } else if (k == KEY_F1) app_cmd(w, MM_KEYS);
    else if (k == ' ' || kl == 'k') app_cmd(w, MM_PLAY);
    else if (k == KEY_ESC) app_cmd(w, MM_STOP);
    else if (kl == 'j') seek_to(a, a->playhead_ms - 1000);
    else if (kl == 'l') seek_to(a, a->playhead_ms + 1000);
    else if (kl == 's') app_cmd(w, MM_SPLIT);
    else if (kl == 'u') app_cmd(w, MM_SEPARATE);
    else if (kl == 'm') app_cmd(w, MM_MUTE_TRACK);
    else if (kl == 't') app_cmd(w, MM_TEXT);
    else if (kl == 'f') app_cmd(w, MM_FX);
    else if (kl == 'p') app_cmd(w, MM_PANCROP);
    else if (k == '[') app_cmd(w, MM_TRIM_IN);
    else if (k == ']') app_cmd(w, MM_TRIM_OUT);
    else if (k == ',' || k == '.') {
        int ti, ci;
        wmm_clip_t *c = wmm_clip_find(&a->proj, a->selected_clip, &ti, &ci);
        if (c && !a->proj.tracks[ti].locked) {
            int step = shift ? 500 : MAX(16, 1000 / MAX(1, a->proj.fps));
            c->start_ms = MAX(0, c->start_ms + (k == ',' ? -step : step));
            changed(a);
        }
    } else if (k == KEY_DELETE || k == KEY_BACKSPACE) app_cmd(w, MM_DELETE);
    else if (k == '+' || k == '=') app_cmd(w, MM_ZOOM_IN);
    else if (k == '-') app_cmd(w, MM_ZOOM_OUT);
    else if (k == '0') app_cmd(w, MM_ZOOM_FIT);
    else if (k >= '1' && k <= '5') {
        a->pane = k - '1'; a->pane_scroll = 0; a->pane_sel = -1;
    } else if (k == KEY_HOME) app_cmd(w, MM_JUMP_START);
    else if (k == KEY_END) app_cmd(w, MM_JUMP_END);
    else if (k == KEY_LEFT || k == KEY_RIGHT) {
        int step = shift ? 1000 : MAX(16, 1000 / MAX(1, a->proj.fps));
        seek_to(a, a->playhead_ms + (k == KEY_LEFT ? -step : step));
    } else if (k == KEY_UP || k == KEY_DOWN) {
        cycle_selected_clip(a, k == KEY_UP ? -1 : 1);
    } else handled = false;

    if (handled) {
        e->key = 0; e->ch = 0;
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
        int64_t target_frame = (int64_t)a->playhead_ms * rate / 1000;
        int frames = (int)(target_frame - a->audio_frame);
        if (frames > room) frames = room;
        if (frames > 2048) frames = 2048;
        if (frames > 0) {
            int16_t pcm[2048 * 2];
            wmm_mix_audio_frames(&a->proj, pcm, frames, a->audio_frame);
            int wrote = audio_stream_write(a->stream, pcm, frames);
            a->audio_frame += MAX(0, wrote);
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
    rect_t wa = wm_work_area();
    int cw = MIN(1120, MAX(780, wa.w - 16));
    int ch = MIN(700, MAX(520, wa.h - 56));
    window_t *w = wm_create("Untitled - " APP_TITLE, -1, -1, cw, ch, WF_RESIZABLE);
    wmm_app_t *a = kzalloc(sizeof *a);
    canvas_t *preview = canvas_new(640, 360);
    if (!a || !preview) {
        kfree(a); canvas_free(preview); wm_destroy(w);
        msgbox(APP_TITLE, "There is not enough memory to start Movie Maker.", MBI_ERROR, MBX_OK, NULL, NULL);
        return;
    }
    a->win = w; a->preview = preview; a->stream = -1; a->pixels_sec = 100; a->pane_sel = -1;
    a->drag_ti = a->drag_ci = -1; a->frame_dirty = true;
    strlcpy(a->status, "Ready. Press F1 for keyboard shortcuts or T to add a title.", sizeof a->status);
    /* Use a fixed standard sample rate (48 kHz) for the project so exports and
     * preview are consistent regardless of the current audio hardware rate. */
    wmm_proj_init(&a->proj, 48000);
    wmm_proj_reset_default(&a->proj);
    a->tour = vfs_resolve(TOUR_MARK, NULL) ? -1 : 0;
    w->data = a; w->icon = ICON_MEDIA_PLAYER; w->min_w = 780; w->min_h = 520;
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
