/* Copy-on-write fork checks: private mappings, heap/brk, data, stack,
 * MAP_SHARED, and several children sharing the parent's pages at once. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails, checks;
static int global_word = 0x12345678;

static void check(const char *what, int ok) {
    checks++;
    if (!ok) fails++;
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
}
static unsigned char pat1(size_t i) { return (unsigned char)(i * 131u + (i >> 8) * 17u + 7u); }
static unsigned char pat2(size_t i) { return (unsigned char)(pat1(i) ^ 0xA5u); }
static unsigned char pat3(size_t i) { return (unsigned char)(pat1(i) + 0x3Du); }
static unsigned char patc(size_t i, int k) { return (unsigned char)(pat1(i) ^ (0x11u * (unsigned)(k + 1))); }
static int same(const unsigned char *p, size_t n, unsigned char (*pat)(size_t)) {
    for (size_t i = 0; i < n; i++) if (p[i] != pat(i)) return 0;
    return 1;
}
static void fill(unsigned char *p, size_t n, unsigned char (*pat)(size_t)) {
    for (size_t i = 0; i < n; i++) p[i] = pat(i);
}
static int wait_ok(pid_t pid, int want) {
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) return 0;
    return WIFEXITED(st) && WEXITSTATUS(st) == want;
}

int main(void) {
    size_t n = 1u << 20;
    unsigned char *priv = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check("mmap private region", priv != MAP_FAILED);
    if (priv == MAP_FAILED) return 1;
    fill(priv, n, pat1);

    /* One child writes the whole region; the parent must still see its bytes. */
    pid_t pid = fork();
    check("fork private", pid >= 0);
    if (pid == 0) {
        int ok = same(priv, n, pat1);
        fill(priv, n, pat2);
        ok = ok && same(priv, n, pat2) && global_word == 0x12345678;
        _exit(ok ? 0 : 1);
    }
    check("child saw its snapshot and wrote its own pages", wait_ok(pid, 0));
    check("parent private mapping unchanged after child writes", same(priv, n, pat1));
    fill(priv, n / 2, pat3);
    check("parent writes after child exit", same(priv, n / 2, pat3));

    /* Shared anonymous memory must stay shared across fork (not COW). */
    int *sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check("mmap shared region", sh != MAP_FAILED);
    if (sh == MAP_FAILED) return 1;
    *sh = 7;
    pid = fork();
    if (pid == 0) { *sh = 0x5A5A1234; _exit(0); }
    check("shared child exits", wait_ok(pid, 0));
    check("MAP_SHARED page stays shared after fork", *sh == 0x5A5A1234);

    /* Heap, .data and stack pages are COW too. */
    unsigned char *heap = malloc(1u << 16);
    check("malloc heap block", heap != NULL);
    if (!heap) return 1;
    fill(heap, 1u << 16, pat1);
    int stack_word = 0x0BADF00D;
    pid = fork();
    if (pid == 0) {
        int ok = global_word == 0x12345678 && stack_word == 0x0BADF00D && same(heap, 1u << 16, pat1);
        global_word = 0x0F0F0F0F; stack_word = 0x77777777; fill(heap, 1u << 16, pat2);
        ok = ok && global_word == 0x0F0F0F0F && stack_word == 0x77777777 && same(heap, 1u << 16, pat2);
        _exit(ok ? 0 : 1);
    }
    check("child heap/data/stack copy", wait_ok(pid, 0));
    check("parent heap/data/stack unchanged", global_word == 0x12345678 && stack_word == 0x0BADF00D && same(heap, 1u << 16, pat1));

    /* Three children share one page set at the same time. The parent then
     * writes first (splitting its copy), releases them through a pipe, and
     * each child checks it still has its snapshot before writing its own. */
    unsigned char *multi = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check("mmap multi-child region", multi != MAP_FAILED);
    if (multi == MAP_FAILED) return 1;
    fill(multi, n, pat1);
    int pfd[2];
    check("pipe for child gate", pipe(pfd) == 0);
    pid_t kids[3];
    for (int k = 0; k < 3; k++) {
        kids[k] = fork();
        if (kids[k] == 0) {
            close(pfd[1]);
            char gate;
            if (read(pfd[0], &gate, 1) != 1) _exit(2);
            int ok = same(multi, n, pat1);            /* snapshot from before parent's write */
            fill(multi, n, pat2);
            for (size_t i = 0; i < n; i++) multi[i] = patc(i, k);
            for (size_t i = 0; i < n; i++) if (multi[i] != patc(i, k)) ok = 0;
            _exit(ok ? 0 : 1);
        }
    }
    fill(multi, n, pat3);                              /* parent splits its pages while 3 kids share */
    check("parent wrote its private pages before releasing children", same(multi, n, pat3));
    char go[3] = { 'a', 'b', 'c' };
    check("release children through pipe", write(pfd[1], go, sizeof go) == 3);
    int all_ok = 1;
    for (int k = 0; k < 3; k++) all_ok &= wait_ok(kids[k], 0);
    check("three COW children had independent snapshots", all_ok);
    check("parent multi-child pages stayed intact", same(multi, n, pat3));

    printf("cow: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
