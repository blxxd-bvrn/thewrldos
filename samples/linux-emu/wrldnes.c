/* WRLD NES: a small native NES frontend for THE WRLD OS, built on the
 * MIT-licensed Agnes emulator core (samples/linux-emu/agnes).
 *
 *   wrldnes game.nes
 *
 * Controls: arrows or W/A/S/D, Z or J = A, X or K = B, Enter = Start,
 * Right Shift or Backspace = Select, F2 = reset, Esc = quit.  The window is
 * resizable; the 256x240 picture is centred with pixel-perfect integer
 * scaling whenever it fits.  The NES APU (two pulse channels, triangle, noise
 * and DMC) plays through /dev/dsp as 44.1 kHz stereo when the OS has an audio
 * device. */
#include "emu_common.h"
#include "agnes/agnes.c"

#define NES_W AGNES_SCREEN_WIDTH
#define NES_H AGNES_SCREEN_HEIGHT
#define NES_FPS 60.0988

typedef struct {
    agnes_t *agnes;
    void *rom;
    size_t rom_size;
    int reset;
    int f2_down;
} nes_app_t;

static void nes_on_key(void *ctx, const struct wrldwin_event *ev, int down) {
    nes_app_t *a = ctx;
    if (ev->code != WK_F2) return;
    if (down) {
        if (!a->f2_down) a->reset = 1;
        a->f2_down = 1;
    } else {
        a->f2_down = 0;
    }
}

static void nes_input(agnes_t *agnes, const emu_keys_t *k) {
    agnes_input_t in;
    memset(&in, 0, sizeof in);
    in.up = emu_any_down(k, WK_UP, 'W');
    in.down = emu_any_down(k, WK_DOWN, 'S');
    in.left = emu_any_down(k, WK_LEFT, 'A');
    in.right = emu_any_down(k, WK_RIGHT, 'D');
    in.a = emu_any_down(k, 'Z', 'J');
    in.b = emu_any_down(k, 'X', 'K');
    in.start = emu_key_down(k, WK_ENTER);
    in.select = emu_any_down(k, WK_RSHIFT, WK_BACKSPACE);
    agnes_set_input(agnes, &in, NULL);
}

int main(int argc, char **argv) {
    if (argc < 2 || !argv[1] || !argv[1][0]) {
        fprintf(stderr, "usage: wrldnes GAME.nes\n");
        return 1;
    }
    nes_app_t app;
    memset(&app, 0, sizeof app);
    app.rom = emu_read_file(argv[1], &app.rom_size);
    if (!app.rom) {
        fprintf(stderr, "wrldnes: cannot read %s: %s\n", argv[1], strerror(errno));
        return 1;
    }
    app.agnes = agnes_make();
    if (!app.agnes || !agnes_load_ines_data(app.agnes, app.rom, app.rom_size)) {
        fprintf(stderr, "wrldnes: %s is not a supported iNES ROM (Agnes supports NROM, UxROM, MMC1 and MMC3)\n", argv[1]);
        if (app.agnes) agnes_destroy(app.agnes);
        free(app.rom);
        return 1;
    }

    const char *base = strrchr(argv[1], '/');
    base = base ? base + 1 : argv[1];
    char title[100];
    snprintf(title, sizeof title, "WRLD NES - %s", base);

    emu_win_t win;
    if (emu_win_open(&win, NES_W * 2, NES_H * 2, title) != 0) {
        agnes_destroy(app.agnes);
        free(app.rom);
        return 1;
    }
    emu_keys_t keys;
    memset(&keys, 0, sizeof keys);
    uint32_t palette[64];
    for (int i = 0; i < 64; i++)
        palette[i] = 0xFF000000u | ((uint32_t)g_colors[i].r << 16) | ((uint32_t)g_colors[i].g << 8) | g_colors[i].b;
    int audio_fd = emu_audio_open(44100);
    int16_t audio_buf[1024 * 2];
    double next = 0.0;
    int rc = 0;

    while (win.running) {
        int go = emu_wait_frame(&win, &keys, &next, NES_FPS, nes_on_key, &app);
        if (go < 0) break;
        if (go == 0) continue;

        if (app.reset) {
            app.reset = 0;
            if (!agnes_load_ines_data(app.agnes, app.rom, app.rom_size)) break;
        }
        nes_input(app.agnes, &keys);
        if (!agnes_next_frame(app.agnes)) {
            fprintf(stderr, "wrldnes: emulation stopped unexpectedly\n");
            rc = 1;
            break;
        }
        int got;
        while ((got = agnes_audio_read(app.agnes, audio_buf, 1024)) > 0) {
            if (audio_fd >= 0 && emu_write_all(audio_fd, audio_buf, (size_t)got * 4) != 0) {
                close(audio_fd);
                audio_fd = -1;
            }
        }
        emu_present_lut8(&win, app.agnes->ppu.screen_buffer, palette, NES_W, NES_H, 0x3F);
        emu_present(&win);
    }

    emu_win_close(&win);
    if (audio_fd >= 0) {
        ioctl(audio_fd, EMU_OSS_SNDCTL_DSP_SYNC, 0);
        close(audio_fd);
    }
    agnes_destroy(app.agnes);
    free(app.rom);
    return rc;
}
