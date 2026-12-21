/* WRLD Atari 800 / 5200: libretro frontend for the Atari800 core
 * (samples/linux-emu/atari800, GPLv2). */
#include "emu_libretro.h"

static int atari_retrokey_down(const emu_keys_t *k, unsigned id) {
    if (id == RETROK_UP)        return emu_lr_dir_up(k);
    if (id == RETROK_DOWN)      return emu_lr_dir_down(k);
    if (id == RETROK_LEFT)      return emu_lr_dir_left(k);
    if (id == RETROK_RIGHT)     return emu_lr_dir_right(k);
    if (id == RETROK_RETURN)    return emu_key_down(k, WK_ENTER);
    if (id == RETROK_BACKSPACE) return emu_key_down(k, WK_BACKSPACE);
    if (id == RETROK_ESCAPE)    return emu_key_down(k, WK_ESC);
    if (id == RETROK_TAB)       return emu_key_down(k, WK_TAB);
    if (id == RETROK_LSHIFT)    return emu_key_down(k, WK_LSHIFT);
    if (id == RETROK_RSHIFT)    return emu_key_down(k, WK_RSHIFT);
    if (id == RETROK_DELETE)    return emu_key_down(k, WK_DELETE);
    if (id == RETROK_HOME)      return emu_key_down(k, WK_HOME);
    if (id == RETROK_END)       return emu_key_down(k, WK_END);
    if (id == RETROK_PAGEUP)    return emu_key_down(k, WK_PGUP);
    if (id == RETROK_PAGEDOWN)  return emu_key_down(k, WK_PGDN);
    if (id == RETROK_INSERT)    return emu_key_down(k, WK_INSERT);
    if (id == RETROK_F1)        return emu_key_down(k, WK_F1);
    if (id == RETROK_F2)        return emu_key_down(k, WK_F2);
    if (id == RETROK_F3)        return emu_key_down(k, WK_F3);
    if (id == RETROK_F4)        return emu_key_down(k, WK_F4);
    if (id == RETROK_F5)        return emu_key_down(k, WK_F5);
    if (id == RETROK_F6)        return emu_key_down(k, WK_F6);
    if (id >= RETROK_a && id <= RETROK_z)
        return emu_key_down(k, (int)('A' + (id - RETROK_a)));
    if (id >= RETROK_0 && id <= RETROK_9)
        return emu_key_down(k, (int)('0' + (id - RETROK_0)));
    if (id < 32 || id > 126) return 0;              /* Atari800 polls 320 ids every frame */
    for (int c = 32; c < 127; c++) {
        if (emu_lr_ascii_to_retrokey((unsigned char)c) != (int)id) continue;
        int key = (c >= 'a' && c <= 'z') ? (c - 'a' + 'A') : c;
        if (emu_key_down(k, key)) return 1;
    }
    return 0;
}

static int atari_input(emu_lr_t *lr, int port, int device, int index, int id) {
    (void)index;
    const emu_keys_t *k = &lr->keys;
    if (device == RETRO_DEVICE_KEYBOARD) return atari_retrokey_down(k, (unsigned)id);
    if (device != RETRO_DEVICE_JOYPAD) return 0;
    if (port == 1) {
        if (id == RETRO_DEVICE_ID_JOYPAD_UP)    return emu_key_down(k, 'I');
        if (id == RETRO_DEVICE_ID_JOYPAD_DOWN)  return emu_key_down(k, 'K');
        if (id == RETRO_DEVICE_ID_JOYPAD_LEFT)  return emu_key_down(k, 'J');
        if (id == RETRO_DEVICE_ID_JOYPAD_RIGHT) return emu_key_down(k, 'L');
        if (id == RETRO_DEVICE_ID_JOYPAD_B)     return emu_any_down(k, 'G', 'H');
        return 0;
    }
    if (port != 0) return 0;
    switch (id) {
    case RETRO_DEVICE_ID_JOYPAD_UP:     return emu_lr_dir_up(k);
    case RETRO_DEVICE_ID_JOYPAD_DOWN:   return emu_lr_dir_down(k);
    case RETRO_DEVICE_ID_JOYPAD_LEFT:   return emu_lr_dir_left(k);
    case RETRO_DEVICE_ID_JOYPAD_RIGHT:  return emu_lr_dir_right(k);
    case RETRO_DEVICE_ID_JOYPAD_B:      return emu_any_down(k, 'Z', 'J'); /* Fire 1 */
    case RETRO_DEVICE_ID_JOYPAD_A:      return emu_any_down(k, 'X', 'K'); /* Fire 2 */
    case RETRO_DEVICE_ID_JOYPAD_Y:      return emu_key_down(k, ' ');      /* Space/Fire 3 */
    case RETRO_DEVICE_ID_JOYPAD_X:      return emu_key_down(k, WK_ENTER); /* Return */
    case RETRO_DEVICE_ID_JOYPAD_SELECT: return emu_lr_select(k);          /* Select */
    case RETRO_DEVICE_ID_JOYPAD_START:  return emu_lr_start(k);           /* Start */
    case RETRO_DEVICE_ID_JOYPAD_L:      return emu_key_down(k, WK_F3);    /* Option */
    case RETRO_DEVICE_ID_JOYPAD_R2:     return emu_key_down(k, WK_F1);    /* Help */
    case RETRO_DEVICE_ID_JOYPAD_L2:     return 0;                         /* Esc closes the window */
    default: return 0;
    }
}

static void atari800_setup(emu_lr_t *lr) {
    /* The desktop frontend feeds the Atari800 keyboard through input_state
     * polling (the core's default poll path). */
    emu_lr_set_option(lr, "atari800_keyboard", "poll");
}

int main(int argc, char **argv) {
    if (argc < 2 || !argv[1] || !argv[1][0]) {
        fprintf(stderr, "usage: wrldatari800 GAME.atr|GAME.xex|GAME.a52\n");
        return 1;
    }
    const char *base = strrchr(argv[1], '/');
    base = base ? base + 1 : argv[1];
    char title[100];
    snprintf(title, sizeof title, "WRLD Atari (800/5200) - %s", base);
    return emu_lr_run(argv[1], title, 2, atari_input, atari800_setup);
}
