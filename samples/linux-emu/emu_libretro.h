/* Shared libretro host for the WRLD OS Linux-layer emulator frontends
 * (WRLD Atari cores and WRLD ColecoVision).  The cores are linked into the
 * frontend; this file implements the small libretro callback surface they
 * use, draws their frames through emu_common.h and sends their audio to
 * /dev/dsp. */
#ifndef WRLD_EMU_LIBRETRO_H
#define WRLD_EMU_LIBRETRO_H

#include "emu_common.h"
#include <stdarg.h>
#include <stdbool.h>
#include <strings.h>
#include <libretro.h>

#define EMU_LR_MAX_OPTIONS 192
#define EMU_LR_KEYMAX      256


typedef struct emu_lr emu_lr_t;
typedef int (*emu_lr_input_fn)(emu_lr_t *lr, int port, int device, int index, int id);
typedef void (*emu_lr_setup_fn)(emu_lr_t *lr);

struct emu_lr {
    emu_win_t win;
    emu_keys_t keys;
    int audio_fd;
    int pixel_format;
    int has_window;
    int reset;
    int f2_down;
    double fps;
    int opt_count;
    struct {
        char key[80];
        char value[128];
    } opts[EMU_LR_MAX_OPTIONS];
    emu_lr_input_fn input;
    void *frame_buf;
    size_t frame_cap;
    int16_t abuf[2048];
    int abuf_n;
};

static emu_lr_t *emu_lr_current;

/* Open Sound System constants understood by /dev/dsp on THE WRLD OS. */
#define EMU_OSS_AFMT_S16_LE 0x10
#define EMU_OSS_SNDCTL_DSP_SYNC 0x5001
#define EMU_OSS_SNDCTL_DSP_SPEED 0xC0045002
#define EMU_OSS_SNDCTL_DSP_SETFMT 0xC0045005
#define EMU_OSS_SNDCTL_DSP_CHANNELS 0xC0045006

static int emu_lr_write_all(int fd, const uint8_t *p, size_t n) {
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

static int emu_lr_audio_open(double sample_rate) {
    int fd = open("/dev/dsp", O_WRONLY);
    if (fd < 0) return -1;
    int fmt = EMU_OSS_AFMT_S16_LE, ch = 2;
    int rate = (int)(sample_rate + 0.5);
    if (rate < 8000 || rate > 192000) rate = 44100;
    if (ioctl(fd, EMU_OSS_SNDCTL_DSP_SETFMT, &fmt) < 0 ||
        ioctl(fd, EMU_OSS_SNDCTL_DSP_CHANNELS, &ch) < 0 ||
        ioctl(fd, EMU_OSS_SNDCTL_DSP_SPEED, &rate) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void emu_lr_log(enum retro_log_level level, const char *fmt, ...) {
    if (level != RETRO_LOG_ERROR && level != RETRO_LOG_WARN) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static void emu_lr_set_option(emu_lr_t *lr, const char *key, const char *value) {
    if (!lr || !key || !key[0]) return;
    if (!value) value = "";
    for (int i = 0; i < lr->opt_count; i++) {
        if (!strcmp(lr->opts[i].key, key)) {
            snprintf(lr->opts[i].value, sizeof lr->opts[i].value, "%s", value);
            return;
        }
    }
    if (lr->opt_count >= EMU_LR_MAX_OPTIONS) return;
    int i = lr->opt_count++;
    snprintf(lr->opts[i].key, sizeof lr->opts[i].key, "%s", key);
    snprintf(lr->opts[i].value, sizeof lr->opts[i].value, "%s", value);
}

static const char *emu_lr_get_option(emu_lr_t *lr, const char *key) {
    if (!lr || !key) return NULL;
    for (int i = 0; i < lr->opt_count; i++)
        if (!strcmp(lr->opts[i].key, key)) return lr->opts[i].value;
    return NULL;
}

static bool emu_lr_env(unsigned cmd, void *data) {
    emu_lr_t *lr = emu_lr_current;
    switch (cmd) {
    case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION: {
        unsigned *v = (unsigned *)data;
        if (v) *v = 0;
        return true;
    }
    case RETRO_ENVIRONMENT_SET_VARIABLES: {
        struct retro_variable *vars = (struct retro_variable *)data;
        for (unsigned i = 0; vars && vars[i].key; i++) {
            /* libretro v0 variables are "Description; default|other|...". */
            const char *v = vars[i].value ? vars[i].value : "";
            const char *semi = strchr(v, ';');
            const char *list = semi ? semi + 1 : v;
            while (*list == ' ' || *list == '\t') list++;
            char def[128];
            const char *bar = strchr(list, '|');
            size_t n = bar ? (size_t)(bar - list) : strlen(list);
            if (n >= sizeof def) n = sizeof def - 1;
            if (n) memcpy(def, list, n);
            def[n] = 0;
            emu_lr_set_option(lr, vars[i].key, def);
        }
        return true;
    }
    case RETRO_ENVIRONMENT_GET_VARIABLE: {
        struct retro_variable *v = (struct retro_variable *)data;
        if (!v || !v->key) return false;
        const char *val = emu_lr_get_option(lr, v->key);
        if (!val) return false;
        v->value = (char *)val;
        return true;
    }
    case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE: {
        bool *u = (bool *)data;
        if (u) *u = false;
        return true;
    }
    case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: {
        enum retro_pixel_format *f = (enum retro_pixel_format *)data;
        if (!f) return false;
        if (*f == RETRO_PIXEL_FORMAT_0RGB1555 || *f == RETRO_PIXEL_FORMAT_XRGB8888 ||
            *f == RETRO_PIXEL_FORMAT_RGB565) {
            if (lr) lr->pixel_format = *f;
            return true;
        }
        return false;
    }
    case RETRO_ENVIRONMENT_GET_LOG_INTERFACE: {
        struct retro_log_callback *cb = (struct retro_log_callback *)data;
        if (!cb) return false;
        cb->log = emu_lr_log;
        return true;
    }
    case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY: {
        const char **p = (const char **)data;
        if (p) *p = "/mnt/c/WRLD/BIOS";
        return true;
    }
    case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY: {
        const char **p = (const char **)data;
        if (p) *p = "/mnt/c/WRLD/Saves";
        return true;
    }
    case RETRO_ENVIRONMENT_GET_CONTENT_DIRECTORY: {
        const char **p = (const char **)data;
        if (p) *p = "/mnt/c";
        return true;
    }
    case RETRO_ENVIRONMENT_GET_LANGUAGE: {
        unsigned *l = (unsigned *)data;
        if (l) *l = RETRO_LANGUAGE_ENGLISH;
        return true;
    }
    case RETRO_ENVIRONMENT_GET_CAN_DUPE: {
        bool *b = (bool *)data;
        if (b) *b = true;
        return true;
    }
    case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS:
        return false;
    case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
    case RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL:
    case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME:
    case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
    case RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE:
    case RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE:
    case RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK:
    case RETRO_ENVIRONMENT_SET_GEOMETRY:
    case RETRO_ENVIRONMENT_SET_MESSAGE:
    case RETRO_ENVIRONMENT_SET_MESSAGE_EXT:
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY:
    case RETRO_ENVIRONMENT_SET_CONTENT_INFO_OVERRIDE:
        return true;
    case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO: {
        struct retro_system_av_info *info = (struct retro_system_av_info *)data;
        if (lr && info && info->timing.fps > 1.0) lr->fps = info->timing.fps;
        return true;
    }
    case RETRO_ENVIRONMENT_GET_DISK_CONTROL_INTERFACE_VERSION: {
        unsigned *v = (unsigned *)data;
        if (v) *v = 1;
        return true;
    }
    case RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE: {
        int *v = (int *)data;
        if (v) *v = 1;
        return true;
    }
    case RETRO_ENVIRONMENT_SHUTDOWN:
        if (lr) lr->win.running = 0;
        return true;
    default:
        return false;
    }
}

static void emu_lr_video(const void *data, unsigned width, unsigned height, size_t pitch) {
    emu_lr_t *lr = emu_lr_current;
    if (!lr || !lr->has_window || !data || width == 0 || height == 0) return;
    enum retro_pixel_format fmt = (enum retro_pixel_format)lr->pixel_format;
    if (fmt == RETRO_PIXEL_FORMAT_XRGB8888) {
        if (pitch == (size_t)width * 4) {
            emu_present_rgb32(&lr->win, (const uint32_t *)data, (int)width, (int)height);
        } else {
            size_t need = (size_t)width * 4 * height;
            if (need > lr->frame_cap) {
                void *nb = realloc(lr->frame_buf, need);
                if (!nb) return;
                lr->frame_buf = nb;
                lr->frame_cap = need;
            }
            uint8_t *dst = (uint8_t *)lr->frame_buf;
            const uint8_t *src = (const uint8_t *)data;
            for (unsigned y = 0; y < height; y++)
                memcpy(dst + (size_t)y * width * 4, src + (size_t)y * pitch, (size_t)width * 4);
            emu_present_rgb32(&lr->win, (const uint32_t *)dst, (int)width, (int)height);
        }
    } else if (fmt == RETRO_PIXEL_FORMAT_RGB565) {
        if (pitch == (size_t)width * 2) {
            emu_present_rgb565(&lr->win, (const uint16_t *)data, (int)width, (int)height, (int)width);
        } else {
            size_t need = (size_t)width * 2 * height;
            if (need > lr->frame_cap) {
                void *nb = realloc(lr->frame_buf, need);
                if (!nb) return;
                lr->frame_buf = nb;
                lr->frame_cap = need;
            }
            uint8_t *dst = (uint8_t *)lr->frame_buf;
            const uint8_t *src = (const uint8_t *)data;
            for (unsigned y = 0; y < height; y++)
                memcpy(dst + (size_t)y * width * 2, src + (size_t)y * pitch, (size_t)width * 2);
            emu_present_rgb565(&lr->win, (const uint16_t *)dst, (int)width, (int)height, (int)width);
        }
    } else {
        /* 0RGB1555 fallback (rarely selected by these cores). */
        size_t need = (size_t)width * 4 * height;
        if (need > lr->frame_cap) {
            void *nb = realloc(lr->frame_buf, need);
            if (!nb) return;
            lr->frame_buf = nb;
            lr->frame_cap = need;
        }
        uint32_t *dst = (uint32_t *)lr->frame_buf;
        const uint8_t *src = (const uint8_t *)data;
        for (unsigned y = 0; y < height; y++) {
            const uint16_t *row = (const uint16_t *)(src + (size_t)y * pitch);
            for (unsigned x = 0; x < width; x++) {
                uint16_t c = row[x];
                uint32_t r = (c >> 10) & 31u, g = (c >> 5) & 31u, b = c & 31u;
                r = (r << 3) | (r >> 2); g = (g << 3) | (g >> 2); b = (b << 3) | (b >> 2);
                dst[(size_t)y * width + x] = 0xFF000000u | (r << 16) | (g << 8) | b;
            }
        }
        emu_present_rgb32(&lr->win, dst, (int)width, (int)height);
    }
    emu_present(&lr->win);
}

static void emu_lr_audio_flush(emu_lr_t *lr) {
    if (!lr || lr->abuf_n <= 0) return;
    int n = lr->abuf_n;
    lr->abuf_n = 0;
    if (lr->audio_fd >= 0 &&
        emu_lr_write_all(lr->audio_fd, (const uint8_t *)lr->abuf, (size_t)n * 2 * sizeof(int16_t)) != 0) {
        close(lr->audio_fd);
        lr->audio_fd = -1;
    }
}
static void emu_lr_audio_sample(int16_t left, int16_t right) {
    emu_lr_t *lr = emu_lr_current;
    if (!lr) return;
    if (lr->abuf_n >= (int)(sizeof lr->abuf / sizeof lr->abuf[0])) emu_lr_audio_flush(lr);
    lr->abuf[lr->abuf_n++] = left;
    lr->abuf[lr->abuf_n++] = right;
}
static size_t emu_lr_audio_batch(const int16_t *data, size_t frames) {
    emu_lr_t *lr = emu_lr_current;
    if (!lr || lr->audio_fd < 0 || !data || !frames) return frames;
    emu_lr_audio_flush(lr);
    if (emu_lr_write_all(lr->audio_fd, (const uint8_t *)data, frames * 2 * sizeof(int16_t)) != 0) {
        close(lr->audio_fd);
        lr->audio_fd = -1;
    }
    return frames;
}

static void emu_lr_input_poll(void) {
}

static int16_t emu_lr_input_state(unsigned port, unsigned device, unsigned index, unsigned id) {
    emu_lr_t *lr = emu_lr_current;
    if (!lr || !lr->input) return 0;
    int v = lr->input(lr, (int)port, (int)device, (int)index, (int)id);
    return v ? 1 : 0;
}

static void emu_lr_on_key(void *ctx, const struct wrldwin_event *ev, int down) {
    emu_lr_t *lr = (emu_lr_t *)ctx;
    if (ev->code == WK_F2) {
        if (down) {
            if (!lr->f2_down) lr->reset = 1;
            lr->f2_down = 1;
        } else {
            lr->f2_down = 0;
        }
    }
}

static int emu_lr_run(const char *rom_path, const char *title, int scale,
                      emu_lr_input_fn input_fn, emu_lr_setup_fn setup_fn) {
    emu_lr_t lr;
    memset(&lr, 0, sizeof lr);
    lr.audio_fd = -1;
    lr.pixel_format = RETRO_PIXEL_FORMAT_0RGB1555;
    lr.input = input_fn;
    lr.fps = 60.0;
    emu_lr_current = &lr;

    size_t rom_size = 0;
    void *rom = emu_read_file(rom_path, &rom_size);
    if (!rom) {
        fprintf(stderr, "wrld: cannot read %s: %s\n", rom_path, strerror(errno));
        emu_lr_current = NULL;
        return 1;
    }

    retro_set_environment(emu_lr_env);
    retro_set_video_refresh(emu_lr_video);
    retro_set_audio_sample(emu_lr_audio_sample);
    retro_set_audio_sample_batch(emu_lr_audio_batch);
    retro_set_input_poll(emu_lr_input_poll);
    retro_set_input_state(emu_lr_input_state);
    if (setup_fn) setup_fn(&lr);
    retro_init();

    struct retro_game_info info;
    memset(&info, 0, sizeof info);
    info.path = rom_path;
    info.data = rom;
    info.size = rom_size;

    if (!retro_load_game(&info)) {
        fprintf(stderr, "wrld: could not load %s\n", rom_path);
        retro_deinit();
        free(rom);
        emu_lr_current = NULL;
        return 1;
    }

    struct retro_system_av_info av;
    memset(&av, 0, sizeof av);
    retro_get_system_av_info(&av);
    if (av.timing.fps > 1.0) lr.fps = av.timing.fps;
    unsigned vw = av.geometry.base_width, vh = av.geometry.base_height;
    if (vw < 1) vw = 320;
    if (vh < 1) vh = 240;
    if (scale < 1) scale = 1;
    while (scale > 1 && (vw * (unsigned)scale > 960 || vh * (unsigned)scale > 720)) scale--;

    lr.audio_fd = emu_lr_audio_open(av.timing.sample_rate);
    if (emu_win_open(&lr.win, (int)vw * scale, (int)vh * scale, title) != 0) {
        if (lr.audio_fd >= 0) close(lr.audio_fd);
        retro_unload_game();
        retro_deinit();
        free(rom);
        emu_lr_current = NULL;
        return 1;
    }
    lr.has_window = 1;
    double next = 0.0;
    while (lr.win.running) {
        int go = emu_wait_frame(&lr.win, &lr.keys, &next, lr.fps, emu_lr_on_key, &lr);
        if (go < 0) break;
        if (go == 0) continue;
        if (lr.reset) {
            lr.reset = 0;
            retro_reset();
        }
        retro_run();
        emu_lr_audio_flush(&lr);
    }

    emu_win_close(&lr.win);
    lr.has_window = 0;
    retro_unload_game();
    retro_deinit();
    if (lr.audio_fd >= 0) {
        ioctl(lr.audio_fd, EMU_OSS_SNDCTL_DSP_SYNC, 0);
        close(lr.audio_fd);
    }
    free(lr.frame_buf);
    free(rom);
    emu_lr_current = NULL;
    return 0;
}

/* Small key helpers shared by the core-specific input maps. */
static int emu_lr_dir_up(const emu_keys_t *k)    { return emu_any_down(k, WK_UP, 'W'); }
static int emu_lr_dir_down(const emu_keys_t *k)  { return emu_any_down(k, WK_DOWN, 'S'); }
static int emu_lr_dir_left(const emu_keys_t *k)  { return emu_any_down(k, WK_LEFT, 'A'); }
static int emu_lr_dir_right(const emu_keys_t *k) { return emu_any_down(k, WK_RIGHT, 'D'); }
static int emu_lr_start(const emu_keys_t *k)     { return emu_key_down(k, WK_ENTER); }
static int emu_lr_select(const emu_keys_t *k)    { return emu_any_down(k, WK_RSHIFT, WK_BACKSPACE); }

/* libretro keyboard key for a WRLD ASCII key, for cores that accept
 * RETRO_DEVICE_KEYBOARD (Atari800).  Returns 0 when unmapped; RETROK values
 * for letters and digits are ASCII-compatible in libretro.h. */
static int emu_lr_ascii_to_retrokey(unsigned char c) {
    if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 'a' + 'A');
    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
        /* RETROK_a..RETROK_z are lower-case; upper case is shifted. We map
         * the physical key to the lower-case RetroKey and report shift
         * separately where needed. */
        if (c >= 'A' && c <= 'Z') return RETROK_a + (c - 'A');
        return RETROK_0 + (c - '0');
    }
    switch (c) {
    case ' ': return RETROK_SPACE;
    case '\n': case '\r': return RETROK_RETURN;
    case '!': return RETROK_1;
    case '"': return RETROK_2;
    case '#': return RETROK_3;
    case '$': return RETROK_4;
    case '%': return RETROK_5;
    case '&': return RETROK_7;
    case '\'': return RETROK_QUOTE;
    case '(': return RETROK_9;
    case ')': return RETROK_0;
    case '*': return RETROK_8;
    case '+': return RETROK_EQUALS;
    case ',': return RETROK_COMMA;
    case '-': return RETROK_MINUS;
    case '.': return RETROK_PERIOD;
    case '/': return RETROK_SLASH;
    case ':': return RETROK_SEMICOLON;
    case ';': return RETROK_SEMICOLON;
    case '<': return RETROK_COMMA;
    case '=': return RETROK_EQUALS;
    case '>': return RETROK_PERIOD;
    case '?': return RETROK_SLASH;
    case '@': return RETROK_2;
    case '[': return RETROK_LEFTBRACKET;
    case '\\': return RETROK_BACKSLASH;
    case ']': return RETROK_RIGHTBRACKET;
    case '^': return RETROK_6;
    case '_': return RETROK_MINUS;
    case '`': return RETROK_BACKQUOTE;
    case '{': return RETROK_LEFTBRACKET;
    case '|': return RETROK_BACKSLASH;
    case '}': return RETROK_RIGHTBRACKET;
    case '~': return RETROK_BACKQUOTE;
    default: return 0;
    }
}

#endif
