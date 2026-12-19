/* WRLD Atari 2600: libretro frontend for the Stella 2014 core
 * (samples/linux-emu/stella2014, GPLv2). */
#include "emu_libretro.h"

static int stella_input(emu_lr_t *lr, int port, int device, int index, int id) {
    (void)index;
    if (device != RETRO_DEVICE_JOYPAD) return 0;
    if (port == 1) {
        const emu_keys_t *k = &lr->keys;
        if (id == RETRO_DEVICE_ID_JOYPAD_UP)    return emu_key_down(k, 'I');
        if (id == RETRO_DEVICE_ID_JOYPAD_DOWN)  return emu_key_down(k, 'K');
        if (id == RETRO_DEVICE_ID_JOYPAD_LEFT)  return emu_key_down(k, 'J');
        if (id == RETRO_DEVICE_ID_JOYPAD_RIGHT) return emu_key_down(k, 'L');
        if (id == RETRO_DEVICE_ID_JOYPAD_B)     return emu_any_down(k, 'G', 'H');
        return 0;
    }
    if (port != 0) return 0;
    const emu_keys_t *k = &lr->keys;
    switch (id) {
    case RETRO_DEVICE_ID_JOYPAD_UP:     return emu_lr_dir_up(k);
    case RETRO_DEVICE_ID_JOYPAD_DOWN:   return emu_lr_dir_down(k);
    case RETRO_DEVICE_ID_JOYPAD_LEFT:   return emu_lr_dir_left(k);
    case RETRO_DEVICE_ID_JOYPAD_RIGHT:  return emu_lr_dir_right(k);
    case RETRO_DEVICE_ID_JOYPAD_B:      return emu_any_down(k, 'Z', 'J');
    case RETRO_DEVICE_ID_JOYPAD_A:      return emu_any_down(k, 'X', 'K');
    case RETRO_DEVICE_ID_JOYPAD_SELECT: return emu_lr_select(k);
    case RETRO_DEVICE_ID_JOYPAD_START:  return emu_lr_start(k);
    case RETRO_DEVICE_ID_JOYPAD_L:      return emu_key_down(k, '1'); /* Left difficulty A */
    case RETRO_DEVICE_ID_JOYPAD_L2:     return emu_key_down(k, '2'); /* Left difficulty B */
    case RETRO_DEVICE_ID_JOYPAD_R:      return emu_key_down(k, '3'); /* Right difficulty A */
    case RETRO_DEVICE_ID_JOYPAD_R2:     return emu_key_down(k, '4'); /* Right difficulty B */
    case RETRO_DEVICE_ID_JOYPAD_L3:     return emu_key_down(k, 'C'); /* Color */
    case RETRO_DEVICE_ID_JOYPAD_R3:     return emu_key_down(k, 'V'); /* Black/White */
    default: return 0;
    }
}

static void stella_setup(emu_lr_t *lr) {
    emu_lr_set_option(lr, "stella2014_color_depth", "24bit");
}

int main(int argc, char **argv) {
    if (argc < 2 || !argv[1] || !argv[1][0]) {
        fprintf(stderr, "usage: wrldatari2600 GAME.a26\n");
        return 1;
    }
    const char *base = strrchr(argv[1], '/');
    base = base ? base + 1 : argv[1];
    char title[100];
    snprintf(title, sizeof title, "WRLD Atari (2600) - %s", base);
    return emu_lr_run(argv[1], title, 2, stella_input, stella_setup);
}
