/* WRLD ColecoVision: libretro frontend for the JollyCV core
 * (samples/linux-emu/jollycv, BSD-3-Clause).  The ColecoVision BIOS
 * (coleco.rom) is expected in C:\WRLD\BIOS and is not shipped with
 * THE WRLD OS. */
#include "emu_libretro.h"

static int coleco_input(emu_lr_t *lr, int port, int device, int index, int id) {
    (void)index;
    if (device != RETRO_DEVICE_JOYPAD) return 0;
    if (port != 0) return 0;
    const emu_keys_t *k = &lr->keys;

    /* Keypad digits use the Super Action Controller combinations that
     * JollyCV exposes on the RetroPad: B/A/Y/X + L2 for 1/2/3/4,
     * B/A/Y/X + R2 for 5/6/7/8, SELECT + L2/R2 for 9/0. */
    int key_1 = emu_key_down(k, '1');
    int key_2 = emu_key_down(k, '2');
    int key_3 = emu_key_down(k, '3');
    int key_4 = emu_key_down(k, '4');
    int key_5 = emu_key_down(k, '5');
    int key_6 = emu_key_down(k, '6');
    int key_7 = emu_key_down(k, '7');
    int key_8 = emu_key_down(k, '8');
    int key_9 = emu_key_down(k, '9');
    int key_0 = emu_key_down(k, '0');
    int key_star = emu_key_down(k, '*');
    int key_pound = emu_key_down(k, '#');

    switch (id) {
    case RETRO_DEVICE_ID_JOYPAD_UP:    return emu_lr_dir_up(k);
    case RETRO_DEVICE_ID_JOYPAD_DOWN:  return emu_lr_dir_down(k);
    case RETRO_DEVICE_ID_JOYPAD_LEFT:  return emu_lr_dir_left(k);
    case RETRO_DEVICE_ID_JOYPAD_RIGHT: return emu_lr_dir_right(k);
    case RETRO_DEVICE_ID_JOYPAD_B:     return emu_any_down(k, 'Z', 'J') || key_1 || key_5;
    case RETRO_DEVICE_ID_JOYPAD_A:     return emu_any_down(k, 'X', 'K') || key_2 || key_6;
    case RETRO_DEVICE_ID_JOYPAD_Y:     return key_3 || key_7;
    case RETRO_DEVICE_ID_JOYPAD_X:     return key_4 || key_8;
    case RETRO_DEVICE_ID_JOYPAD_SELECT:return key_9 || key_0 || key_star;
    case RETRO_DEVICE_ID_JOYPAD_START: return key_pound;
    case RETRO_DEVICE_ID_JOYPAD_L2:    return key_1 || key_2 || key_3 || key_4 || key_9;
    case RETRO_DEVICE_ID_JOYPAD_R2:    return key_5 || key_6 || key_7 || key_8 || key_0;
    case RETRO_DEVICE_ID_JOYPAD_L:     return emu_key_down(k, 'Q'); /* spinner - */
    case RETRO_DEVICE_ID_JOYPAD_R:     return emu_key_down(k, 'E'); /* spinner + */
    default: return 0;
    }
}

int main(int argc, char **argv) {
    if (argc < 2 || !argv[1] || !argv[1][0]) {
        fprintf(stderr, "usage: wrldcoleco GAME.col|GAME.rom\n");
        return 1;
    }
    const char *base = strrchr(argv[1], '/');
    base = base ? base + 1 : argv[1];
    char title[100];
    snprintf(title, sizeof title, "WRLD ColecoVision - %s", base);
    return emu_lr_run(argv[1], title, 2, coleco_input, NULL);
}
