/* WRLD NES (Agnes) and WRLD mGBA (Game Boy / Game Boy Color / Game Boy
 * Advance): launchers for the Linux-layer emulator frontends.  The frontends
 * themselves live in samples/linux-emu and draw straight into /dev/wrld/window. */
#include "kernel.h"
#include "wm.h"
#include "apps.h"
#include "fs.h"

#define EMU_NES  "C:\\Linux\\usr\\local\\bin\\wrldnes"
#define EMU_MGBA "C:\\Linux\\usr\\local\\bin\\wrldmgba"

enum { EMU_KIND_NES, EMU_KIND_MGBA };

static void emu_pick_nes(void *ctx, const char *path);
static void emu_pick_mgba(void *ctx, const char *path);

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

static void emu_open(int kind, const char *path) {
#ifdef __x86_64__
    const char *exe = kind == EMU_KIND_NES ? EMU_NES : EMU_MGBA;
    const char *label = kind == EMU_KIND_NES ? "WRLD NES" : "WRLD mGBA";
    if (!path || !*path) {
        if (kind == EMU_KIND_NES)
            file_dialog("Open NES ROM", USER_DOCS, false, ".nes", emu_pick_nes, NULL);
        else
            file_dialog("Open Game Boy or GBA ROM", USER_DOCS, false, NULL, emu_pick_mgba, NULL);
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
    bool nes = kind == EMU_KIND_NES;
    bool ext_ok = nes ? !strcasecmp(e, "nes")
                      : (!strcasecmp(e, "gb") || !strcasecmp(e, "gbc") || !strcasecmp(e, "gba"));
    if (!ext_ok) {
        msgbox(label, nes ? "Choose an NES ROM (.nes)." : "Choose a Game Boy, Game Boy Color or Game Boy Advance ROM (.gb, .gbc or .gba).",
               MBI_WARNING, MBX_OK, NULL, NULL);
        return;
    }
    uint32_t min_size = nes ? 16u : 0xC0u;
    if (n->size < min_size || (nes && (!n->data || memcmp(n->data, "NES\x1a", 4) != 0))) {
        msgbox(label, nes ? "That file is not an iNES ROM image." : "That file is too small to be a Game Boy or Game Boy Advance ROM.",
               MBI_ERROR, MBX_OK, NULL, NULL);
        return;
    }
    if (!vfs_resolve(exe, NULL)) {
        msgbox(label, "This image was built without the emulator frontends (the 64-bit edition includes them).",
               MBI_ERROR, MBX_OK, NULL, NULL);
        return;
    }
    char lxpath[600];
    emu_linux_path(full, lxpath, sizeof lxpath);
    char *argv[3] = { (char *)(nes ? "wrldnes" : "wrldmgba"), lxpath, NULL };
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
        klog("emulator: %s started as pid %d for %s", nes ? "wrldnes" : "wrldmgba", pid, full);
    }
#else
    (void)kind; (void)path;
    msgbox("Emulator", "The NES and Game Boy emulators run on the 64-bit edition of " OS_NAME ".", MBI_WARNING, MBX_OK, NULL, NULL);
#endif
}

static void emu_pick_nes(void *ctx, const char *path) { (void)ctx; emu_open(EMU_KIND_NES, path); }
static void emu_pick_mgba(void *ctx, const char *path) { (void)ctx; emu_open(EMU_KIND_MGBA, path); }

void emulator_nes_open(const char *path) { emu_open(EMU_KIND_NES, path); }
void emulator_mgba_open(const char *path) { emu_open(EMU_KIND_MGBA, path); }
