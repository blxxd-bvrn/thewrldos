/* WRLD Snes9x: libretro frontend for the Snes9x core
 * (samples/linux-emu/snes9x, Snes9x license).  16-bit Super Nintendo games
 * with sound through /dev/dsp. */
#include "emu_libretro.h"

static int snes_input(emu_lr_t *lr, int port, int device, int index, int id) {
    (void)index;
    if (device != RETRO_DEVICE_JOYPAD || port != 0) return 0;
    const emu_keys_t *k = &lr->keys;
    switch (id) {
    case RETRO_DEVICE_ID_JOYPAD_UP:     return emu_lr_dir_up(k);
    case RETRO_DEVICE_ID_JOYPAD_DOWN:   return emu_lr_dir_down(k);
    case RETRO_DEVICE_ID_JOYPAD_LEFT:   return emu_lr_dir_left(k);
    case RETRO_DEVICE_ID_JOYPAD_RIGHT:  return emu_lr_dir_right(k);
    case RETRO_DEVICE_ID_JOYPAD_B:      return emu_any_down(k, 'Z', 'J');
    case RETRO_DEVICE_ID_JOYPAD_A:      return emu_any_down(k, 'X', 'K');
    case RETRO_DEVICE_ID_JOYPAD_Y:      return emu_any_down(k, 'C', 'U');
    case RETRO_DEVICE_ID_JOYPAD_X:      return emu_any_down(k, 'V', 'I');
    case RETRO_DEVICE_ID_JOYPAD_L:      return emu_key_down(k, 'Q');
    case RETRO_DEVICE_ID_JOYPAD_R:      return emu_key_down(k, 'E');
    case RETRO_DEVICE_ID_JOYPAD_SELECT: return emu_lr_select(k);
    case RETRO_DEVICE_ID_JOYPAD_START:  return emu_lr_start(k);
    default: return 0;
    }
}

static void snes_setup(emu_lr_t *lr) {
    /* Linear (not Gaussian) DSP resampling and no CPU overclock keep the core fast. */
    emu_lr_set_option(lr, "snes9x_audio_interpolation", "linear");
    emu_lr_set_option(lr, "snes9x_overclock_cycles", "disabled");
    emu_lr_set_option(lr, "snes9x_overclock_superfx", "100%");
    emu_lr_set_option(lr, "snes9x_gfx_transp", "enabled");
}

int main(int argc, char **argv) {
    if (argc < 2 || !argv[1] || !argv[1][0]) {
        fprintf(stderr, "usage: wrldsnes GAME.smc|GAME.sfc\n");
        return 1;
    }
    const char *base = strrchr(argv[1], '/');
    base = base ? base + 1 : argv[1];
    char title[100];
    snprintf(title, sizeof title, "WRLD Snes9x - %s", base);
    return emu_lr_run(argv[1], title, 2, snes_input, snes_setup);
}
