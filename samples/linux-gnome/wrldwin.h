/* /dev/wrld/window: a desktop window for Linux programs on THE WRLD OS.
 *
 *   int fd = open("/dev/wrld/window", O_RDWR | O_CLOEXEC);
 *   struct wrldwin_create c = { 640, 480, WRLDWIN_RESIZABLE, "Title" };
 *   ioctl(fd, WRLDWIN_CREATE, &c);
 *   uint32_t *px = mmap(NULL, 640 * 480 * 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
 *   ... draw 0xAARRGGBB pixels (Cairo's CAIRO_FORMAT_ARGB32, stride width * 4) ...
 *   ioctl(fd, WRLDWIN_PRESENT, 0);
 *   struct wrldwin_event ev[16]; read(fd, ev, sizeof ev);   (poll/epoll work too)
 *
 * After a WRLDWIN_EV_RESIZE, call WRLDWIN_RESIZE with the new size and mmap again.
 * read() returns 0 once the window is gone. */
#ifndef WRLDWIN_H
#define WRLDWIN_H
#include <stdint.h>

#define WRLDWIN_CREATE  0x57A1
#define WRLDWIN_PRESENT 0x57A2
#define WRLDWIN_RESIZE  0x57A3
#define WRLDWIN_TITLE   0x57A4
#define WRLDWIN_INFO    0x57A5
#define WRLDWIN_SETSIZE 0x57A6   /* struct wrldwin_size: resize the window itself (and the buffer; mmap again) */
#define WRLDWIN_ACTION  0x57A7   /* WRLDWIN_DO_*: start a move or resize while the mouse button is held, ... */
#define WRLDWIN_SCREEN  0x57A8   /* struct wrldwin_screen: the desktop's size and the window's state (any fd) */
#define WRLDWIN_OPEN    0x57A9   /* char path[512]: THE WRLD OS opens the file or folder (a Linux path) */
#define WRLDWIN_CLIP_SET 0x57AA  /* struct wrldwin_clip: the system clipboard's text becomes this */
#define WRLDWIN_CLIP_GET 0x57AB  /* struct wrldwin_clip: copies the clipboard's text, returns its length */
#define WRLDWIN_DROP_GET 0x57AC  /* struct wrldwin_clip: the files of the last drop (text/uri-list) */
#define WRLDWIN_CHROME   0x57AD  /* struct wrldwin_chrome: native WRLD OS browser chrome state */
#define WRLDWIN_RESIZABLE 1
#define WRLDWIN_FRAMELESS 2      /* no system frame: the program draws its own, alpha 0 pixels are see-through */
#define WRLDWIN_NATIVE_CHROME 4  /* the OS draws the browser chrome and the program supplies page pixels/state */

/* Native WRLD OS browser chrome geometry (client pixels, below the OS menu bar). */
#define WRLDWIN_CHROME_TOP    64   /* toolbar + tab row */
#define WRLDWIN_CHROME_STATUS 22   /* status bar */
#define WRLDWIN_CHROME_SB     16   /* native vertical scroll bar */
#define WRLDWIN_CHROME_FIND   26   /* native find bar, when open */
#define WRLDWIN_CHROME_TABS   16

#define WRLDWIN_CHROME_MAGIC   0x57434852u   /* "WCHR" */
#define WRLDWIN_CHROME_VERSION 2u            /* v2: image_url, download speed/ETA/autoclose */

/* wrldwin_chrome.flags */
#define WRLDWIN_CF_CAN_BACK  1u
#define WRLDWIN_CF_CAN_FWD   2u
#define WRLDWIN_CF_LOADING   4u
#define WRLDWIN_CF_SECURE    8u
#define WRLDWIN_CF_LOCAL     16u
#define WRLDWIN_CF_MOBILE    32u
#define WRLDWIN_CF_OFFLINE   64u
#define WRLDWIN_CF_TAB_ACTIVE 128u
#define WRLDWIN_CF_PAGE_INPUT 256u  /* the page has a focused form control that keeps its keys */
#define WRLDWIN_CF_UNRESPONSIVE 512u /* the page's web process stopped responding */

struct wrldwin_chrome_tab {
    char title[96];
    uint32_t flags;
};

struct wrldwin_chrome {
    uint32_t magic, version, size;
    uint32_t flags;
    int32_t  curtab, ntabs, zoom;
    char url[1024];
    char status[256];
    char hover_url[1024];
    char title[128];
    struct wrldwin_chrome_tab tabs[WRLDWIN_CHROME_TABS];
    int32_t scroll_y, scroll_h, scroll_vis;
    uint32_t dl_active, dl_asking, dl_done, dl_failed, dl_mode, dl_pct;
    uint64_t dl_size, dl_got;
    char dl_name[128], dl_host[128], dl_type[96], dl_dest[512], dl_error[192];
    char find_status[128];
    char image_url[1024];       /* hit-test image URI under the pointer, or empty */
    uint32_t dl_speed;          /* download transfer speed in bytes per second */
    int32_t  dl_eta;            /* seconds remaining, -1 when unknown */
    uint32_t dl_autoclose;      /* close the download dialog when a Save-mode download completes */
};
#define WRLDWIN_DO_MOVE 1
#define WRLDWIN_DO_RESIZE(edges) (2 | ((edges) << 8))   /* edges: 1 left, 2 right, 4 top, 8 bottom */
#define WRLDWIN_DO_MINIMIZE 3
#define WRLDWIN_DO_MAXIMIZE 4
#define WRLDWIN_DO_RESTORE 5

struct wrldwin_create { int32_t width, height; uint32_t flags; char title[100]; };
struct wrldwin_size { int32_t width, height; };
struct wrldwin_info { int32_t width, height, buf_width, buf_height; };
struct wrldwin_screen { int32_t width, height, maximized, minimized; };
struct wrldwin_clip { uint64_t buf; uint32_t len; uint32_t gen; };   /* gen: CLIP_GET sets it; it changes with the clipboard */

enum { WRLDWIN_EV_MOTION = 1, WRLDWIN_EV_BUTTON_DOWN, WRLDWIN_EV_BUTTON_UP, WRLDWIN_EV_WHEEL,
       WRLDWIN_EV_KEY_DOWN, WRLDWIN_EV_KEY_UP, WRLDWIN_EV_RESIZE, WRLDWIN_EV_CLOSE, WRLDWIN_EV_LEAVE,
       WRLDWIN_EV_ACTIVE /* code: 1 the window is active, 0 not (or minimized) */,
       WRLDWIN_EV_DROP /* files were dropped at x, y: WRLDWIN_DROP_GET */ };
/* button: 1 left, 2 middle, 3 right; wheel: code is the step (negative = up);
 * keys: code is THE WRLD OS key (ASCII, or 0x100 + Esc, Backspace, Tab, Enter...), ch the character;
 * resize: x, y are the new client size; close: the user clicked the close button (a second
 * click closes the window whatever the program does) */
struct wrldwin_event { uint32_t type; int32_t x, y; uint32_t code; uint32_t ch; uint32_t mods; };
#define WRLDWIN_KEY_ESC 0x100
#define WRLDWIN_KEY_BACKSPACE 0x101
#define WRLDWIN_KEY_ENTER 0x103
#endif
