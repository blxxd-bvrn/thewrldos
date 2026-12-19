/* WRLD Atari 7800: libretro frontend for the ProSystem core
 * (samples/linux-emu/prosystem, GPLv2). */
#include "emu_libretro.h"

static int prosystem_input(emu_lr_t *lr, int port, int device, int index, int id) {
    (void)index;
    if (device != RETRO_DEVICE_JOYPAD) return 0;
    const emu_keys_t *k = &lr->keys;
    if (port == 1) {
        if (id == RETRO_DEVICE_ID_JOYPAD_UP)    return emu_key_down(k, 'I');
        if (id == RETRO_DEVICE_ID_JOYPAD_DOWN)  return emu_key_down(k, 'K');
        if (id == RETRO_DEVICE_ID_JOYPAD_LEFT)  return emu_key_down(k, 'J');
        if (id == RETRO_DEVICE_ID_JOYPAD_RIGHT) return emu_key_down(k, 'L');
        if (id == RETRO_DEVICE_ID_JOYPAD_B)     return emu_key_down(k, 'G');
        if (id == RETRO_DEVICE_ID_JOYPAD_A)     return emu_key_down(k, 'H');
        return 0;
    }
    if (port != 0) return 0;
    switch (id) {
    case RETRO_DEVICE_ID_JOYPAD_UP:     return emu_lr_dir_up(k);
    case RETRO_DEVICE_ID_JOYPAD_DOWN:   return emu_lr_dir_down(k);
    case RETRO_DEVICE_ID_JOYPAD_LEFT:   return emu_lr_dir_left(k);
    case RETRO_DEVICE_ID_JOYPAD_RIGHT:  return emu_lr_dir_right(k);
    case RETRO_DEVICE_ID_JOYPAD_B:      return emu_any_down(k, 'Z', 'J'); /* Button 1 */
    case RETRO_DEVICE_ID_JOYPAD_A:      return emu_any_down(k, 'X', 'K'); /* Button 2 */
    case RETRO_DEVICE_ID_JOYPAD_X:      return emu_key_down(k, WK_F4);    /* Console Reset */
    case RETRO_DEVICE_ID_JOYPAD_SELECT: return emu_lr_select(k);          /* Console Select */
    case RETRO_DEVICE_ID_JOYPAD_START:  return emu_lr_start(k);           /* Console Pause */
    case RETRO_DEVICE_ID_JOYPAD_L:      return emu_key_down(k, '1');      /* Left Difficulty */
    case RETRO_DEVICE_ID_JOYPAD_R:      return emu_key_down(k, '2');      /* Right Difficulty */
    default: return 0;
    }
}

static void prosystem_setup(emu_lr_t *lr) {
    emu_lr_set_option(lr, "prosystem_color_depth", "24bit");
}

int main(int argc, char **argv) {
    if (argc < 2 || !argv[1] || !argv[1][0]) {
        fprintf(stderr, "usage: wrldatari7800 GAME.a78\n");
        return 1;
    }
    const char *base = strrchr(argv[1], '/');
    base = base ? base + 1 : argv[1];
    char title[100];
    snprintf(title, sizeof title, "WRLD Atari (7800) - %s", base);
    return emu_lr_run(argv[1], title, 2, prosystem_input, prosystem_setup);
}
