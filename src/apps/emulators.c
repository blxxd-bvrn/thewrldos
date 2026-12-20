/* WRLD NES (Agnes), WRLD mGBA (Game Boy / Game Boy Color / Game Boy
 * Advance), WRLD Atari (Atari 2600, 5200/800 and 7800) and WRLD ColecoVision
 * (JollyCV): launchers for the Linux-layer emulator frontends.  The frontends
 * themselves live in samples/linux-emu and draw straight into /dev/wrld/window. */
#include "kernel.h"
#include "wm.h"
#include "apps.h"
#include "fs.h"

#define EMU_NES    "C:\\Linux\\usr\\local\\bin\\wrldnes"
#define EMU_MGBA   "C:\\Linux\\usr\\local\\bin\\wrldmgba"
#define EMU_SNES   "C:\\Linux\\usr\\local\\bin\\wrldsnes"
#define EMU_ATARI  "C:\\Linux\\usr\\local\\bin\\wrldatari"
#define EMU_COLECO "C:\\Linux\\usr\\local\\bin\\wrldcoleco"
#define COLECO_BIOS "C:\\WRLD\\BIOS\\coleco.rom"

enum { EMU_KIND_NES, EMU_KIND_MGBA, EMU_KIND_SNES, EMU_KIND_ATARI, EMU_KIND_COLECO };

static void emu_pick_nes(void *ctx, const char *path);
static void emu_pick_mgba(void *ctx, const char *path);
static void emu_pick_snes(void *ctx, const char *path);
static void emu_pick_atari(void *ctx, const char *path);
static void emu_pick_coleco(void *ctx, const char *path);

/* THE WRLD OS path -> the path a Linux program sees (the same conversion as
 * lxpath::wrld_to_linux in the kernel's Linux layer). */
static void emu_linux_path(const char *w, char *out, int cap) {
    int o = 0;
    if (cap <= 0) return;
    if (strlen(w) >= 8 && !strncasecmp(w, "C:\\Linux", 8) && (w[8] == 0 || w[8] == '\\')) {
        const char *p = w + 8;
        if (*p == '\\') { if (o < cap - 1) out[o++] = '/'; p++; }
        else if (*p == 0) { if (o < cap - 1) out[o++] = '/'; }
        while (*p && o < cap - 1) { out[o++] = *p == '\\' ? '/' : *p; p++; }
    } else if (w[0] && w[1] == ':') {
        if (o < cap - 1) out[o++] = '/';
        if (o < cap - 1) out[o++] = 'm';
        if (o < cap - 1) out[o++] = 'n';
        if (o < cap - 1) out[o++] = 't';
        if (o < cap - 1) out[o++] = '/';
        if (o < cap - 1) out[o++] = (char)tolower((unsigned char)w[0]);
        const char *p = w + 2;
        while (*p && o < cap - 1) { out[o++] = *p == '\\' ? '/' : *p; p++; }
    } else {
        const char *p = w;
        while (*p && o < cap - 1) { out[o++] = *p == '\\' ? '/' : *p; p++; }
    }
    out[o] = 0;
}

static bool emu_ext_is(const char *e, const char *a, const char *b, const char *c, const char *d) {
    return !strcasecmp(e, a) || (b && !strcasecmp(e, b)) || (c && !strcasecmp(e, c)) || (d && !strcasecmp(e, d));
}

static void emu_open(int kind, const char *path) {
#ifdef __x86_64__
    const char *exe, *label, *prog;
    switch (kind) {
    case EMU_KIND_NES:    exe = EMU_NES;    label = "WRLD NES";    prog = "wrldnes"; break;
    case EMU_KIND_MGBA:   exe = EMU_MGBA;   label = "WRLD mGBA";   prog = "wrldmgba"; break;
    case EMU_KIND_SNES:   exe = EMU_SNES;   label = "WRLD Snes9x"; prog = "wrldsnes"; break;
    case EMU_KIND_ATARI:  exe = EMU_ATARI;  label = "WRLD Atari";  prog = "wrldatari"; break;
    default:              exe = EMU_COLECO; label = "WRLD ColecoVision"; prog = "wrldcoleco"; break;
    }
    if (!path || !*path) {
        if (kind == EMU_KIND_NES)
            file_dialog("Open NES ROM", USER_DOCS, false, ".nes", emu_pick_nes, NULL);
        else if (kind == EMU_KIND_MGBA)
            file_dialog("Open Game Boy or GBA ROM", USER_DOCS, false, NULL, emu_pick_mgba, NULL);
        else if (kind == EMU_KIND_SNES)
            file_dialog("Open Super Nintendo ROM", USER_DOCS, false, NULL, emu_pick_snes, NULL);
        else if (kind == EMU_KIND_ATARI) {
            file_dialog("Open Atari ROM", USER_DOCS, false, NULL, emu_pick_atari, NULL);
        } else {
            if (!vfs_resolve(COLECO_BIOS, NULL)) {
                msgbox(label,
                       "ColecoVision needs the ColecoVision BIOS (coleco.rom), which is not\n"
                       "included with " OS_NAME ".\n\n"
                       "Copy your own BIOS file to C:\\WRLD\\BIOS\\coleco.rom and try again.",
                       MBI_WARNING, MBX_OK, NULL, NULL);
                return;
            }
            file_dialog("Open ColecoVision ROM", USER_DOCS, false, NULL, emu_pick_coleco, NULL);
        }
        return;
    }
    vnode_t *n = vfs_resolve(path, NULL);
    if (!n || n->dir) {
        msgbox(label, "That ROM file was not found.", MBI_ERROR, MBX_OK, NULL, NULL);
        return;
    }
    char full[512];
    vfs_path(n, full, sizeof full);
    const char *e = vfs_ext(n->name);
    bool ext_ok = false;
    const char *ask = NULL;
    uint32_t min_size = 2;
    if (kind == EMU_KIND_NES) {
        ext_ok = !strcasecmp(e, "nes");
        ask = "Choose an NES ROM (.nes).";
        min_size = 16;
    } else if (kind == EMU_KIND_MGBA) {
        ext_ok = emu_ext_is(e, "gb", "gbc", "gba", NULL);
        ask = "Choose a Game Boy, Game Boy Color or Game Boy Advance ROM (.gb, .gbc or .gba).";
        min_size = 0xC0;
    } else if (kind == EMU_KIND_SNES) {
        ext_ok = emu_ext_is(e, "smc", "sfc", "fig", "swc");
        ask = "Choose a Super Nintendo ROM (.smc or .sfc).";
        min_size = 1024;
    } else if (kind == EMU_KIND_ATARI) {
        ext_ok = emu_ext_is(e, "a26", "a52", "a78", "atr") ||
                 emu_ext_is(e, "xex", "xfd", "cas", "atx") ||
                 emu_ext_is(e, "car", "rom", "bin", "com");
        ask = "Choose an Atari ROM (.a26, .a52, .a78, .atr, .xex, .bin or .rom).";
        min_size = 8;
    } else {
        ext_ok = emu_ext_is(e, "col", "cv", "rom", "bin");
        ask = "Choose a ColecoVision ROM (.col, .cv, .rom or .bin).";
        min_size = 1024;
    }
    if (!ext_ok) {
        msgbox(label, ask, MBI_WARNING, MBX_OK, NULL, NULL);
        return;
    }
    if (kind == EMU_KIND_NES && (n->size < min_size || !n->data || memcmp(n->data, "NES\x1a", 4) != 0)) {
        msgbox(label, "That file is not an iNES ROM image.", MBI_ERROR, MBX_OK, NULL, NULL);
        return;
    }
    if (kind == EMU_KIND_MGBA && n->size < min_size) {
        msgbox(label, "That file is too small to be a Game Boy or Game Boy Advance ROM.", MBI_ERROR, MBX_OK, NULL, NULL);
        return;
    }
    if (kind == EMU_KIND_ATARI && n->size < min_size) {
        msgbox(label, "That file is too small to be an Atari ROM.", MBI_ERROR, MBX_OK, NULL, NULL);
        return;
    }
    if (kind == EMU_KIND_COLECO) {
        if (!vfs_resolve(COLECO_BIOS, NULL)) {
            msgbox(label,
                   "ColecoVision needs the ColecoVision BIOS (coleco.rom), which is not\n"
                   "included with " OS_NAME ".\n\n"
                   "Copy your own BIOS file to C:\\WRLD\\BIOS\\coleco.rom and try again.",
                   MBI_WARNING, MBX_OK, NULL, NULL);
            return;
        }
        if (n->size < min_size) {
            msgbox(label, "That file is too small to be a ColecoVision ROM.", MBI_ERROR, MBX_OK, NULL, NULL);
            return;
        }
    }
    if (!vfs_resolve(exe, NULL)) {
        msgbox(label, "This image was built without the emulator frontends (the 64-bit edition includes them).",
               MBI_ERROR, MBX_OK, NULL, NULL);
        return;
    }
    char lxpath[600];
    emu_linux_path(full, lxpath, sizeof lxpath);
    char *argv[3] = { (char *)prog, lxpath, NULL };
    char *env[] = { "PATH=/usr/local/bin:/usr/bin:/bin", "HOME=/home/user", "USER=user", "LOGNAME=user",
                    "SHELL=/bin/sh", "LANG=C.UTF-8", "PWD=/home/user", NULL };
    char err[200];
    err[0] = 0;
    extern int lx_launch(const char *wrld_path, int argc, char **argv, char **envp, char *err, int ecap);
    int pid = lx_launch(exe, 2, argv, env, err, sizeof err);
    if (pid < 0) {
        char msg[320];
        snprintf(msg, sizeof msg, "%s could not start.\n\n%s", label, err[0] ? err : "The Linux layer is not available.");
        msgbox(label, msg, MBI_ERROR, MBX_OK, NULL, NULL);
    } else {
        klog("emulator: %s started as pid %d for %s", prog, pid, full);
    }
#else
    (void)kind; (void)path;
    msgbox("Emulator", "The NES, Game Boy, Atari and ColecoVision emulators run on the 64-bit edition of " OS_NAME ".", MBI_WARNING, MBX_OK, NULL, NULL);
#endif
}

static void emu_pick_nes(void *ctx, const char *path) { (void)ctx; emu_open(EMU_KIND_NES, path); }
static void emu_pick_mgba(void *ctx, const char *path) { (void)ctx; emu_open(EMU_KIND_MGBA, path); }
static void emu_pick_snes(void *ctx, const char *path) { (void)ctx; emu_open(EMU_KIND_SNES, path); }
static void emu_pick_atari(void *ctx, const char *path) { (void)ctx; emu_open(EMU_KIND_ATARI, path); }
static void emu_pick_coleco(void *ctx, const char *path) { (void)ctx; emu_open(EMU_KIND_COLECO, path); }

void emulator_nes_open(const char *path) { emu_open(EMU_KIND_NES, path); }
void emulator_mgba_open(const char *path) { emu_open(EMU_KIND_MGBA, path); }
void emulator_snes_open(const char *path) { emu_open(EMU_KIND_SNES, path); }
void emulator_atari_open(const char *path) { emu_open(EMU_KIND_ATARI, path); }
void emulator_coleco_open(const char *path) { emu_open(EMU_KIND_COLECO, path); }
