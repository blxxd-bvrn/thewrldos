/* Windows Memory Diagnostic (mdsched): writes test patterns into memory borrowed from the
 * kernel heap and reads them back (address, solid bits, checkerboard and random patterns),
 * a little at a time so the desktop keeps working. Memory already in use is not tested.
 * The result goes to C:\WRLD\Logs\MemoryDiagnostic.txt. */
#include "admin.h"

#define CHUNK (1u << 20)
#define MAXCHUNKS 256
#define STEP (256u * 1024)
enum { T_ADDR, T_ZERO, T_ONES, T_CHECK, T_RANDOM, T_N };
static const char *test_names[T_N] = { "Address test", "Solid bits (zeros)", "Solid bits (ones)", "Checkerboard", "Random pattern" };
static const struct { const char *name, *desc; int mb, passes, ntests; } levels[3] = {
    { "Basic", "Address and checkerboard tests, 16 MB, one pass", 16, 1, 2 },
    { "Standard", "All five tests, up to 64 MB, one pass", 64, 1, 5 },
    { "Extended", "All five tests, up to 256 MB, two passes", 256, 2, 5 },
};
static const int basic_tests[2] = { T_ADDR, T_CHECK };

typedef struct {
    int level; bool running, done, cancelled;
    uint32_t *chunks[MAXCHUNKS]; int nchunks;
    int pass, ti, chunk; uint32_t off; bool verify;
    uint64_t work, total;                   /* bytes written and read so far, of all */
    uint32_t errors; uintptr_t first_bad; uint32_t want, got;
    uint32_t seed, started;
    char result[300];
} md_t;
static window_t *md_win;

static int test_at(md_t *m, int i) { return m->level == 0 ? basic_tests[i] : i; }
static uint32_t pattern(int test, uint32_t *p, uint32_t *rnd) {
    switch (test) {
    case T_ADDR: return (uint32_t)(uintptr_t)p ^ 0x5A5A0000u;
    case T_ZERO: return 0;
    case T_ONES: return 0xFFFFFFFFu;
    case T_CHECK: return ((uintptr_t)p >> 2) & 1 ? 0xAAAAAAAAu : 0x55555555u;
    default: *rnd = *rnd * 1664525u + 1013904223u; return *rnd;
    }
}
static void md_free(md_t *m) { for (int i = 0; i < m->nchunks; i++) kfree(m->chunks[i]); m->nchunks = 0; }
static void md_log(md_t *m) {
    char b[700], when[20]; adm_now(when, sizeof when);
    int n = snprintf(b, sizeof b, "Windows Memory Diagnostic - %s\r\nTest mix: %s (%s)\r\nMemory tested: %d MB of %u MB installed\r\nResult: %s\r\n",
                     when, levels[m->level].name, levels[m->level].desc, m->nchunks, (unsigned)(mm_phys_total() >> 20), m->result);
    vfs_mkdir_p("C:\\WRLD\\Logs");
    vfs_write_file("C:\\WRLD\\Logs\\MemoryDiagnostic.txt", b, n);
}
static void md_end(window_t *w, md_t *m) {
    wm_set_timer(w, 0, NULL);
    m->running = false; m->done = true;
    uint32_t s = (timer_ticks() - m->started) / 1000;
    if (m->cancelled) snprintf(m->result, sizeof m->result, "The test was cancelled after %u:%02u. %s", s / 60, s % 60, m->errors ? "Memory errors were found before it stopped." : "No errors were found up to then.");
    else if (m->errors) snprintf(m->result, sizeof m->result, "Hardware problems were detected: %u memory error(s). The first was at address 0x%llx (expected %08x, read %08x). Contact the computer manufacturer or replace the memory.", m->errors, (unsigned long long)m->first_bad, m->want, m->got);
    else snprintf(m->result, sizeof m->result, "No memory errors were detected in %d MB (%u:%02u).", m->nchunks, s / 60, s % 60);
    md_log(m);
    md_free(m);
    notify_balloon("Windows Memory Diagnostic", m->result);
    w->dirty = true;
}
static void md_tick(window_t *w) {
    md_t *m = w->data;
    if (!m->running) return;
    uint32_t t0 = timer_ticks();
    int ntests = levels[m->level].ntests;
    while (timer_ticks() - t0 < 25) {
        if (m->chunk >= m->nchunks) {
            m->chunk = 0;
            if (!m->verify) m->verify = true;
            else {
                m->verify = false;
                if (++m->ti >= ntests) { m->ti = 0; if (++m->pass >= levels[m->level].passes) { md_end(w, m); return; } }
            }
            m->seed = 0x12345678u + m->ti * 977u + m->pass;
            continue;
        }
        int test = test_at(m, m->ti);
        volatile uint32_t *p = (volatile uint32_t *)((uint8_t *)m->chunks[m->chunk] + m->off);
        uint32_t words = STEP / 4;
        if (!m->verify) {
            for (uint32_t i = 0; i < words; i++) p[i] = pattern(test, (uint32_t *)&p[i], &m->seed);
        } else {
            for (uint32_t i = 0; i < words; i++) {
                uint32_t want = pattern(test, (uint32_t *)&p[i], &m->seed), got = p[i];
                if (got != want) { if (!m->errors) { m->first_bad = (uintptr_t)&p[i]; m->want = want; m->got = got; } m->errors++; }
            }
        }
        m->work += STEP;
        m->off += STEP;
        if (m->off >= CHUNK) { m->off = 0; m->chunk++; }
    }
    w->dirty = true;
}
static void md_start(window_t *w, md_t *m) {
    md_free(m);
    uint64_t freeb = mm_total() > mm_used() ? mm_total() - mm_used() : 0;
    int want = MIN(levels[m->level].mb, (int)(freeb / 2 / CHUNK));
    want = MIN(want, MAXCHUNKS);
    for (int i = 0; i < want; i++) { void *p = kmalloc(CHUNK); if (!p) break; m->chunks[m->nchunks++] = p; }
    if (!m->nchunks) { msgbox("Windows Memory Diagnostic", "There is not enough free memory to run the test now. Close some programs and try again.", MBI_WARNING, MBX_OK, NULL, NULL); return; }
    m->pass = m->ti = m->chunk = 0; m->off = 0; m->verify = false;
    m->work = 0; m->total = (uint64_t)m->nchunks * CHUNK * 2 * levels[m->level].ntests * levels[m->level].passes;
    m->errors = 0; m->first_bad = 0; m->seed = 0x12345678u;
    m->running = true; m->done = false; m->cancelled = false;
    m->started = timer_ticks();
    wm_set_timer(w, 10, md_tick);
}
static void md_paint(window_t *w) {
    md_t *m = w->data; canvas_t *c = w->surf;
    gfx_clear(c, m->running ? HEX(0x00187A) : T.face);
    if (m->running) {
        /* the blue screen Windows shows while it tests */
        draw_text_centered(c, FONT_LARGE_BOLD, R(0, 16, c->w, 24), "Windows Memory Diagnostic", WHITE);
        char b[160];
        int pct = m->total ? (int)(m->work * 100 / m->total) : 0;
        snprintf(b, sizeof b, "Testing %d MB of memory (%s). This will take a few moments.", m->nchunks, levels[m->level].name);
        draw_text_centered(c, FONT_UI, R(0, 54, c->w, 18), b, WHITE);
        snprintf(b, sizeof b, "Running test pass %d of %d: %d%% complete", m->pass + 1, levels[m->level].passes, pct);
        draw_text_centered(c, FONT_UI, R(0, 92, c->w, 18), b, WHITE);
        draw_progress(c, R(40, 116, c->w - 80, 18), pct);
        snprintf(b, sizeof b, "Test %d of %d: %s (%s)", m->ti + 1, levels[m->level].ntests, test_names[test_at(m, m->ti)], m->verify ? "checking" : "writing");
        draw_text_centered(c, FONT_UI, R(0, 146, c->w, 18), b, HEX(0xC8D4FF));
        draw_text_centered(c, FONT_UI, R(0, 180, c->w, 18), m->errors ? "Status: Hardware problems have been detected." : "Status: No problems have been detected yet.", m->errors ? HEX(0xFFD040) : WHITE);
        if (ui_button(w, R(c->w / 2 - 45, c->h - 40, 90, 26), "Cancel")) { m->cancelled = true; md_end(w, m); }
        return;
    }
    adm_header(c, R(0, 0, c->w, 52), ICON_CP_DEVICES, "Windows Memory Diagnostic", "Check your computer for memory problems");
    int y = 64;
    draw_text_wrapped(c, FONT_UI, 14, y, c->w - 28, "Memory problems can cause your computer to lose information or stop working. The test writes patterns into free memory and reads them back; memory that programs are using is not tested.", T.text, 2);
    y += 52;
    draw_text(c, FONT_UI_BOLD, 14, y, "Test mix:", T.text); y += 22;
    for (int i = 0; i < 3; i++) {
        if (ui_radio(w, 24, y, levels[i].name, m->level == i)) m->level = i;
        draw_text(c, FONT_SMALL, 120, y + 2, levels[i].desc, T.gray_text);
        y += 24;
    }
    char b[120];
    uint64_t freeb = mm_total() > mm_used() ? mm_total() - mm_used() : 0;
    snprintf(b, sizeof b, "Installed memory: %u MB   Free kernel heap: %u MB", (unsigned)(mm_phys_total() >> 20), freeb >> 20);
    draw_text(c, FONT_UI, 14, y + 4, b, T.gray_text);
    y += 30;
    if (m->done) {
        draw_group(c, R(10, y, c->w - 20, 76), "Last result");
        draw_text_wrapped(c, FONT_UI, 22, y + 20, c->w - 44, m->result, m->errors ? HEX(0xC02020) : T.text, 2);
    }
    if (ui_button_ex(w, R(c->w - 258, c->h - 36, 120, 26), "Check now", true, true)) md_start(w, m);
    if (ui_button_ex(w, R(c->w - 132, c->h - 36, 120, 26), "View log", vfs_resolve("C:\\WRLD\\Logs\\MemoryDiagnostic.txt", NULL) != NULL, false))
        notepad_open("C:\\WRLD\\Logs\\MemoryDiagnostic.txt");
}
static bool md_close(window_t *w) { md_t *m = w->data; if (m->running) { m->cancelled = true; md_end(w, m); } return true; }
static void md_destroy(window_t *w) { md_t *m = w->data; md_free(m); kfree(m); md_win = NULL; }
void mdsched_open(void) {
    if (md_win && wm_alive(md_win)) { wm_focus(md_win); return; }
    md_t *m = kzalloc(sizeof *m);
    if (!m) return;
    m->level = 1;
    window_t *w = wm_create("Windows Memory Diagnostic", -1, -1, 560, 400, WF_NO_MAX);
    w->data = m; w->paint = md_paint; w->close = md_close; w->destroy = md_destroy; w->icon = ICON_CP_DEVICES;
    wm_center(w);
    md_win = w;
}
