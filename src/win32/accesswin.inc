/* Win32 accessibility/system-parameter and WinEvent support. Real values are
 * read from the OS theme, desktop metrics and Ease of Access state; unsupported
 * actions fail rather than reporting success. */
#include "access.h"
#include "tts.h"
#include "disk.h"

/* ---------------- WinEvent hooks (delivered on the hooking process's loop) ---------------- */
#define WINEV_HOOKS 16
#define WINEV_Q 16
typedef struct { DWORD event; uintptr_t hwnd; LONG obj, child; DWORD tid, time; } winev_rec_t;
typedef struct {
    bool used;
    w32_proc_t *proc;
    void *fn;
    DWORD emin, emax, pid, tid, flags;
    winev_rec_t q[WINEV_Q];
    int qh, qt;
} winev_hook_t;
static winev_hook_t winev_hooks[WINEV_HOOKS];

static void w32_notify_event(DWORD ev, uintptr_t hwnd, LONG obj, LONG child) {
    w32_proc_t *src = P;
    if (!src) return;
    for (int i = 0; i < WINEV_HOOKS; i++) {
        winev_hook_t *h = &winev_hooks[i];
        if (!h->used || !h->fn) continue;
        if (ev < h->emin || ev > h->emax) continue;
        if ((h->flags & 2) && h->proc == src) continue;       /* WINEVENT_SKIPOWNPROCESS */
        if (h->pid && h->pid != (DWORD)src->pid) continue;
        if (h->tid && h->tid != (DWORD)src->pid) continue;
        int n = (h->qh + 1) % WINEV_Q;
        if (n == h->qt) { h->qt = (h->qt + 1) % WINEV_Q; }     /* drop oldest on overflow */
        winev_rec_t *r = &h->q[h->qh];
        r->event = ev; r->hwnd = hwnd; r->obj = obj; r->child = child;
        r->tid = (DWORD)src->pid; r->time = timer_ticks();
        h->qh = n;
    }
}
static void w32_pump_winevents(w32_proc_t *p) {
    if (!p) return;
    for (int i = 0; i < WINEV_HOOKS; i++) {
        winev_hook_t *h = &winev_hooks[i];
        if (!h->used || h->proc != p || !h->fn) continue;
        int guard = 0;
        while (h->qt != h->qh && guard++ < WINEV_Q) {
            winev_rec_t ev = h->q[h->qt];
            h->qt = (h->qt + 1) % WINEV_Q;
            if (!h->used) break;
            void *fn = h->fn;
            if (WOW_CB(fn)) {
                uintptr_t a[7] = { (uintptr_t)h, (uintptr_t)ev.event, ev.hwnd, (uintptr_t)(intptr_t)ev.obj,
                                   (uintptr_t)(intptr_t)ev.child, (uintptr_t)ev.tid, (uintptr_t)ev.time };
                wow_call(fn, 7, a);
            } else {
                ((void (WINAPI *)(HANDLE, DWORD, HWND, LONG, LONG, DWORD, DWORD))fn)(
                    (HANDLE)h, ev.event, (HWND)ev.hwnd, ev.obj, ev.child, ev.tid, ev.time);
            }
        }
    }
}
static HANDLE WINAPI SetWinEventHook(DWORD emin, DWORD emax, HINSTANCE mod, void *fn, DWORD pid, DWORD tid, DWORD flags) {
    (void)mod;
    if (!fn || emin > emax || (flags & 1)) return 0;           /* in-context injection unsupported */
    for (int i = 0; i < WINEV_HOOKS; i++) if (!winev_hooks[i].used) {
        winev_hook_t *h = &winev_hooks[i];
        memset(h, 0, sizeof *h);
        h->used = true; h->proc = P; h->fn = fn; h->emin = emin; h->emax = emax;
        h->pid = pid; h->tid = tid; h->flags = flags;
        return (HANDLE)h;
    }
    return 0;
}
static BOOL WINAPI UnhookWinEvent(HANDLE h) {
    for (int i = 0; i < WINEV_HOOKS; i++) if ((HANDLE)&winev_hooks[i] == h && winev_hooks[i].used) {
        winev_hooks[i].used = false; winev_hooks[i].qh = winev_hooks[i].qt = 0; return 1;
    }
    return 0;
}
static void WINAPI NotifyWinEvent(DWORD ev, HWND h, LONG obj, LONG child) {
    w32_notify_event(ev, (uintptr_t)h, obj, child);
}

/* ---------------- DPI awareness ---------------- */
static struct { w32_proc_t *proc; uint32_t aware; } ux_dpi_slots[16];
static uint32_t *ux_dpi_state(w32_proc_t *p, bool create) {
    if (!p) return NULL;
    int free = -1;
    for (int i = 0; i < 16; i++) {
        if (ux_dpi_slots[i].proc == p) return &ux_dpi_slots[i].aware;
        if (!ux_dpi_slots[i].proc && free < 0) free = i;
    }
    if (!create || free < 0) return NULL;
    ux_dpi_slots[free].proc = p; ux_dpi_slots[free].aware = 0;
    return &ux_dpi_slots[free].aware;
}
static bool ux_dpi_ctx_map(HANDLE c, uint32_t *out) {
    intptr_t v = (intptr_t)c;
    if (v == -1) { *out = 0; return true; }         /* DPI_AWARENESS_CONTEXT_UNAWARE */
    if (v == -5) { *out = 0; return true; }         /* UNAWARE_GDISCALED */
    if (v == -2) { *out = 1; return true; }         /* SYSTEM_AWARE */
    if (v == -3 || v == -4) { *out = 2; return true; }   /* PER_MONITOR_AWARE / V2 */
    return false;
}
static BOOL WINAPI SetProcessDPIAware(void) { uint32_t *s = ux_dpi_state(P, true); if (!s) return 0; *s = 1; return 1; }
static BOOL WINAPI SetProcessDpiAwarenessContext(HANDLE c) {
    uint32_t v; if (!ux_dpi_ctx_map(c, &v)) return 0;
    uint32_t *s = ux_dpi_state(P, true); if (!s) return 0;
    *s = v; return 1;
}
static BOOL WINAPI IsProcessDPIAware(void) { uint32_t *s = ux_dpi_state(P, false); return s && *s != 0; }
static HANDLE WINAPI GetThreadDpiAwarenessContext(void) {
    uint32_t *s = ux_dpi_state(P, false); uint32_t v = s ? *s : 0;
    return (HANDLE)(intptr_t)(v == 2 ? -4 : v == 1 ? -2 : -1);
}
static int WINAPI GetAwarenessFromDpiAwarenessContext(HANDLE c) { uint32_t v; return ux_dpi_ctx_map(c, &v) ? (int)v : -1; }
static BOOL WINAPI AreDpiAwarenessContextsEqual(HANDLE a, HANDLE b) { uint32_t x, y; return ux_dpi_ctx_map(a, &x) && ux_dpi_ctx_map(b, &y) && x == y; }
static UINT WINAPI GetDpiFromDpiAwarenessContext(HANDLE c) { uint32_t v; return ux_dpi_ctx_map(c, &v) ? 96 : 0; }
static UINT WINAPI GetDpiForWindow(HWND h) { w32win_t *w = W((uintptr_t)h); return w ? 96 : 0; }
static UINT WINAPI GetDpiForSystem(void) { return 96; }
static int WINAPI GetSystemMetricsForDpi(int i, UINT dpi) {
    int v = GetSystemMetrics(i);
    if (!dpi) dpi = 96;
    dpi = CLAMP(dpi, 48, 480);
    switch (i) { case 19: case 23: case 42: case 43: case 67: case 70: case 74: case 75: case 80: case 82: case 86: case 87: case 88: case 0x1000: case 0x2000: return v; }
    return (v * (int)dpi + 48) / 96;
}
static LONG WINAPI UxSetProcessDpiAwareness(int awareness) {
    if (awareness < 0 || awareness > 2) return (LONG)0x80070057u;
    uint32_t *s = ux_dpi_state(P, true); if (!s) return (LONG)0x8007000Eu;
    *s = awareness == 2 ? 2 : awareness == 1 ? 1 : 0;
    return 0;
}
static LONG WINAPI UxGetProcessDpiAwareness(HWND h, int *out) {
    (void)h; if (!out) return (LONG)0x80070057u;
    uint32_t *s = ux_dpi_state(P, false);
    *out = s ? (int)*s : 0;
    return 0;
}

/* ---------------- SystemParametersInfo ---------------- */
static void ux_broadcast_msg(UINT msg, WPARAM wp, LPARAM lp) {
    for (w32win_t *w = all_wins; w; w = w->all_next)
        if (!w->destroyed && !w->parent) w32_post(w->proc, (uintptr_t)w, msg, wp, lp);
}
static uint32_t ux_mouseflags(void) {
    extern bool mouse_keys_on;
    uint32_t f = 2 | 4 | 0x40;                          /* AVAILABLE|HOTKEYACTIVE|MODIFIERS */
    if (mouse_keys_on) f |= 1;
    return f;
}
static void ux_fill_nonclient(void *p, bool wide) {
    uint8_t *b = p;
    bool ok = b && *(UINT *)b >= (wide ? 68u : 40u);
    if (!ok) return;
    int lf = wide ? 92 : 60;
    int o = 4;
    int *ip; int *ip2;
    #define WINT(v) (*(int *)(b + o) = (v), o += 4)
    WINT(T.border); WINT(17); WINT(17); WINT(T.border); WINT(T.title_h);
    ux_logfont(b + o, wide, FONT_UI_BOLD, 700); o += lf;
    WINT(T.border); WINT(18);
    ux_logfont(b + o, wide, FONT_UI_BOLD, 400); o += lf;
    WINT(17); WINT(T.menubar_h);
    ux_logfont(b + o, wide, FONT_UI, 400); o += lf;
    ux_logfont(b + o, wide, FONT_UI, 400); o += lf;
    ux_logfont(b + o, wide, FONT_UI, 400); o += lf;
    if (*(UINT *)b >= (UINT)(o + 4)) { *(int *)(b + o) = T.border; o += 4; }
    (void)ip; (void)ip2;
    #undef WINT
}
static void ux_fill_iconmetrics(void *p, bool wide) {
    uint8_t *b = p;
    if (!b || *(UINT *)b < (wide ? 108u : 76u)) return;
    *(int *)(b + 4) = 72; *(int *)(b + 8) = 72; *(int *)(b + 12) = 1;
    ux_logfont(b + 16, wide, FONT_UI, 400);
}
/* both A and W share everything except the non-client/icon LOGFONT width */
static BOOL spi_common(UINT a, UINT b, void *p, UINT f, bool wide) {
    bool send = (f & 2) != 0;                           /* SPIF_SENDCHANGE */
    switch (a) {
    case 0x0030: {                                      /* SPI_GETWORKAREA */
        if (!p) return 0;
        RECT32 *r = p; r->l = r->t = 0; r->r = SCREEN_W; r->b = SCREEN_H - T.taskbar_h;
        return 1;
    }
    case 0x002F: return 0;                              /* SPI_SETWORKAREA: taskbar determines it */
    case 0x0042: {                                      /* SPI_GETHIGHCONTRAST */
        if (!p) return 0;
        UINT cb = *(UINT *)p; DWORD *d = p;
        d[1] = (theme_high_contrast_active() ? 1u : 0u) | 2u | 4u | 0x40u;
        int psz = (P && P->wow) ? 4 : (int)sizeof(void *);
        if (cb >= (UINT)(8 + psz)) memset((uint8_t *)p + 8, 0, psz);
        return 1;
    }
    case 0x0043: {                                      /* SPI_SETHIGHCONTRAST */
        if (!p) return 0;
        UINT cb = *(UINT *)p; DWORD flags = ((DWORD *)p)[1];
        if (cb < (P && P->wow ? 12u : 12u)) return 0;
        bool on = (flags & 1) != 0;
        if (on != theme_high_contrast_active()) theme_high_contrast_set(on);
        if (send) ux_broadcast_msg(0x001A, 0x0043, 0);  /* WM_SETTINGCHANGE */
        return 1;
    }
    case 0x0044: if (!p) return 0; *(BOOL *)p = access_keyboard_pref || theme_high_contrast_active(); return 1;   /* GETKEYBOARDPREF */
    case 0x0045: access_set_keyboard_pref(b != 0); if (send) ux_broadcast_msg(0x001A, 0x0045, 0); return 1;   /* SETKEYBOARDPREF */
    case 0x0046: if (!p) return 0; *(BOOL *)p = tts_narrator ? 1 : 0; return 1;                                /* GETSCREENREADER */
    case 0x0047: {                                                                                              /* SETSCREENREADER */
        bool on = b != 0;
        if (on != tts_narrator) {
            tts_narrator = on; settings_set("tts_narrator", on ? "1" : "0"); settings_save();
            if (on) tts_speak("Narrator enabled.", &tts_settings);
        }
        if (send) ux_broadcast_msg(0x001A, 0x0047, 0);
        return 1;
    }
    case 0x0032: {                                      /* SPI_GETFILTERKEYS */
        if (!p) return 0;
        UINT cb = *(UINT *)p; DWORD *d = p;
        if (cb < 24) return 0;
        d[1] = (access_filter_keys ? 1u : 0u) | 2u | 4u | 0x40u;
        d[2] = access_filter_wait_ms; d[3] = access_filter_delay_ms;
        d[4] = access_filter_repeat_ms; d[5] = access_filter_bounce_ms;
        return 1;
    }
    case 0x0033: {                                      /* SPI_SETFILTERKEYS */
        if (!p) return 0;
        UINT cb = *(UINT *)p; DWORD *d = p;
        if (cb < 24) return 0;
        bool on = (d[1] & 1) != 0;
        access_filter_wait_ms = MIN(d[2], 5000u); access_filter_delay_ms = MIN(d[3], 5000u);
        access_filter_repeat_ms = MIN(d[4], 5000u); access_filter_bounce_ms = MIN(d[5], 5000u);
        { char n[16];
          snprintf(n, sizeof n, "%u", access_filter_wait_ms); settings_set("filter_wait", n);
          snprintf(n, sizeof n, "%u", access_filter_delay_ms); settings_set("filter_delay", n);
          snprintf(n, sizeof n, "%u", access_filter_repeat_ms); settings_set("filter_repeat", n);
          snprintf(n, sizeof n, "%u", access_filter_bounce_ms); settings_set("filter_bounce", n);
          settings_save();
        }
        access_set_filter(on);
        if (send) ux_broadcast_msg(0x001A, 0x0033, 0);
        return 1;
    }
    case 0x0034: {                                      /* SPI_GETTOGGLEKEYS */
        if (!p) return 0;
        if (*(UINT *)p < 8) return 0;
        ((DWORD *)p)[1] = (access_toggle_keys ? 1u : 0u) | 2u | 4u;
        return 1;
    }
    case 0x0035: {                                      /* SETTOGGLEKEYS */
        if (!p) return 0;
        if (*(UINT *)p < 8) return 0;
        access_set_toggle((((DWORD *)p)[1] & 1) != 0);
        if (send) ux_broadcast_msg(0x001A, 0x0035, 0);
        return 1;
    }
    case 0x0036: {                                      /* SPI_GETMOUSEKEYS */
        if (!p) return 0;
        UINT cb = *(UINT *)p; DWORD *d = p;
        if (cb < 28) return 0;
        d[1] = ux_mouseflags(); d[2] = 20; d[3] = 500; d[4] = 4; d[5] = d[6] = 0;
        return 1;
    }
    case 0x0037: {                                      /* SPI_SETMOUSEKEYS */
        if (!p) return 0;
        UINT cb = *(UINT *)p; DWORD *d = p;
        if (cb < 28) return 0;
        bool on = (d[1] & 1) != 0;
        extern bool mouse_keys_on; extern void mousekeys_set(bool on);
        if (on != mouse_keys_on) mousekeys_set(on);
        if (send) ux_broadcast_msg(0x001A, 0x0037, 0);
        return 1;
    }
    case 0x003A: {                                      /* SPI_GETSTICKYKEYS */
        if (!p) return 0;
        UINT cb = *(UINT *)p;
        if (cb < 8) return 0;
        ((DWORD *)p)[1] = access_sticky_flags();
        return 1;
    }
    case 0x003B: {                                      /* SPI_SETSTICKYKEYS */
        if (!p) return 0;
        if (*(UINT *)p < 8) return 0;
        access_set_sticky((((DWORD *)p)[1] & 1) != 0);
        if (send) ux_broadcast_msg(0x001A, 0x003B, 0);
        return 1;
    }
    case 0x001F:                                        /* SPI_GETICONTITLELOGFONT */
        if (!p) return 0;
        ux_logfont(p, wide, FONT_UI, 400);
        return 1;
    case 0x0029: if (!p) return 0; if (*(UINT *)p < (wide ? 504u : 344u)) return 0; ux_fill_nonclient(p, wide); return 1;   /* GETNONCLIENTMETRICS */
    case 0x002D: if (!p) return 0; if (*(UINT *)p < (wide ? 108u : 76u)) return 0; ux_fill_iconmetrics(p, wide); return 1; /* GETICONMETRICS */
    case 0x002B: {                                      /* GETMINIMIZEDMETRICS */
        if (!p) return 0; if (*(UINT *)p < 20) return 0;
        int *d = p; d[1] = 160; d[2] = 0; d[3] = 0; d[4] = 0; return 1;
    }
    case 0x0048: {                                      /* GETANIMATION */
        if (!p) return 0; if (*(UINT *)p < 8) return 0;
        ((int *)p)[1] = wm_animations ? 1 : 0; return 1;
    }
    case 0x0049: {                                      /* SETANIMATION */
        if (!p || *(UINT *)p < 8) return 0;
        wm_animations = ((int *)p)[1] != 0; wm_effects_changed(); settings_save();
        if (send) ux_broadcast_msg(0x001A, 0x0049, 0);
        return 1;
    }
    case 0x0026: if (p) *(BOOL *)p = 1; return 1;       /* GETDRAGFULLWINDOWS */
    case 0x004A: if (p) *(BOOL *)p = 1; return 1;       /* GETFONTSMOOTHING (grayscale AA always on) */
    case 0x0070: if (!p) return 0; *(int *)p = mouse_speed; return 1;   /* GETMOUSESPEED */
    case 0x0071: mouse_speed = CLAMP((int)b, 1, 10); { char n[16]; snprintf(n, sizeof n, "%d", mouse_speed); settings_set("mouse_speed", n); settings_save(); } return 1;   /* SETMOUSESPEED */
    case 0x0068: if (!p) return 0; *(UINT *)p = 3; return 1;             /* GETWHEELSCROLLLINES */
    case 0x1002: case 0x1004: case 0x1014: case 0x1016: /* menu/combobox/selection/tooltip animation */
        if (!p) return 0; *(BOOL *)p = wm_animations ? 1 : 0; return 1;
    case 0x1018: if (!p) return 0; *(BOOL *)p = (wm_animations && startmenu_animation == 2) ? 1 : 0; return 1;   /* TOOLTIPFADE */
    case 0x1012: if (!p) return 0; *(BOOL *)p = (wm_animations && startmenu_animation == 2) ? 1 : 0; return 1;   /* MENUFADE */
    case 0x100A: if (!p) return 0; *(BOOL *)p = access_keyboard_pref || theme_high_contrast_active(); return 1;   /* GETKEYBOARDCUES */
    case 0x100B: access_set_keyboard_pref(b != 0); if (send) ux_broadcast_msg(0x001A, 0x100B, 0); return 1;     /* SETKEYBOARDCUES */
    case 0x103E: if (!p) return 0; *(BOOL *)p = wm_animations ? 1 : 0; return 1;                                 /* GETUIEFFECTS */
    case 0x103F: wm_animations = b != 0; wm_effects_changed(); settings_save(); if (send) ux_broadcast_msg(0x001A, 0x103F, 0); return 1;   /* SETUIEFFECTS */
    case 0x1042: if (!p) return 0; *(BOOL *)p = wm_animations ? 1 : 0; return 1;                                 /* GETCLIENTAREAANIMATION */
    case 0x2006: if (!p) return 0; *(UINT *)p = 1; return 1;                                                     /* GETCARETWIDTH */
    case 0x2000: if (!p) return 0; *(UINT *)p = 0; return 1;                                                     /* GETFOREGROUNDLOCKTIMEOUT */
    case 0x1010: if (!p) return 0; *(BOOL *)p = 0; return 1;                                                     /* GETACTIVEWINDOWTRACKING */
    }
    return 0;
}
static BOOL WINAPI SystemParametersInfoA(UINT a, UINT b, void *p, UINT f) { return spi_common(a, b, p, f, false); }
static BOOL WINAPI SystemParametersInfoW(UINT a, UINT b, void *p, UINT f) { return spi_common(a, b, p, f, true); }

static void w32_ux_cleanup(w32_proc_t *p) {
    for (int i = 0; i < WINEV_HOOKS; i++) if (winev_hooks[i].used && winev_hooks[i].proc == p) {
        winev_hooks[i].used = false; winev_hooks[i].qh = winev_hooks[i].qt = 0;
    }
    for (int i = 0; i < 16; i++) if (ux_dpi_slots[i].proc == p) ux_dpi_slots[i].proc = NULL;
    for (unsigned i = 0; i < ARRAY_LEN(ux_themes); i++) if (ux_themes[i].magic == UXT_MAGIC && ux_themes[i].owner == p) ux_themes[i].magic = 0;
}


/* ---------------- dwmapi: composition queries backed by the OS theme ---------------- */
static LONG WINAPI DwmIsCompositionEnabled(BOOL *enabled) {
    if (!enabled) return (LONG)0x80070057u;
    *enabled = (theme_transparency && !T.classic) ? 1 : 0;
    return 0;
}
static LONG WINAPI DwmGetColorizationColor(DWORD *color, BOOL *opaque) {
    if (!color) return (LONG)0x80070057u;
    *color = 0xFF000000u | (T.select & 0xFFFFFFu);
    if (opaque) *opaque = 1;
    return 0;
}
static LONG WINAPI DwmExtendFrameIntoClientArea(HWND h, const void *margins) {
    (void)margins;
    if (!W((uintptr_t)h)) return (LONG)0x80070006u;
    return (LONG)(int32_t)0x80004001u;              /* per-window glass margins are not implemented */
}
static LONG WINAPI DwmSetWindowAttribute(HWND h, DWORD attr, const void *val, DWORD cb) {
    (void)attr; (void)val; (void)cb;
    if (!W((uintptr_t)h)) return (LONG)0x80070006u;
    return (LONG)(int32_t)0x80004001u;
}
static LONG WINAPI DwmGetWindowAttribute(HWND h, DWORD attr, void *out, DWORD cb) {
    if (!W((uintptr_t)h)) return (LONG)0x80070006u;
    if (!out) return (LONG)0x80070057u;
    if (attr == 9 && cb >= sizeof(RECT32)) { RECT32 r; if (!GetWindowRect(h, &r)) return (LONG)0x80004005u; memcpy(out, &r, sizeof r); return 0; }   /* EXTENDED_FRAME_BOUNDS */
    if (attr == 14 && cb >= 4) { *(DWORD *)out = 0; return 0; }    /* CLOAKED */
    if (attr == 1 && cb >= 4) { *(BOOL *)out = 1; return 0; }      /* NCRENDERING_ENABLED */
    return (LONG)(int32_t)0x80070032u;             /* E_PROPERTYNOTSUPPORTED */
}
static LONG WINAPI DwmFlush(void) { return 0; }

const w32_api_t winevent_api[] = {
    { "user32", "GetSystemMetricsForDpi", (void *)GetSystemMetricsForDpi },
    { "user32", "GetDpiForWindow", (void *)GetDpiForWindow },
    { "user32", "GetDpiForSystem", (void *)GetDpiForSystem },
    { "user32", "SetProcessDPIAware", (void *)SetProcessDPIAware },
    { "user32", "SetProcessDpiAwarenessContext", (void *)SetProcessDpiAwarenessContext },
    { "user32", "IsProcessDPIAware", (void *)IsProcessDPIAware },
    { "user32", "GetThreadDpiAwarenessContext", (void *)GetThreadDpiAwarenessContext },
    { "user32", "GetAwarenessFromDpiAwarenessContext", (void *)GetAwarenessFromDpiAwarenessContext },
    { "user32", "AreDpiAwarenessContextsEqual", (void *)AreDpiAwarenessContextsEqual },
    { "user32", "GetDpiFromDpiAwarenessContext", (void *)GetDpiFromDpiAwarenessContext },
    { "user32", "NotifyWinEvent", (void *)NotifyWinEvent },
    { "user32", "SetWinEventHook", (void *)SetWinEventHook },
    { "user32", "UnhookWinEvent", (void *)UnhookWinEvent },
    { "shcore", "SetProcessDpiAwareness", (void *)UxSetProcessDpiAwareness },
    { "shcore", "GetProcessDpiAwareness", (void *)UxGetProcessDpiAwareness },
    { "shlwapi", "SetProcessDpiAwareness", (void *)UxSetProcessDpiAwareness },
    { "shlwapi", "GetProcessDpiAwareness", (void *)UxGetProcessDpiAwareness },
    { "dwmapi", "DwmIsCompositionEnabled", (void *)DwmIsCompositionEnabled },
    { "dwmapi", "DwmGetColorizationColor", (void *)DwmGetColorizationColor },
    { "dwmapi", "DwmExtendFrameIntoClientArea", (void *)DwmExtendFrameIntoClientArea },
    { "dwmapi", "DwmSetWindowAttribute", (void *)DwmSetWindowAttribute },
    { "dwmapi", "DwmGetWindowAttribute", (void *)DwmGetWindowAttribute },
    { "dwmapi", "DwmFlush", (void *)DwmFlush },
    { NULL, NULL, NULL }
};
