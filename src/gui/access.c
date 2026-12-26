/* Accessibility input options (Ease of Access): Sticky Keys, Filter Keys and
 * Toggle Keys, plus the persisted "prefer keyboard" cue flag.
 *
 * The keyboard driver reports physical modifier state in key_event_t.mods. When
 * Sticky Keys is on, modifier presses are consumed here and turned into latched
 * (one-shot) or locked (sticky) modifiers which are merged into the next key. */
#include "kernel.h"
#include "wm.h"
#include "disk.h"
#include "access.h"

bool access_sticky_keys, access_filter_keys, access_toggle_keys, access_keyboard_pref;
uint32_t access_filter_wait_ms = 1000, access_filter_delay_ms = 0;
uint32_t access_filter_repeat_ms = 500, access_filter_bounce_ms = 300;

/* Sticky modifier bits: 0 LShift, 1 RShift, 2 LCtrl, 3 RCtrl, 4 LAlt, 5 RAlt */
static uint8_t sk_latch, sk_lock;
static bool caps_on, num_on;

/* Filter Keys per-key tracking (key codes are < 0x200: ASCII and KEY_*). */
#define ACCESS_KEYS 512
static uint32_t fk_up_at[ACCESS_KEYS], fk_repeat_at[ACCESS_KEYS];
static uint8_t fk_down[ACCESS_KEYS], fk_ok[ACCESS_KEYS];

static void reset_filter(void) {
    memset(fk_up_at, 0, sizeof fk_up_at);
    memset(fk_repeat_at, 0, sizeof fk_repeat_at);
    memset(fk_down, 0, sizeof fk_down);
    memset(fk_ok, 0, sizeof fk_ok);
}

void access_reset_state(void) {
    sk_latch = sk_lock = 0;
    caps_on = num_on = false;
    reset_filter();
}

static int geti(const char *k, int d) { const char *v = settings_get(k); return v ? atoi(v) : d; }

void access_load(void) {
    access_sticky_keys = geti("sticky_keys", 0) != 0;
    access_filter_keys = geti("filter_keys", 0) != 0;
    access_toggle_keys = geti("toggle_keys", 0) != 0;
    access_keyboard_pref = geti("keyboard_pref", 0) != 0;
    access_filter_wait_ms = (uint32_t)CLAMP(geti("filter_wait", 1000), 0, 5000);
    access_filter_delay_ms = (uint32_t)CLAMP(geti("filter_delay", 0), 0, 5000);
    access_filter_repeat_ms = (uint32_t)CLAMP(geti("filter_repeat", 500), 0, 5000);
    access_filter_bounce_ms = (uint32_t)CLAMP(geti("filter_bounce", 300), 0, 5000);
    access_reset_state();
}
void access_save(void) {
    char b[16];
    settings_set("sticky_keys", (snprintf(b, sizeof b, "%d", access_sticky_keys ? 1 : 0), b));
    settings_set("filter_keys", (snprintf(b, sizeof b, "%d", access_filter_keys ? 1 : 0), b));
    settings_set("toggle_keys", (snprintf(b, sizeof b, "%d", access_toggle_keys ? 1 : 0), b));
    settings_set("keyboard_pref", (snprintf(b, sizeof b, "%d", access_keyboard_pref ? 1 : 0), b));
    settings_set("filter_wait", (snprintf(b, sizeof b, "%u", access_filter_wait_ms), b));
    settings_set("filter_delay", (snprintf(b, sizeof b, "%u", access_filter_delay_ms), b));
    settings_set("filter_repeat", (snprintf(b, sizeof b, "%u", access_filter_repeat_ms), b));
    settings_set("filter_bounce", (snprintf(b, sizeof b, "%u", access_filter_bounce_ms), b));
}
void access_set_sticky(bool on) {
    access_sticky_keys = on; sk_latch = sk_lock = 0;
    settings_set("sticky_keys", on ? "1" : "0"); settings_save();
}
void access_set_filter(bool on) {
    access_filter_keys = on; reset_filter();
    settings_set("filter_keys", on ? "1" : "0"); settings_save();
}
void access_set_toggle(bool on) {
    access_toggle_keys = on;
    settings_set("toggle_keys", on ? "1" : "0"); settings_save();
}
void access_set_keyboard_pref(bool on) {
    access_keyboard_pref = on;
    settings_set("keyboard_pref", on ? "1" : "0"); settings_save();
}

/* SKF_* flags (winuser.h). */
static const uint32_t sk_latched_flags[6] = { 0x01000000u, 0x02000000u, 0x04000000u, 0x08000000u, 0x10000000u, 0x20000000u };
static const uint32_t sk_locked_flags[6]  = { 0x00010000u, 0x00020000u, 0x00040000u, 0x00080000u, 0x00100000u, 0x00200000u };
uint32_t access_sticky_flags(void) {
    uint32_t f = 0x2u | 0x4u | 0x40u;             /* AVAILABLE | HOTKEYACTIVE | AUDIBLEFEEDBACK */
    if (access_sticky_keys) f |= 0x1u;            /* STICKYKEYSON */
    for (int i = 0; i < 6; i++) {
        if (sk_latch & (1u << i)) f |= sk_latched_flags[i];
        if (sk_lock & (1u << i)) f |= sk_locked_flags[i];
    }
    return f;
}

static int sticky_mod_index(int key) {
    switch (key) {
    case KEY_LSHIFT: return 0; case KEY_RSHIFT: return 1;
    case KEY_LCTRL: return 2;
    case KEY_LALT: return 4;
    }
    return -1;
}
static int sticky_mods(void) {
    uint8_t all = (uint8_t)(sk_latch | sk_lock);
    int m = 0;
    if (all & 0x03) m |= MOD_SHIFT;
    if (all & 0x0C) m |= MOD_CTRL;
    if (all & 0x30) m |= MOD_ALT;
    return m;
}
static void sticky_beep(int kind) {
    /* distinct clicks for latch, lock and unlock */
    speaker_beep(kind == 1 ? 1400 : kind == 2 ? 1800 : 900, 45);
}
/* map a US-layout character between unshifted and shifted forms */
static char shift_char(char c, bool want_shift) {
    static const char lo[] = "`1234567890-=[]\\;',./";
    static const char hi[] = "~!@#$%^&*()_+{}|:\"<>?";
    if (c >= 'a' && c <= 'z') return want_shift ? (char)(c - 32) : c;
    if (c >= 'A' && c <= 'Z') return want_shift ? c : (char)(c + 32);
    for (int i = 0; lo[i]; i++) {
        if (c == lo[i]) return want_shift ? hi[i] : c;
        if (c == hi[i]) return want_shift ? c : lo[i];
    }
    return c;
}

bool access_key(key_event_t *e) {
    if (!e) return false;
    int idx = (int)((uint32_t)e->key & (ACCESS_KEYS - 1));

    if (access_filter_keys) {
        uint32_t now = timer_ticks();
        if (e->pressed) {
            if (!fk_down[idx]) {
                if (fk_up_at[idx] && access_filter_bounce_ms && now - fk_up_at[idx] < access_filter_bounce_ms) {
                    fk_ok[idx] = 0;
                    return true;                       /* bounce / chatter */
                }
                fk_down[idx] = 1; fk_ok[idx] = 1; fk_repeat_at[idx] = now;
            } else {
                if (access_filter_repeat_ms && now - fk_repeat_at[idx] < access_filter_repeat_ms) return true;
                fk_repeat_at[idx] = now;
            }
        } else {
            fk_down[idx] = 0; fk_up_at[idx] = now ? now : 1;
            if (!fk_ok[idx]) { fk_ok[idx] = 0; return true; }
            fk_ok[idx] = 0;
        }
    }

    if (access_toggle_keys && e->pressed) {
        if (e->key == KEY_CAPS) { caps_on = !caps_on; speaker_beep(caps_on ? 1800 : 900, 70); }
        else if (e->key == KEY_NUMLOCK) { num_on = !num_on; speaker_beep(num_on ? 1800 : 900, 70); }
    }

    if (access_sticky_keys) {
        int mi = sticky_mod_index(e->key);
        if (mi >= 0) {
            if (!e->pressed) return true;
            uint8_t bit = (uint8_t)(1u << mi);
            if (sk_lock & bit) { sk_lock &= (uint8_t)~bit; sticky_beep(3); }
            else if (sk_latch & bit) { sk_latch &= (uint8_t)~bit; sk_lock |= bit; sticky_beep(2); }
            else { sk_latch |= bit; sticky_beep(1); }
            return true;
        }
        int eff = (e->mods & ~(MOD_SHIFT | MOD_CTRL | MOD_ALT)) | sticky_mods();
        bool raw_shift = (e->mods & MOD_SHIFT) != 0, new_shift = (eff & MOD_SHIFT) != 0;
        if (raw_shift != new_shift && e->ch > 0 && e->ch < 127) {
            char oldch = e->ch;
            char c = shift_char(oldch, false);
            if (new_shift) c = shift_char(c, true);
            e->ch = c;
            if (e->key == (int)(unsigned char)oldch) e->key = (unsigned char)c;
        }
        e->mods = eff;
        if (e->pressed) sk_latch = 0;               /* one-shot modifiers are used up */
    }
    return false;
}
