#ifndef WRLDLOGON_H
#define WRLDLOGON_H
/* .WRLDLOGON file format codebase:
 * Parses, validates, serializes, deletes and catalogs logon skin files
 * (C:\WRLD\Resources\Logon Skins\*.wrldlogon). Completely separate from
 * desktop visual styles (src/wrldstyle/) and logon screen rendering (src/gui/logon_theme.c). */
#include "gfx.h"

#define LOGON_SKIN_DIR "C:\\WRLD\\Resources\\Logon Skins"
#define LOGON_SKIN_EXT "wrldlogon"
#define LOGON_DEFAULT_SKIN "Sign In"

enum { LOGON_LAYOUT_SIGNIN, LOGON_LAYOUT_CLASSIC, LOGON_LAYOUT_AURORA, LOGON_LAYOUT_BLUE, LOGON_LAYOUT_GALAXY, LOGON_LAYOUT_COUNT };

/* Colour roles, in file order; names are the keys in [Colors]. */
enum {
    LC_BG_TOP, LC_BG_BOTTOM, LC_GLOW1, LC_GLOW2, LC_GLOW3, LC_ACCENT,
    LC_TEXT, LC_SUBTEXT, LC_PANEL_TOP, LC_PANEL_BOTTOM, LC_PANEL_TEXT,
    LC_BUTTON_TOP, LC_BUTTON_BOTTOM, LC_BUTTON_TEXT, LC_COUNT
};

typedef struct {
    char file[64];                  /* file name without extension */
    char name[48], desc[128];
    int layout;
    char title[48], subtitle[80], brand[32], image[160];
    uint32_t col[LC_COUNT];
    bool show_clock, show_guest, show_help, show_globe;
    bool builtin;                   /* shipped with the system: Themer will not delete it */
} logon_skin_t;

const char *logon_color_key(int role);                  /* "bg_top" ... */
const char *logon_color_label(int role, int layout);    /* NULL: the layout does not use it */
const char *logon_layout_name(int layout);              /* "Sign-in screen", "Classic (XP)", "THE WRLD OS Aurora", "THE WRLD OS Blue", "THE WRLD OS Galaxy" */

void logon_skin_defaults(logon_skin_t *s, int layout);
void logon_skins_load(void);                            /* (re)scan LOGON_SKIN_DIR */
int logon_skin_count(void);
const logon_skin_t *logon_skin_get(int i);
int logon_skin_find(const char *name);                  /* file or display name; -1 if none */
int logon_skin_current_index(void);
const logon_skin_t *logon_skin_current(void);
void logon_skin_set_current(const char *file);          /* saved in the settings */
bool logon_skin_save(const logon_skin_t *s);            /* writes LOGON_SKIN_DIR\<file>.wrldlogon */
bool logon_skin_delete(const char *file);

#endif
