/* Shared window, input, timing and pixel-pushing code for the WRLD OS
 * Linux-layer emulator frontends (wrldnes and wrldmgba).
 *
 * A frontend draws into /dev/wrld/window's shared ARGB pixels, receives mouse,
 * keyboard, activation, resize and close events through poll()/read(), and
 * paces 60 Hz frames with CLOCK_MONOTONIC.  While the window is not active the
 * frontend blocks in poll() so a minimized emulator costs no CPU. */
#ifndef WRLD_EMU_COMMON_H
#define WRLD_EMU_COMMON_H

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "../linux-gnome/wrldwin.h"

/* The WRLD OS key codes (src/include/kernel.h); ASCII characters use their
 * character code, extended keys start at 0x100. */
enum {
    WK_ESC = 0x100, WK_BACKSPACE, WK_TAB, WK_ENTER, WK_LCTRL, WK_LSHIFT, WK_RSHIFT,
    WK_LALT, WK_CAPS, WK_F1, WK_F2, WK_F3, WK_F4, WK_F5, WK_F6, WK_F7, WK_F8,
    WK_F9, WK_F10, WK_F11, WK_F12, WK_UP, WK_DOWN, WK_LEFT, WK_RIGHT,
    WK_HOME, WK_END, WK_PGUP, WK_PGDN, WK_INSERT, WK_DELETE, WK_WIN, WK_MENU, WK_NUMLOCK
};

#define EMU_KEY_MAX 512
typedef struct {
    unsigned char down[EMU_KEY_MAX];
} emu_keys_t;

typedef struct {
    int fd;
    int w, h;
    uint32_t *px;
    int running;
    int active;
    int activated;
    int clear_bg;               /* clear once after a resize / before the first frame */
} emu_win_t;

typedef void (*emu_key_fn)(void *ctx, const struct wrldwin_event *ev, int down);

/* Open Sound System ioctls understood by /dev/dsp on THE WRLD OS. */
#define EMU_OSS_AFMT_S16_LE 0x10
#define EMU_OSS_SNDCTL_DSP_SYNC 0x5001
#define EMU_OSS_SNDCTL_DSP_SPEED 0xC0045002
#define EMU_OSS_SNDCTL_DSP_SETFMT 0xC0045005
#define EMU_OSS_SNDCTL_DSP_CHANNELS 0xC0045006

static int emu_write_all(int fd, const void *buf, size_t n) {
    const uint8_t *p = (const uint8_t *)buf;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        p += (size_t)w;
        n -= (size_t)w;
    }
    return 0;
}

/* Open /dev/dsp as 16-bit stereo at the given rate; -1 when there is no sound device. */
static int emu_audio_open(int sample_rate) {
    int fd = open("/dev/dsp", O_WRONLY);
    if (fd < 0) return -1;
    int fmt = EMU_OSS_AFMT_S16_LE, ch = 2, rate = sample_rate;
    if (ioctl(fd, EMU_OSS_SNDCTL_DSP_SETFMT, &fmt) < 0 ||
        ioctl(fd, EMU_OSS_SNDCTL_DSP_CHANNELS, &ch) < 0 ||
        ioctl(fd, EMU_OSS_SNDCTL_DSP_SPEED, &rate) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int emu_key_code(uint32_t code) {
    if (code >= 'a' && code <= 'z') code -= ('a' - 'A');
    return code < EMU_KEY_MAX ? (int)code : -1;
}

static int emu_key_down(const emu_keys_t *k, int code) {
    int c = emu_key_code((uint32_t)code);
    return c >= 0 && k->down[c];
}

static int emu_any_down(const emu_keys_t *k, int a, int b) {
    return emu_key_down(k, a) || (b && emu_key_down(k, b));
}

static void emu_keys_event(emu_keys_t *k, const struct wrldwin_event *ev) {
    int c = emu_key_code(ev->code);
    if (c >= 0) k->down[c] = ev->type == WRLDWIN_EV_KEY_DOWN;
}

static double emu_now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static int emu_win_resize(emu_win_t *g, int w, int h) {
    if (w <= 0 || h <= 0) return -1;
    struct wrldwin_size sz = { w, h };
    if (ioctl(g->fd, WRLDWIN_RESIZE, &sz) != 0) return -1;
    if (g->px && g->px != MAP_FAILED) munmap(g->px, (size_t)g->w * (size_t)g->h * 4);
    g->w = w;
    g->h = h;
    g->px = mmap(NULL, (size_t)w * (size_t)h * 4, PROT_READ | PROT_WRITE, MAP_SHARED, g->fd, 0);
    if (g->px == MAP_FAILED) { g->px = NULL; return -1; }
    g->clear_bg = 1;
    return 0;
}

static int emu_win_open(emu_win_t *g, int w, int h, const char *title) {
    memset(g, 0, sizeof *g);
    g->fd = -1;
    g->running = 1;
    g->active = 1;
    g->fd = open("/dev/wrld/window", O_RDWR | O_CLOEXEC);
    if (g->fd < 0) { perror("open /dev/wrld/window"); return -1; }
    struct wrldwin_create c;
    memset(&c, 0, sizeof c);
    c.width = w;
    c.height = h;
    c.flags = WRLDWIN_RESIZABLE;
    const char *t = title ? title : "WRLD emulator";
    size_t tl = strlen(t);
    if (tl > sizeof c.title - 1) tl = sizeof c.title - 1;
    memcpy(c.title, t, tl);
    c.title[tl] = 0;
    if (ioctl(g->fd, WRLDWIN_CREATE, &c) != 0) { perror("WRLDWIN_CREATE"); close(g->fd); g->fd = -1; return -1; }
    g->w = w;
    g->h = h;
    g->px = mmap(NULL, (size_t)w * (size_t)h * 4, PROT_READ | PROT_WRITE, MAP_SHARED, g->fd, 0);
    if (g->px == MAP_FAILED) { perror("mmap"); close(g->fd); g->fd = -1; g->px = NULL; return -1; }
    g->clear_bg = 1;
    return 0;
}

static void emu_win_close(emu_win_t *g) {
    if (g->px && g->px != MAP_FAILED) munmap(g->px, (size_t)g->w * (size_t)g->h * 4);
    g->px = NULL;
    if (g->fd >= 0) close(g->fd);
    g->fd = -1;
    g->running = 0;
}

static void emu_present(emu_win_t *g) {
    if (g->fd >= 0) ioctl(g->fd, WRLDWIN_PRESENT, 0);
}

/* Wait for events at most timeout_ms (-1 blocks), then apply every queued
 * event.  Returns -1 when the window is gone or resizing failed. */
static int emu_process_events(emu_win_t *g, emu_keys_t *keys, int timeout_ms, emu_key_fn cb, void *ctx) {
    struct pollfd pf;
    pf.fd = g->fd;
    pf.events = POLLIN;
    pf.revents = 0;
    int pr = poll(&pf, 1, timeout_ms);
    if (pr < 0) return errno == EINTR ? 0 : -1;
    if (pr == 0) return 0;
    if (!(pf.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) return 0;
    struct wrldwin_event ev[32];
    ssize_t n = read(g->fd, ev, sizeof ev);
    if (n <= 0) { g->running = 0; return -1; }
    for (int i = 0; i < (int)(n / (ssize_t)sizeof ev[0]); i++) {
        switch (ev[i].type) {
        case WRLDWIN_EV_CLOSE:
            g->running = 0;
            break;
        case WRLDWIN_EV_KEY_DOWN:
        case WRLDWIN_EV_KEY_UP: {
            int down = ev[i].type == WRLDWIN_EV_KEY_DOWN;
            emu_keys_event(keys, &ev[i]);
            if (down && ev[i].code == WK_ESC) g->running = 0;
            if (cb) cb(ctx, &ev[i], down);
            break;
        }
        case WRLDWIN_EV_RESIZE:
            if (ev[i].x > 0 && ev[i].y > 0 && emu_win_resize(g, ev[i].x, ev[i].y) != 0) {
                g->running = 0;
                return -1;
            }
            break;
        case WRLDWIN_EV_ACTIVE:
            g->active = ev[i].code != 0;
            if (g->active) g->activated = 1;
            break;
        default:
            break;
        }
    }
    return 0;
}

/* Wait for the next emulated video frame.  Returns 1 when the caller should
 * run a frame, 0 after handling an event, and -1 when the window closed.
 * While inactive (minimized or another window focused) it blocks in poll(). */
static int emu_wait_frame(emu_win_t *g, emu_keys_t *keys, double *next, double fps, emu_key_fn cb, void *ctx) {
    /* Drain events without waiting. The kernel's poll() wakes in 1 ms steps,
     * so using it as the frame timer costs ~1000 wakeups/s per emulator even
     * while minimized. nanosleep() sleeps until the next frame in one go. */
    if (emu_process_events(g, keys, 0, cb, ctx) < 0 || !g->running) return -1;
    double now = emu_now_s();
    if (!g->active) {
        *next = 0.0;
        struct timespec ts = { 0, 16 * 1000000L };
        nanosleep(&ts, NULL);
        return 0;
    }
    if (*next <= 0.0 || g->activated) { *next = now; g->activated = 0; }
    if (now + 0.0005 < *next) {
        double wait = *next - now;
        struct timespec ts;
        ts.tv_sec = (time_t)wait;
        ts.tv_nsec = (long)((wait - (double)ts.tv_sec) * 1e9);
        if (ts.tv_nsec < 0) ts.tv_nsec = 0;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
        if (emu_process_events(g, keys, 0, cb, ctx) < 0 || !g->running) return -1;
        if (!g->active) { *next = 0.0; return 0; }
        now = emu_now_s();
        if (now + 0.0005 < *next) return 0;
    }
    *next += 1.0 / fps;
    /* Drop missed frame debt after a stall instead of running back-to-back
     * frames at 100% CPU trying to catch up. */
    if (*next < now - 2.0 / fps) *next = now + 1.0 / fps;
    return 1;
}

static void emu_clear_argb(emu_win_t *g, uint32_t color) {
    if (!g->px || g->w <= 0 || g->h <= 0) return;
    size_t n = (size_t)g->w * (size_t)g->h;
    uint32_t *d = g->px;
    for (size_t i = 0; i < n; i++) d[i] = color;
}

/* Push indexed 8-bit pixels through a palette (pal[src & mask]), aspect-preserving
 * nearest-neighbour with integer scaling when the window is large enough. */
static void emu_present_lut8(emu_win_t *g, const uint8_t *src, const uint32_t *pal, int sw, int sh, int mask) {
    if (!g->px || !src || sw <= 0 || sh <= 0 || g->w <= 0 || g->h <= 0) return;
    uint32_t *dst = g->px;
    int dw = g->w, dh = g->h;
    if (g->clear_bg) { emu_clear_argb(g, 0xFF101010u); g->clear_bg = 0; }
    int scale = dw / sw;
    int sy = dh / sh;
    if (sy < scale) scale = sy;
    if (scale >= 1) {
        int ow = sw * scale, oh = sh * scale;
        int ox = (dw - ow) / 2, oy = (dh - oh) / 2;
        for (int y = 0; y < sh; y++) {
            const uint8_t *srow = src + (size_t)y * sw;
            uint32_t *drow = dst + (size_t)(oy + y * scale) * dw + ox;
            if (scale == 1) {
                for (int x = 0; x < sw; x++) drow[x] = pal[srow[x] & mask];
            } else {
                for (int x = 0; x < sw; x++) {
                    uint32_t c = pal[srow[x] & mask];
                    uint32_t *p = drow + (size_t)x * scale;
                    for (int k = 0; k < scale; k++) p[k] = c;
                }
            }
            for (int k = 1; k < scale; k++)
                memcpy(dst + (size_t)(oy + y * scale + k) * dw + ox, drow, (size_t)ow * 4);
        }
    } else {
        int dw2, dh2;
        if ((long long)dw * sh <= (long long)dh * sw) {
            dw2 = dw; dh2 = (int)((long long)dw * sh / sw); if (dh2 < 1) dh2 = 1;
        } else {
            dh2 = dh; dw2 = (int)((long long)dh * sw / sh); if (dw2 < 1) dw2 = 1;
        }
        int ox = (dw - dw2) / 2, oy = (dh - dh2) / 2;
        for (int y = 0; y < dh2; y++) {
            int srow_y = (int)((long long)y * sh / dh2);
            const uint8_t *srow = src + (size_t)srow_y * sw;
            uint32_t *drow = dst + (size_t)(oy + y) * dw + ox;
            int sx = 0, err = 0;
            for (int x = 0; x < dw2; x++) {
                drow[x] = pal[srow[sx] & mask];
                err += sw;
                while (err >= dw2) { err -= dw2; sx++; }
            }
        }
    }
}

/* Push 0xAARRGGBB pixels, aspect-preserving nearest-neighbour with integer
 * scaling when the window is large enough for pixel-perfect output. */
static void emu_present_rgb32_stride(emu_win_t *g, const uint32_t *src, int sw, int sh, int stride) {
    if (!g->px || sw <= 0 || sh <= 0 || g->w <= 0 || g->h <= 0) return;
    uint32_t *dst = g->px;
    int dw = g->w, dh = g->h;
    if (g->clear_bg) { emu_clear_argb(g, 0xFF101010u); g->clear_bg = 0; }
    int scale = dw / sw;
    int sy = dh / sh;
    if (sy < scale) scale = sy;
    if (scale >= 1) {
        int ow = sw * scale, oh = sh * scale;
        int ox = (dw - ow) / 2, oy = (dh - oh) / 2;
        for (int y = 0; y < sh; y++) {
            const uint32_t *srow = src + (size_t)y * stride;
            uint32_t *drow = dst + (size_t)(oy + y * scale) * dw + ox;
            if (scale == 1) {
                for (int x = 0; x < sw; x++) drow[x] = srow[x] | 0xFF000000u;
            } else {
                for (int x = 0; x < sw; x++) {
                    uint32_t c = srow[x] | 0xFF000000u;
                    uint32_t *p = drow + (size_t)x * scale;
                    for (int k = 0; k < scale; k++) p[k] = c;
                }
            }
            for (int k = 1; k < scale; k++)
                memcpy(dst + (size_t)(oy + y * scale + k) * dw + ox, drow, (size_t)ow * 4);
        }
    } else {
        int dw2, dh2;
        if ((long long)dw * sh <= (long long)dh * sw) {
            dw2 = dw; dh2 = (int)((long long)dw * sh / sw); if (dh2 < 1) dh2 = 1;
        } else {
            dh2 = dh; dw2 = (int)((long long)dh * sw / sh); if (dw2 < 1) dw2 = 1;
        }
        int ox = (dw - dw2) / 2, oy = (dh - dh2) / 2;
        for (int y = 0; y < dh2; y++) {
            int srow_y = (int)((long long)y * sh / dh2);
            const uint32_t *srow = src + (size_t)srow_y * stride;
            uint32_t *drow = dst + (size_t)(oy + y) * dw + ox;
            int sx = 0, err = 0;
            for (int x = 0; x < dw2; x++) {
                drow[x] = srow[sx] | 0xFF000000u;
                err += sw;
                while (err >= dw2) { err -= dw2; sx++; }
            }
        }
    }
}
static void emu_present_rgb32(emu_win_t *g, const uint32_t *src, int sw, int sh) {
    emu_present_rgb32_stride(g, src, sw, sh, sw);
}

static inline uint32_t emu_rgb565_to_argb(uint16_t c) {
    uint32_t r = (c >> 11) & 0x1Fu;
    uint32_t g = (c >> 5) & 0x3Fu;
    uint32_t b = c & 0x1Fu;
    r = (r << 3) | (r >> 2);
    g = (g << 2) | (g >> 4);
    b = (b << 3) | (b >> 2);
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void emu_present_rgb565(emu_win_t *g, const uint16_t *src, int sw, int sh, int stride) {
    if (!g->px || sw <= 0 || sh <= 0 || g->w <= 0 || g->h <= 0) return;
    uint32_t *dst = g->px;
    int dw = g->w, dh = g->h;
    if (g->clear_bg) { emu_clear_argb(g, 0xFF101010u); g->clear_bg = 0; }
    int scale = dw / sw;
    int sy = dh / sh;
    if (sy < scale) scale = sy;
    if (scale >= 1) {
        int ow = sw * scale, oh = sh * scale;
        int ox = (dw - ow) / 2, oy = (dh - oh) / 2;
        for (int y = 0; y < sh; y++) {
            const uint16_t *srow = src + (size_t)y * stride;
            uint32_t *drow = dst + (size_t)(oy + y * scale) * dw + ox;
            if (scale == 1) {
                for (int x = 0; x < sw; x++) drow[x] = emu_rgb565_to_argb(srow[x]);
            } else {
                for (int x = 0; x < sw; x++) {
                    uint32_t c = emu_rgb565_to_argb(srow[x]);
                    uint32_t *p = drow + (size_t)x * scale;
                    for (int k = 0; k < scale; k++) p[k] = c;
                }
            }
            for (int k = 1; k < scale; k++)
                memcpy(dst + (size_t)(oy + y * scale + k) * dw + ox, drow, (size_t)ow * 4);
        }
    } else {
        int dw2, dh2;
        if ((long long)dw * sh <= (long long)dh * sw) {
            dw2 = dw; dh2 = (int)((long long)dw * sh / sw); if (dh2 < 1) dh2 = 1;
        } else {
            dh2 = dh; dw2 = (int)((long long)dh * sw / sh); if (dw2 < 1) dw2 = 1;
        }
        int ox = (dw - dw2) / 2, oy = (dh - dh2) / 2;
        for (int y = 0; y < dh2; y++) {
            int srow_y = (int)((long long)y * sh / dh2);
            const uint16_t *srow = src + (size_t)srow_y * stride;
            uint32_t *drow = dst + (size_t)(oy + y) * dw + ox;
            int sx = 0, err = 0;
            for (int x = 0; x < dw2; x++) {
                drow[x] = emu_rgb565_to_argb(srow[sx]);
                err += sw;
                while (err >= dw2) { err -= dw2; sx++; }
            }
        }
    }
}

static void *emu_read_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    long pos = ftell(fp);
    if (pos < 0) { fclose(fp); return NULL; }
    if (fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return NULL; }
    size_t n = (size_t)pos;
    void *data = malloc(n ? n : 1);
    if (!data) { fclose(fp); return NULL; }
    if (n && fread(data, 1, n, fp) != n) { free(data); fclose(fp); return NULL; }
    fclose(fp);
    *out_len = n;
    return data;
}

#endif
