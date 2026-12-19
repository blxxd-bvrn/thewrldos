/* WRLD Atari: one Atari entry point that selects the Atari 2600,
 * Atari 800/5200 or Atari 7800 core frontend from the ROM. */
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

static const char *ext_of(const char *p) {
    const char *slash = strrchr(p, '/');
    const char *bs = strrchr(p, '\\');
    const char *base = slash > bs ? slash : bs;
    base = base ? base + 1 : p;
    const char *dot = strrchr(base, '.');
    return dot ? dot + 1 : "";
}

static int has_7800_header(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0;
    unsigned char buf[128];
    size_t n = fread(buf, 1, sizeof buf, fp);
    fclose(fp);
    for (size_t i = 0; i + 8 <= n; i++) {
        if (!memcmp(buf + i, "ATARI7800", 8)) return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2 || !argv[1] || !argv[1][0]) {
        fprintf(stderr, "usage: wrldatari GAME.a26|GAME.a52|GAME.atr|GAME.a78\n");
        return 1;
    }
    const char *path = argv[1];
    const char *ext = ext_of(path);
    const char *bin = NULL;
    if (!strcasecmp(ext, "a26")) bin = "wrldatari2600";
    else if (!strcasecmp(ext, "a78")) bin = "wrldatari7800";
    else if (!strcasecmp(ext, "a52") || !strcasecmp(ext, "atr") || !strcasecmp(ext, "xex") ||
             !strcasecmp(ext, "xfd") || !strcasecmp(ext, "cas") || !strcasecmp(ext, "atx") ||
             !strcasecmp(ext, "car") || !strcasecmp(ext, "com") || !strcasecmp(ext, "rom"))
        bin = "wrldatari800";
    else if (!strcasecmp(ext, "bin")) {
        bin = has_7800_header(path) ? "wrldatari7800" : "wrldatari2600";
    } else {
        bin = "wrldatari2600";
    }

    /* These binaries sit beside wrldatari in /usr/local/bin on THE WRLD OS
     * Linux layer; fall back to PATH for development runs. */
    char exe[128];
    snprintf(exe, sizeof exe, "/usr/local/bin/%s", bin);
    char *args[3] = { (char *)bin, (char *)path, NULL };
    execv(exe, args);
    execvp(bin, args);
    fprintf(stderr, "wrldatari: cannot start %s: %s\n", bin, strerror(errno));
    return 1;
}
