/* WRLD mGBA: a native Game Boy, Game Boy Color and Game Boy Advance
 * frontend for THE WRLD OS, built on the MPL-2.0 mGBA 0.10.5 core
 * (samples/linux-emu/mgba).
 *
 *   wrldmgba game.gb|game.gbc|game.gba
 *
 * Controls: arrows or W/A/S/D, Z or J = A, X or K = B, Enter = Start,
 * Right Shift or Backspace = Select, Q = L, E = R (GBA), F2 = reset,
 * Esc = quit.  Battery saves are written next to the ROM as .sav.
 * The window is resizable and keeps the console aspect ratio with
 * pixel-perfect integer scaling when there is room.  Sound goes to /dev/dsp
 * as 44.1 kHz stereo when the OS has an audio device. */
#include "emu_common.h"

#include <mgba/core/core.h>
#include <mgba/core/blip_buf.h>
#include <mgba/core/config.h>
#include <mgba/core/log.h>
#include <mgba-util/vfs.h>
#include <stdarg.h>
#include <mgba/internal/gba/input.h>
#include <mgba/internal/gb/input.h>

#define MGBA_SAMPLE_RATE 44100
#define MGBA_AUDIO_SAMPLES 1024
#define MGBA_VIDEO_STRIDE 256
#define MGBA_VIDEO_HEIGHT 224
#define MGBA_FPS 59.7275

/* Open Sound System constants understood by /dev/dsp on THE WRLD OS. */
#define OSS_AFMT_S16_LE 0x10
#define OSS_SNDCTL_DSP_SYNC 0x5001
#define OSS_SNDCTL_DSP_SPEED 0xC0045002
#define OSS_SNDCTL_DSP_SETFMT 0xC0045005
#define OSS_SNDCTL_DSP_CHANNELS 0xC0045006

typedef struct {
    struct mAVStream stream;                 /* must stay first: the callback gets &stream */
    struct mCore *core;
    color_t video[MGBA_VIDEO_STRIDE * MGBA_VIDEO_HEIGHT];
    int16_t audio_buf[MGBA_AUDIO_SAMPLES * 2];
    int audio_fd;
    enum mPlatform platform;
    int reset;
    int f2_down;
} mgba_app_t;

static int oss_open_audio(void) {
    int fd = open("/dev/dsp", O_WRONLY);
    if (fd < 0) return -1;
    int fmt = OSS_AFMT_S16_LE, ch = 2, rate = MGBA_SAMPLE_RATE;
    if (ioctl(fd, OSS_SNDCTL_DSP_SETFMT, &fmt) < 0 ||
        ioctl(fd, OSS_SNDCTL_DSP_CHANNELS, &ch) < 0 ||
        ioctl(fd, OSS_SNDCTL_DSP_SPEED, &rate) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int write_all(int fd, const uint8_t *p, size_t n) {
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

/* mGBA calls this from its audio sample event whenever at least
 * audio->samples samples have accumulated in both blip buffers. */
static void mgba_post_audio(struct mAVStream *stream, struct blip_t *left, struct blip_t *right) {
    mgba_app_t *app = (mgba_app_t *)stream;
    int produced = blip_read_samples(left, app->audio_buf, MGBA_AUDIO_SAMPLES, 1);
    if (produced <= 0) return;
    blip_read_samples(right, app->audio_buf + 1, MGBA_AUDIO_SAMPLES, 1);
    if (app->audio_fd >= 0) {
        if (write_all(app->audio_fd, (const uint8_t *)app->audio_buf,
                      (size_t)produced * 2 * sizeof(int16_t)) != 0) {
            close(app->audio_fd);
            app->audio_fd = -1;
        }
    }
}

/* mGBA's default logger printf()s every message; on THE WRLD OS stdout is the
 * serial-backed log console, where a single line can cost milliseconds. */
static void mgba_quiet_log(struct mLogger *l, int category, enum mLogLevel level,
                           const char *fmt, va_list args) {
    (void)l; (void)category; (void)level; (void)fmt; (void)args;
}
static struct mLogger mgba_quiet_logger = { mgba_quiet_log, NULL };

static void mgba_on_key(void *ctx, const struct wrldwin_event *ev, int down) {
    mgba_app_t *a = ctx;
    if (ev->code != WK_F2) return;
    if (down) {
        if (!a->f2_down) a->reset = 1;
        a->f2_down = 1;
    } else {
        a->f2_down = 0;
    }
}

static uint32_t mgba_keys(const emu_keys_t *k, enum mPlatform platform) {
    uint32_t keys = 0;
    /* GBA_KEY_A=0 .. DOWN=7 and GB_KEY_A=0 .. DOWN=7 share this order. */
    if (emu_any_down(k, 'Z', 'J')) keys |= 1u << GBA_KEY_A;
    if (emu_any_down(k, 'X', 'K')) keys |= 1u << GBA_KEY_B;
    if (emu_any_down(k, WK_RSHIFT, WK_BACKSPACE)) keys |= 1u << GBA_KEY_SELECT;
    if (emu_key_down(k, WK_ENTER)) keys |= 1u << GBA_KEY_START;
    if (emu_any_down(k, WK_RIGHT, 'D')) keys |= 1u << GBA_KEY_RIGHT;
    if (emu_any_down(k, WK_LEFT, 'A')) keys |= 1u << GBA_KEY_LEFT;
    if (emu_any_down(k, WK_UP, 'W')) keys |= 1u << GBA_KEY_UP;
    if (emu_any_down(k, WK_DOWN, 'S')) keys |= 1u << GBA_KEY_DOWN;
    if (platform == mPLATFORM_GBA) {
        if (emu_any_down(k, 'Q', 0)) keys |= 1u << GBA_KEY_L;
        if (emu_any_down(k, 'E', 0)) keys |= 1u << GBA_KEY_R;
    }
    return keys;
}

static void mgba_reset(mgba_app_t *app) {
    struct mCore *core = app->core;
    core->reset(core);
    core->setVideoBuffer(core, app->video, MGBA_VIDEO_STRIDE);
    blip_t *l = core->getAudioChannel(core, 0);
    blip_t *r = core->getAudioChannel(core, 1);
    if (l) blip_clear(l);
    if (r) blip_clear(r);
}

int main(int argc, char **argv) {
    if (argc < 2 || !argv[1] || !argv[1][0]) {
        fprintf(stderr, "usage: wrldmgba GAME.gb|GAME.gbc|GAME.gba\n");
        return 1;
    }
    const char *rom_path = argv[1];
    mLogSetDefaultLogger(&mgba_quiet_logger);
    struct VFile *rom = VFileOpen(rom_path, O_RDONLY);
    if (!rom) {
        fprintf(stderr, "wrldmgba: cannot read %s: %s\n", rom_path, strerror(errno));
        return 1;
    }
    mgba_app_t app;
    memset(&app, 0, sizeof app);
    app.audio_fd = -1;
    app.core = mCoreFindVF(rom);
    if (!app.core) {
        fprintf(stderr, "wrldmgba: %s is not a supported Game Boy or Game Boy Advance ROM\n", rom_path);
        rom->close(rom);
        return 1;
    }
    struct mCore *core = app.core;
    app.platform = core->platform(core);

    mCoreInitConfig(core, NULL);
    mCoreConfigSetDefaultIntValue(&core->config, "skipBios", 1);
    mCoreConfigSetDefaultIntValue(&core->config, "useBios", 0);
    mCoreConfigSetDefaultIntValue(&core->config, "volume", 0x100);
    mCoreConfigSetDefaultIntValue(&core->config, "mute", 0);
    mCoreConfigSetDefaultUIntValue(&core->config, "sampleRate", MGBA_SAMPLE_RATE);
    mCoreConfigSetDefaultValue(&core->config, "idleOptimization", "detect");
    if (!core->init(core)) {
        fprintf(stderr, "wrldmgba: could not initialize the emulator core\n");
        mCoreConfigDeinit(&core->config);
        rom->close(rom);
        free(core);
        return 1;
    }
    mCoreLoadConfig(core);
    core->setVideoBuffer(core, app.video, MGBA_VIDEO_STRIDE);
    if (!core->loadROM(core, rom)) {
        fprintf(stderr, "wrldmgba: could not load %s\n", rom_path);
        mCoreConfigDeinit(&core->config);
        core->deinit(core);
        return 1;
    }

    char save_path[1024];
    if (snprintf(save_path, sizeof save_path, "%s.sav", rom_path) < (int)sizeof save_path) {
        struct VFile *save = VFileOpen(save_path, O_CREAT | O_RDWR);
        if (save && !core->loadSave(core, save)) save->close(save);
    }

    core->reset(core);
    core->setVideoBuffer(core, app.video, MGBA_VIDEO_STRIDE);
    app.stream.postAudioBuffer = mgba_post_audio;
    core->setAVStream(core, &app.stream);
    core->setAudioBufferSize(core, MGBA_AUDIO_SAMPLES);
    blip_t *left = core->getAudioChannel(core, 0);
    blip_t *right = core->getAudioChannel(core, 1);
    if (left) blip_set_rates(left, (double)core->frequency(core), (double)MGBA_SAMPLE_RATE);
    if (right) blip_set_rates(right, (double)core->frequency(core), (double)MGBA_SAMPLE_RATE);
    app.audio_fd = oss_open_audio();

    unsigned vw = 240, vh = 160;
    core->desiredVideoDimensions(core, &vw, &vh);
    int win_scale = app.platform == mPLATFORM_GBA ? 2 : 3;
    if (vw > 200) win_scale = 2;
    char title[100];
    const char *base = strrchr(rom_path, '/');
    base = base ? base + 1 : rom_path;
    snprintf(title, sizeof title, "WRLD mGBA - %s", base);

    emu_win_t win;
    if (emu_win_open(&win, (int)vw * win_scale, (int)vh * win_scale, title) != 0) {
        if (app.audio_fd >= 0) close(app.audio_fd);
        mCoreConfigDeinit(&core->config);
        core->deinit(core);
        return 1;
    }
    emu_keys_t keys;
    memset(&keys, 0, sizeof keys);
    double next = 0.0;
    int rc = 0;

    while (win.running) {
        int go = emu_wait_frame(&win, &keys, &next, MGBA_FPS, mgba_on_key, &app);
        if (go < 0) break;
        if (go == 0) continue;
        if (app.reset) {
            app.reset = 0;
            mgba_reset(&app);
        }
        core->setKeys(core, mgba_keys(&keys, app.platform));
        core->runFrame(core);
        unsigned w = vw, h = vh;
        core->desiredVideoDimensions(core, &w, &h);
        emu_present_rgb565(&win, (const uint16_t *)app.video, (int)w, (int)h, MGBA_VIDEO_STRIDE);
        emu_present(&win);
    }

    emu_win_close(&win);
    if (app.audio_fd >= 0) {
        ioctl(app.audio_fd, OSS_SNDCTL_DSP_SYNC, 0);
        close(app.audio_fd);
    }
    mCoreConfigDeinit(&core->config);
    core->deinit(core);
    return rc;
}
