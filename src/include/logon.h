#ifndef LOGON_H
#define LOGON_H
/* Logon screen rendering & previews.
 * The .WRLDLOGON file format and skin catalog live in src/wrldlogon/ (wrldlogon.h). */
#include "gfx.h"
#include "wrldlogon.h"

/* Rendering. The screen and the previews in the two apps share this code. */
enum { HIT_NONE, HIT_USER, HIT_POWER, HIT_HELP, HIT_GUEST, HIT_SIGNIN, HIT_PW,
       HIT_NEXT_SKIN, HIT_HELP_CLOSE, HIT_HINT, HIT_CANCEL, HIT_COUNT };
typedef struct {
    int hot;                        /* HIT_* under the pointer */
    bool selected;                  /* sign-in: the user's panel is open */
    bool ask_pw;                    /* classic: the password box is showing */
    int pw_len;
    bool bad_pw;
    bool logging_in;
    int frame;
    bool help;                      /* the Help and Settings panel */
    bool hint;                      /* classic: the password hint balloon ("?") */
    const char *notice;
    bool preview;                   /* no live clock: a fixed time */
    rect_t hit[HIT_COUNT];          /* filled in by logon_render; w = 0 when absent */
} logon_state_t;
void logon_render(canvas_t *c, const logon_skin_t *s, logon_state_t *st);
void logon_background(canvas_t *c, const logon_skin_t *s);   /* just the background */
void logon_backgrounds_release(void);                        /* free the full-screen background cache */
/* render a skin at a virtual size and shrink it into r of dst (area-averaged) */
void logon_preview(canvas_t *dst, rect_t r, const logon_skin_t *s, int vw, int vh);
void logon_fullscreen_preview(const logon_skin_t *s);         /* until a click or key */
void canvas_shrink_into(canvas_t *dst, rect_t r, canvas_t *src);

void logonmaker_open(const char *skin);     /* Logon Skin Maker; NULL = a new skin */
void logonthemer_open(void);                /* Logon Skin Themer */
#endif
