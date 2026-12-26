/* kernel32.dll / advapi32.dll / shell32.dll implementation */
#include "w32.h"
#include "smp.h"

#define P w32_cur()
#define STD_IN_H  0x11
#define STD_OUT_H 0x12
#define STD_ERR_H 0x13
#define INVALID_HANDLE ((HANDLE)(intptr_t)-1)   /* INVALID_HANDLE_VALUE: all ones on x86 and x64 */
#define HFILE_BASE 0x100
static inline void set_err(uint32_t e) { w32_proc_t *p = P; if (p) p->last_error = e; }

/* ---------------- console I/O ---------------- */
int w32_console_write(w32_proc_t *p, int fd, const char *s, int n) {
    if (!p) return n;
    if (!p->con) {
        /* GUI program writing to stdout: allocate a console on demand */
        window_t *w; p->con = terminal_new_console(path_basename(p->path), &w);
        if (!p->con) return n;                                /* out of memory: the output is dropped */
        p->own_console = true; p->in = p->con;
        w->pid = p->pid;
    }
    if (fd == 2) p->con->write(p->con, "\x1b[91m", 5);
    /* convert \r\n to \n */
    int start = 0;
    for (int i = 0; i < n; i++) if (s[i] == '\r' && i + 1 < n && s[i + 1] == '\n') { if (i > start) p->con->write(p->con, s + start, i - start); start = i + 1; }
    if (n > start) p->con->write(p->con, s + start, n - start);
    if (fd == 2) p->con->write(p->con, "\x1b[0m", 4);
    return n;
}
static bool fill_stdin(w32_proc_t *p) {
    if (p->stdin_pos < p->stdin_len) return true;
    console_t *in = p->in ? p->in : p->con;
    if (!in) return false;
    char line[1000];
    int n = in->readline(in, line, sizeof line);
    if (n < 0) return false;
    p->stdin_len = 0; p->stdin_pos = 0;
    memcpy(p->stdin_buf, line, n); p->stdin_buf[n] = '\n'; p->stdin_len = n + 1;
    return true;
}
int w32_stdin_getc(w32_proc_t *p) { if (!fill_stdin(p)) return -1; return (uint8_t)p->stdin_buf[p->stdin_pos++]; }
int w32_stdin_read(w32_proc_t *p, char *buf, int n) {
    if (!fill_stdin(p)) return 0;
    int k = MIN(n, p->stdin_len - p->stdin_pos);
    memcpy(buf, p->stdin_buf + p->stdin_pos, k); p->stdin_pos += k;
    return k;
}

/* ---------------- handles ---------------- */
static w32_handle_t *hget(uintptr_t h) {
    if (h >> 31 >> 1) return NULL;
    w32_proc_t *p = P; if (!p) return NULL;
    if (h < HFILE_BASE || ((h - HFILE_BASE) & 3)) return NULL;
    uint32_t i = (h - HFILE_BASE) / 4;
    if (i >= MAX_HANDLES || p->handles[i].kind == H_NONE) return NULL;
    return &p->handles[i];
}
static HANDLE halloc(int kind) {
    w32_proc_t *p = P;
    for (int i = 1; i < MAX_HANDLES; i++) if (p->handles[i].kind == H_NONE) { memset(&p->handles[i], 0, sizeof(w32_handle_t)); p->handles[i].kind = kind; return HFILE_BASE + i * 4; }
    return INVALID_HANDLE;
}
static const char *fixpath(const char *in, char *out, int cap) {
    w32_proc_t *p = P;
    if (isalpha(in[0]) && in[1] == ':') strlcpy(out, in, cap);
    else if (in[0] == '\\' || in[0] == '/') snprintf(out, cap, "C:%s", in);
    else path_join(out, cap, p ? p->cwd : "C:\\", in);
    path_normalize(out);
    return out;
}

static HANDLE WINAPI GetStdHandle(DWORD n) { return n == (DWORD)-10 ? STD_IN_H : n == (DWORD)-11 ? STD_OUT_H : n == (DWORD)-12 ? STD_ERR_H : INVALID_HANDLE; }
static BOOL WINAPI SetStdHandle(DWORD n, HANDLE h) { return 1; }
#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
static HANDLE WINAPI CreateFileA(const char *name, DWORD access, DWORD share, void *sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    char path[512];
    if (!strcasecmp(name, "CONOUT$")) return STD_OUT_H;
    if (!strcasecmp(name, "CONIN$")) return STD_IN_H;
    fixpath(name, path, sizeof path);
    vnode_t *n = vfs_resolve(path, NULL);
    /* 1 CREATE_NEW 2 CREATE_ALWAYS 3 OPEN_EXISTING 4 OPEN_ALWAYS 5 TRUNCATE_EXISTING */
    if (disp == 1 && n) { set_err(80); return INVALID_HANDLE; }
    if ((disp == 3 || disp == 5) && !n) { set_err(2); return INVALID_HANDLE; }
    if (!n) { n = vfs_create(path, NULL, false); if (!n) { set_err(3); return INVALID_HANDLE; } }
    if (n->dir) { set_err(5); return INVALID_HANDLE; }
    if ((access & GENERIC_WRITE) && n->readonly) { set_err(5); return INVALID_HANDLE; }
    if (disp == 2 || disp == 5) { n->size = 0; vfs_generation++; }
    HANDLE h = halloc(H_FILE);
    if (h == INVALID_HANDLE) { set_err(4); return h; }
    w32_handle_t *e = hget(h); e->node = n; e->pos = 0; e->write = (access & GENERIC_WRITE) != 0;
    set_err(disp == 4 || disp == 2 ? 183 : 0);
    return h;
}
static HANDLE WINAPI CreateFileW(const WCHAR *name, DWORD a, DWORD s, void *sa, DWORD d, DWORD f, HANDLE t) {
    char n[260]; int i = 0; for (; name[i] && i < 259; i++) n[i] = (char)name[i]; n[i] = 0;
    return CreateFileA(n, a, s, sa, d, f, t);
}
static BOOL file_write(w32_handle_t *e, const void *buf, DWORD n) {
    vnode_t *v = e->node;
    if (!e->write || v->readonly || !vfs_unshare(v)) return 0;
    uint32_t end = e->pos + n;
    if (end > v->cap) { v->cap = end * 2 + 64; v->data = krealloc(v->data, v->cap); }
    if (e->pos > v->size) memset(v->data + v->size, 0, e->pos - v->size);
    memcpy(v->data + e->pos, buf, n);
    e->pos = end; if (end > v->size) v->size = end;
    rtc_now(&v->mtime); vfs_generation++;
    return 1;
}
/* OVERLAPPED { ULONG_PTR Internal, InternalHigh; DWORD Offset, OffsetHigh; HANDLE hEvent }: a read or
 * write at that offset (SQLite does all its I/O this way); the result goes back into it */
static void ov_seek(w32_handle_t *e, void *ov) { if (ov) e->pos = *(DWORD *)((uint8_t *)ov + 2 * sizeof(uintptr_t)); }
static void ov_done(void *ov, DWORD n) { if (ov) { ((uintptr_t *)ov)[0] = 0; ((uintptr_t *)ov)[1] = n; } }
static BOOL WINAPI WriteFile(HANDLE h, const void *buf, DWORD n, DWORD *written, void *ov) {
    if (written) *written = n;
    if (h == STD_OUT_H || h == STD_ERR_H) { w32_console_write(P, h == STD_ERR_H ? 2 : 1, buf, n); return 1; }
    w32_handle_t *e = hget(h);
    if (!e || e->kind != H_FILE) { set_err(6); if (written) *written = 0; return 0; }
    ov_seek(e, ov);
    if (!file_write(e, buf, n)) { set_err(5); if (written) *written = 0; return 0; }
    ov_done(ov, n);
    return 1;
}
static BOOL WINAPI ReadFile(HANDLE h, void *buf, DWORD n, DWORD *rd, void *ov) {
    if (h == STD_IN_H) { int k = w32_stdin_read(P, buf, n); if (rd) *rd = k; return 1; }
    w32_handle_t *e = hget(h);
    if (!e || e->kind != H_FILE) { set_err(6); if (rd) *rd = 0; return 0; }
    ov_seek(e, ov);
    uint32_t avail = e->pos < e->node->size ? e->node->size - e->pos : 0;
    uint32_t k = MIN(n, avail);
    memcpy(buf, e->node->data + e->pos, k); e->pos += k;
    if (rd) *rd = k;
    ov_done(ov, k);
    if (ov && !k && n) { set_err(38); return 0; }                 /* ERROR_HANDLE_EOF, as Windows reports it for an offset read */
    return 1;
}
static BOOL WINAPI CloseHandle(HANDLE h) { w32_handle_t *e = hget(h); if (e) e->kind = H_NONE; return 1; }
static DWORD WINAPI GetFileSize(HANDLE h, DWORD *hi) { w32_handle_t *e = hget(h); if (hi) *hi = 0; return e && e->node ? e->node->size : 0xFFFFFFFF; }
static BOOL WINAPI GetFileSizeEx(HANDLE h, int64_t *sz) { w32_handle_t *e = hget(h); if (!e || !e->node) return 0; *sz = e->node->size; return 1; }
static DWORD WINAPI SetFilePointer(HANDLE h, LONG dist, LONG *hi, DWORD method) {
    w32_handle_t *e = hget(h); if (!e || !e->node) return 0xFFFFFFFF;
    int64_t np = method == 0 ? dist : method == 1 ? (int64_t)e->pos + dist : (int64_t)e->node->size + dist;
    if (np < 0) np = 0;
    e->pos = (uint32_t)np; if (hi) *hi = 0;
    return e->pos;
}
static BOOL WINAPI SetFilePointerEx(HANDLE h, int64_t dist, int64_t *np, DWORD method) { DWORD r = SetFilePointer(h, (LONG)dist, NULL, method); if (np) *np = r; return r != 0xFFFFFFFF; }
static BOOL WINAPI SetEndOfFile(HANDLE h) {
    w32_handle_t *e = hget(h); if (!e || !e->node) return 0;
    vnode_t *v = e->node;
    if (!vfs_unshare(v)) return 0;
    if (e->pos > v->size) {                                          /* longer: zeros up to the position */
        if (e->pos > v->cap) { v->cap = e->pos + 64; v->data = krealloc(v->data, v->cap); }
        memset(v->data + v->size, 0, e->pos - v->size);
    }
    v->size = e->pos; vfs_generation++;
    return 1;
}
static BOOL WINAPI FlushFileBuffers(HANDLE h) { return 1; }
static DWORD WINAPI GetFileType(HANDLE h) { return (h == STD_IN_H || h == STD_OUT_H || h == STD_ERR_H) ? 2 : hget(h) ? 1 : 0; }
static BOOL WINAPI DeleteFileA(const char *n) { char p[512]; vnode_t *v = vfs_resolve(fixpath(n, p, sizeof p), NULL); if (!v || v->dir) { set_err(2); return 0; } return vfs_delete(v); }
static BOOL WINAPI CreateDirectoryA(const char *n, void *sa) { char p[512]; fixpath(n, p, sizeof p); if (vfs_resolve(p, NULL)) { set_err(183); return 0; } return vfs_create(p, NULL, true) != NULL; }
static BOOL WINAPI RemoveDirectoryA(const char *n) { char p[512]; vnode_t *v = vfs_resolve(fixpath(n, p, sizeof p), NULL); if (!v || !v->dir || v->child) return 0; return vfs_delete(v); }
static BOOL WINAPI MoveFileA(const char *a, const char *b) {
    char p1[512], p2[512], dir[512]; vnode_t *v = vfs_resolve(fixpath(a, p1, sizeof p1), NULL); fixpath(b, p2, sizeof p2);
    if (!v || vfs_resolve(p2, NULL)) return 0;
    path_dirname(p2, dir, sizeof dir); vnode_t *d = vfs_resolve(dir, NULL);
    if (!d) return 0;
    if (d != v->parent && !vfs_move(v, d)) return 0;
    return vfs_rename(v, path_basename(p2));
}
static BOOL WINAPI CopyFileA(const char *a, const char *b, BOOL fail) {
    char p1[512], p2[512]; vnode_t *v = vfs_resolve(fixpath(a, p1, sizeof p1), NULL); fixpath(b, p2, sizeof p2);
    if (!v || v->dir) return 0;
    if (fail && vfs_resolve(p2, NULL)) return 0;
    return vfs_write_file(p2, v->data, v->size) != NULL;
}
#define FILE_ATTRIBUTE_DIRECTORY 0x10
#define FILE_ATTRIBUTE_NORMAL 0x80
#define FILE_ATTRIBUTE_READONLY 0x01
static DWORD WINAPI GetFileAttributesA(const char *n) { char p[512]; vnode_t *v = vfs_resolve(fixpath(n, p, sizeof p), NULL); if (!v) { set_err(2); return 0xFFFFFFFF; } return (v->dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL) | (v->readonly ? FILE_ATTRIBUTE_READONLY : 0); }
static DWORD WINAPI GetCurrentDirectoryA(DWORD n, char *buf) { w32_proc_t *p = P; DWORD l = strlen(p->cwd); if (buf && n > l) strcpy(buf, p->cwd); return n > l ? l : l + 1; }
static BOOL WINAPI SetCurrentDirectoryA(const char *d) { char p[512]; vnode_t *v = vfs_resolve(fixpath(d, p, sizeof p), NULL); if (!v || !v->dir) { set_err(3); return 0; } vfs_path(v, P->cwd, sizeof P->cwd); return 1; }
static const char *module_path(HMODULE h) {
    w32_proc_t *p = P;
    if (!p) return NULL;
    if (!h || h == p->base) return p->path;
    w32_mod_t *m = w32_mod_by_base(p, h);
    if (m) return m->path;
    static char sys[160];
    const char *k = NULL; extern const char *k32_kmod_name(HMODULE); k = k32_kmod_name(h);
    if (k) { snprintf(sys, sizeof sys, "C:\\WRLD\\System32\\%s", k); return sys; }
    return NULL;
}
static DWORD WINAPI GetModuleFileNameA(HMODULE m, char *buf, DWORD n) {
    if (!n) { set_err(122); return 0; }
    if (!buf) { set_err(87); return 0; }
    const char *s = module_path(m);
    if (!s) { set_err(6); buf[0] = 0; return 0; }
    size_t l = strlen(s);
    if (l >= n) { memcpy(buf, s, n - 1); buf[n - 1] = 0; set_err(122); return n; }
    memcpy(buf, s, l + 1);
    return (DWORD)l;
}
static DWORD WINAPI GetModuleFileNameW(HMODULE m, WCHAR *buf, DWORD n) {
    if (!n) { set_err(122); return 0; }
    if (!buf) { set_err(87); return 0; }
    const char *s = module_path(m);
    if (!s) { set_err(6); buf[0] = 0; return 0; }
    size_t l = strlen(s);
    if (l >= n) { for (DWORD i = 0; i + 1 < n; i++) buf[i] = (uint8_t)s[i]; buf[n - 1] = 0; set_err(122); return n; }
    for (size_t i = 0; i <= l; i++) buf[i] = (uint8_t)s[i];
    return (DWORD)l;
}
static DWORD WINAPI GetFullPathNameA(const char *n, DWORD cap, char *buf, char **fp) {
    char p[512]; fixpath(n, p, sizeof p); strlcpy(buf, p, cap);
    if (fp) {
        char *b = strrchr(buf, '\\'); char *part = b ? b + 1 : buf;
        if (P && P->wow) { uint32_t q = (uint32_t)(uintptr_t)part; memcpy(fp, &q, 4); }
        else memcpy(fp, &part, sizeof part);
    }
    return strlen(p);
}
static DWORD WINAPI GetTempPathA(DWORD n, char *buf) { strlcpy(buf, "C:\\tmp\\", n); return 7; }

typedef struct PACKED { DWORD attr; uint64_t ctime, atime, mtime; DWORD size_hi, size_lo, r0, r1; char name[260]; char alt[14]; } WIN32_FIND_DATAA;
static void fill_find(WIN32_FIND_DATAA *f, vnode_t *n) {
    memset(f, 0, sizeof *f);
    f->attr = n->dir ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL; f->size_lo = n->size;
    strlcpy(f->name, n->name, 260);
}
static bool glob_ci(const char *p, const char *s) {
    if (!*p) return !*s;
    if (*p == '*') { for (;;) { if (glob_ci(p + 1, s)) return true; if (!*s) return false; s++; } }
    if (!*s) return false;
    if (*p == '?' || tolower(*p) == tolower(*s)) return glob_ci(p + 1, s + 1);
    return false;
}
static BOOL WINAPI FindNextFileA(HANDLE h, WIN32_FIND_DATAA *f) {
    w32_handle_t *e = hget(h); if (!e || e->kind != H_FIND) return 0;
    while (e->find_cur) {
        vnode_t *c = e->find_cur; e->find_cur = c->next;
        if (glob_ci(e->find_pat, c->name) || !strcmp(e->find_pat, "*.*")) { fill_find(f, c); return 1; }
    }
    set_err(18); return 0;
}
static HANDLE WINAPI FindFirstFileA(const char *pat, WIN32_FIND_DATAA *f) {
    char p[512], dir[512]; fixpath(pat, p, sizeof p); path_dirname(p, dir, sizeof dir);
    vnode_t *d = vfs_resolve(dir, NULL);
    if (!d || !d->dir) { set_err(3); return INVALID_HANDLE; }
    HANDLE h = halloc(H_FIND); w32_handle_t *e = hget(h);
    e->find_dir = d; e->find_cur = d->child; strlcpy(e->find_pat, path_basename(p), sizeof e->find_pat);
    if (!FindNextFileA(h, f)) { e->kind = H_NONE; set_err(2); return INVALID_HANDLE; }
    return h;
}
static BOOL WINAPI FindClose(HANDLE h) { return CloseHandle(h); }

static BOOL WINAPI WriteConsoleA(HANDLE h, const char *buf, DWORD n, DWORD *w, void *r) { w32_console_write(P, 1, buf, n); if (w) *w = n; return 1; }
/* a character for the console's one-byte cells: box drawing (SQLite's tables, progress bars)
 * becomes - | + =, anything else outside ASCII a '?' */
static char con_char(WCHAR c) {
    if (c < 128) return (char)c;
    if (c >= 0x2500 && c <= 0x257F) {
        if (c <= 0x2501 || c == 0x2504 || c == 0x2505 || c == 0x2508 || c == 0x2509 || c == 0x254C || c == 0x254D || c == 0x2574 || c == 0x2576) return '-';
        if (c <= 0x2503 || c == 0x2506 || c == 0x2507 || c == 0x250A || c == 0x250B || c == 0x254E || c == 0x254F || c == 0x2575 || c == 0x2577) return '|';
        if (c == 0x2550) return '=';
        if (c == 0x2551) return '|';
        return '+';
    }
    if (c == 0x2588 || c == 0x2593 || c == 0x2592 || c == 0x2591) return '#';
    if (c == 0x2026) return '.';
    if (c == 0x2018 || c == 0x2019) return '\'';
    if (c == 0x201C || c == 0x201D) return '"';
    if (c == 0x2013 || c == 0x2014) return '-';
    return '?';
}
static BOOL WINAPI WriteConsoleW(HANDLE h, const WCHAR *buf, DWORD n, DWORD *w, void *r) { char tmp[512]; DWORD k = 0; for (DWORD i = 0; i < n; i++) { tmp[k++] = con_char(buf[i]); if (k == sizeof tmp) { w32_console_write(P, 1, tmp, k); k = 0; } } if (k) w32_console_write(P, 1, tmp, k); if (w) *w = n; return 1; }
static BOOL WINAPI ReadConsoleA(HANDLE h, char *buf, DWORD n, DWORD *rd, void *c) { int k = w32_stdin_read(P, buf, n); if (rd) *rd = k; return 1; }
static BOOL WINAPI SetConsoleTitleA(const char *t) { w32_proc_t *p = P; if (p->con) p->con->set_title(p->con, t); return 1; }
static DWORD WINAPI GetConsoleTitleA(char *b, DWORD n) { strlcpy(b, path_basename(P->path), n); return strlen(b); }
static BOOL WINAPI SetConsoleTextAttribute(HANDLE h, WORD a) { w32_proc_t *p = P; if (p->con) p->con->set_color(p->con, a & 15, (a >> 4) & 15); return 1; }
static BOOL WINAPI GetConsoleMode(HANDLE h, DWORD *m) { if (h != STD_IN_H && h != STD_OUT_H && h != STD_ERR_H) { set_err(6); return 0; } if (m) *m = h == STD_IN_H ? 0x1F7 : 3; return 1; }   /* consoles only: files and pipes fail */
static BOOL WINAPI SetConsoleMode(HANDLE h, DWORD m) { return 1; }
static UINT WINAPI GetConsoleCP(void) { return 437; }
static UINT WINAPI GetConsoleOutputCP(void) { return 437; }
static BOOL WINAPI SetConsoleCP(UINT c) { return 1; }
static BOOL WINAPI SetConsoleOutputCP(UINT c) { return 1; }
static BOOL WINAPI AllocConsole(void) { w32_console_write(P, 1, "", 0); return 1; }
static BOOL WINAPI FreeConsole(void) { return 1; }
static BOOL WINAPI SetConsoleCtrlHandler(void *h, BOOL add) { return 1; }
typedef struct { int16_t X, Y; } COORD;
typedef struct { COORD size, cursor; WORD attr; int16_t l, t, r, b; COORD max; } CSBI;
static BOOL WINAPI GetConsoleScreenBufferInfo(HANDLE h, CSBI *i) { memset(i, 0, sizeof *i); i->size.X = 80; i->size.Y = 25; i->attr = 7; i->r = 79; i->b = 24; i->max = i->size; return 1; }
static BOOL WINAPI SetConsoleCursorPosition(HANDLE h, COORD c) { return 1; }
static BOOL WINAPI FillConsoleOutputCharacterA(HANDLE h, char c, DWORD n, COORD xy, DWORD *w) { w32_proc_t *p = P; if (c == ' ' && n >= 80 * 24 && p->con) p->con->clear(p->con); if (w) *w = n; return 1; }
static BOOL WINAPI FillConsoleOutputAttribute(HANDLE h, WORD a, DWORD n, COORD xy, DWORD *w) { if (w) *w = n; return 1; }

/* ---------------- process / thread ---------------- */
static void WINAPI ExitProcess(UINT code) { w32_exit_process(code); }
static BOOL WINAPI TerminateProcess(HANDLE h, UINT code) { if ((uint32_t)h == 0xFFFFFFFF || h == 0) w32_exit_process(code); return 0; }
static HANDLE WINAPI GetCurrentProcess(void) { return (HANDLE)(intptr_t)-1; }
static HANDLE WINAPI GetCurrentThread(void) { return (HANDLE)(intptr_t)-2; }
static DWORD WINAPI GetCurrentProcessId(void) { return P->pid; }
static DWORD WINAPI GetCurrentThreadId(void) { return task_current()->pid; }
static char *WINAPI GetCommandLineA(void) { return P->cmdline; }
static WCHAR cmdw[512];
static WCHAR *WINAPI GetCommandLineW(void) { const char *s = P->cmdline; int i = 0; for (; s[i] && i < 511; i++) cmdw[i] = s[i]; cmdw[i] = 0; return cmdw; }
typedef struct { DWORD cb; char *res, *desk, *title; DWORD x, y, xs, ys, xc, yc, fill, flags; WORD show, r2; void *r3; HANDLE in, out, err; } STARTUPINFOA;
static void WINAPI GetStartupInfoA(STARTUPINFOA *s) { memset(s, 0, sizeof *s); s->cb = sizeof *s; s->show = 1; }
static void WINAPI GetStartupInfoW(STARTUPINFOA *s) { GetStartupInfoA(s); }
static void WINAPI Sleep(DWORD ms) { if (ms == 0) task_yield(); else task_sleep(ms); }
static DWORD WINAPI SleepEx(DWORD ms, BOOL a) { Sleep(ms); return 0; }
static BOOL WINAPI SwitchToThread(void) { task_yield(); return 1; }
typedef struct { void *fn; void *arg; w32_proc_t *p; } thr_start_t;
static void thread_main(void *a) {
    thr_start_t *s = a; void *fn = s->fn; void *arg = s->arg; kfree(s);
    uint32_t r = call_thread_proc(fn, arg);
    task_exit(r);
}
static HANDLE WINAPI CreateThread(void *sa, DWORD stack, void *fn, void *arg, DWORD flags, DWORD *tid) {
    w32_proc_t *p = P;
    thr_start_t *s = kmalloc(sizeof *s);
    if (!s) { set_err(8); return 0; }                         /* ERROR_NOT_ENOUGH_MEMORY */
    s->fn = fn; s->arg = arg; s->p = p;
    task_t *t = p->wow ? task_create_low("thread", thread_main, s, MAX(stack, 128 * 1024u)) : task_create("thread", thread_main, s, MAX(stack, 128 * 1024u));
    if (!t) { kfree(s); set_err(8); return 0; }
    snprintf(t->name, sizeof t->name, "%s:thread", path_basename(p->path));
    t->kind = 2; t->proc = p; t->cr3 = p->space; t->console = p->con;
    t->teb = (uintptr_t)w32_new_teb(p, t);
    p->threads++;
    if (tid) *tid = t->pid;
    HANDLE h = halloc(H_THREAD); hget(h)->tid = t->pid;
    return h;
}
/* the object behind a handle of process p, or NULL (callable from any task) */
static w32_handle_t *hget_p(w32_proc_t *p, uint32_t h) {
    if (!p || h < HFILE_BASE || ((h - HFILE_BASE) & 3)) return NULL;
    uint32_t i = (h - HFILE_BASE) / 4;
    return i < MAX_HANDLES && p->handles[i].kind != H_NONE ? &p->handles[i] : NULL;
}
bool w32_handle_signaled(w32_proc_t *p, uintptr_t h, bool consume) {
    if ((uint32_t)h == 0xFFFFFFFFu || (uint32_t)h == 0xFFFFFFFEu) return false;   /* this process / thread: never, while running */
    w32_handle_t *e = hget_p(p, (uint32_t)h);
    if (!e) return true;                                            /* not a waitable object: nothing to wait for */
    if (e->kind == H_THREAD) return !task_find(e->tid);
    bool ok = true;
    uintptr_t f = irq_save();                                       /* test and take as one step: threads of the program, audio callbacks */
    if (e->kind == H_EVENT) { ok = e->signaled; if (ok && consume && !e->manual) e->signaled = 0; }
    else if (e->kind == H_SEM) { ok = e->count > 0; if (ok && consume) e->count--; }
    else if (e->kind == H_MUTEX) {                                  /* free, ours (recursive), or abandoned by a thread that ended */
        int me = task_current()->pid;
        ok = !e->owner || e->owner == me || !task_find(e->owner);
        if (ok && consume) { if (e->owner != me) { e->owner = me; e->recursion = 0; } e->recursion++; }
    }
    irq_restore(f);
    return ok;
}
void w32_event_signal(w32_proc_t *p, uintptr_t h) {
    w32_handle_t *e = hget_p(p, (uint32_t)h);
    if (e && e->kind == H_EVENT) e->signaled = 1;
    else if (e && e->kind == H_SEM) { uintptr_t f = irq_save(); if (e->count < e->max) e->count++; irq_restore(f); }
}
/* WAIT_OBJECT_0 + i, or WAIT_TIMEOUT (0x102); "all" waits until every object is signalled at once */
static DWORD WINAPI WaitForMultipleObjects(DWORD n, HANDLE *hs, BOOL all, DWORD ms) {
    w32_proc_t *p = P;
    uint32_t end = timer_ticks() + ms;
    int spins = 0;
    for (;;) {
        if (all) {
            DWORD k = 0; for (; k < n; k++) if (!w32_handle_signaled(p, hs[k], false)) break;
            if (k == n) { for (k = 0; k < n; k++) w32_handle_signaled(p, hs[k], true); return 0; }
        } else for (DWORD i = 0; i < n; i++) if (w32_handle_signaled(p, hs[i], true)) return i;
        if (ms == 0 || (ms != 0xFFFFFFFF && (int32_t)(timer_ticks() - end) >= 0)) return 0x102;
        if (spins++ < 4) task_yield(); else task_sleep(1);         /* let the thread that will signal run, then poll each millisecond */
    }
}
static DWORD WINAPI WaitForSingleObject(HANDLE h, DWORD ms) { return WaitForMultipleObjects(1, &h, 0, ms); }
static BOOL WINAPI GetExitCodeThread(HANDLE h, DWORD *c) { w32_handle_t *e = hget(h); if (!e) return 0; *c = task_find(e->tid) ? 259 : (DWORD)task_exit_code(e->tid); return 1; }
static HANDLE WINAPI CreateEventA(void *sa, BOOL manual, BOOL init, const char *n) { HANDLE h = halloc(H_EVENT); if (h == INVALID_HANDLE) return 0; hget(h)->signaled = init; hget(h)->manual = manual; return h; }
static BOOL WINAPI SetEvent(HANDLE h) { w32_handle_t *e = hget(h); if (e) e->signaled = 1; return 1; }
static BOOL WINAPI ResetEvent(HANDLE h) { w32_handle_t *e = hget(h); if (e) e->signaled = 0; return 1; }
/* mutexes: owned by a thread, recursive; semaphores: counted */
static HANDLE WINAPI CreateMutexA(void *sa, BOOL own, const char *n) {
    HANDLE h = halloc(H_MUTEX); if (h == INVALID_HANDLE) return 0;
    if (own) { hget(h)->owner = task_current()->pid; hget(h)->recursion = 1; }
    return h;
}
static BOOL WINAPI ReleaseMutex(HANDLE h) {
    w32_handle_t *e = hget(h);
    if (!e || e->kind != H_MUTEX) { set_err(6); return 0; }
    if (e->owner != task_current()->pid) { set_err(288); return 0; }  /* ERROR_NOT_OWNER */
    if (--e->recursion <= 0) { e->owner = 0; e->recursion = 0; }
    return 1;
}
static HANDLE WINAPI CreateSemaphoreA(void *sa, LONG i, LONG m, const char *n) {
    if (m <= 0 || i < 0 || i > m) { set_err(87); return 0; }
    HANDLE h = halloc(H_SEM); if (h == INVALID_HANDLE) return 0;
    hget(h)->count = i; hget(h)->max = m;
    return h;
}
static BOOL WINAPI ReleaseSemaphore(HANDLE h, LONG c, LONG *prev) {
    w32_handle_t *e = hget(h);
    if (!e || e->kind != H_SEM) { set_err(6); return 0; }
    uintptr_t f = irq_save();
    LONG old = e->count; bool ok = c > 0 && (int64_t)old + c <= e->max;
    if (ok) e->count += c;
    irq_restore(f);
    if (prev) *prev = old;
    if (!ok) { set_err(298); return 0; }                            /* ERROR_TOO_MANY_POSTS */
    return 1;
}
static BOOL WINAPI DuplicateHandle(HANDLE a, HANDLE b, HANDLE c, HANDLE *d, DWORD e, BOOL f, DWORD g) { if (d) *d = b; return 1; }
static BOOL WINAPI GetExitCodeProcess(HANDLE h, DWORD *c) {
    if ((uint32_t)h == 0xFFFFFFFFu) { *c = 259; return 1; }
    w32_handle_t *e = hget(h); if (!e) { set_err(6); return 0; }
    *c = task_find(e->tid) ? 259 : (DWORD)task_exit_code(e->tid); return 1;
}
static BOOL WINAPI TerminateThread(HANDLE h, DWORD code) {
    w32_handle_t *e = hget(h);
    if ((uint32_t)h == 0xFFFFFFFEu) w32_exit_process(code);   /* the current thread */
    if (!e || e->kind != H_THREAD) { set_err(6); return 0; }
    task_t *t = task_find(e->tid);
    if (t && t != task_current()) task_kill(e->tid);
    return 1;
}
/* the file behind a kernel32 handle (for the C runtime's fstat) */
vnode_t *w32_handle_node(w32_proc_t *p, uintptr_t h) { w32_handle_t *e = hget_p(p, (uint32_t)h); return e && e->kind == H_FILE ? e->node : NULL; }
uint32_t w32_handle_pos(w32_proc_t *p, uintptr_t h) { w32_handle_t *e = hget_p(p, (uint32_t)h); return e ? e->pos : 0; }
typedef struct { HANDLE proc, thread; DWORD pid, tid; } PROCESS_INFORMATION;
static BOOL WINAPI CreateProcessA(const char *app, char *cmd, void *a, void *b, BOOL inh, DWORD fl, void *env, const char *cwd, STARTUPINFOA *si, PROCESS_INFORMATION *pi) {
    char path[512], args[512] = "";
    const char *src = app ? app : cmd;
    if (!src) return 0;
    const char *s = src; int n = 0;
    if (*s == '"') { s++; while (*s && *s != '"' && n < 511) path[n++] = *s++; if (*s) s++; }
    else while (*s && *s != ' ' && n < 511) path[n++] = *s++;
    path[n] = 0;
    if (cmd && !app) { while (*s == ' ') s++; strlcpy(args, s, sizeof args); }
    else if (cmd && app) {                               /* the command line repeats the program name first */
        const char *c = cmd; while (*c == ' ') c++;
        if (*c == '"') { c++; while (*c && *c != '"') c++; if (*c) c++; } else while (*c && *c != ' ') c++;
        while (*c == ' ') c++; strlcpy(args, c, sizeof args);
    }
    char full[512]; fixpath(path, full, sizeof full);
    if (!vfs_resolve(full, NULL)) { strlcat(full, ".exe", sizeof full); }
    char err[200];
    char cwdbuf[256]; if (cwd) fixpath(cwd, cwdbuf, sizeof cwdbuf);
    int pid = pe_spawn(full, args, P->con, err, sizeof err);
    if (pid >= 0 && cwd) { w32_proc_t *np = pe_find(pid); if (np) strlcpy(np->cwd, cwdbuf, sizeof np->cwd); }
    if (pid < 0) { set_err(2); return 0; }
    if (pi) { pi->pid = pi->tid = pid; HANDLE h = halloc(H_THREAD); hget(h)->tid = pid; pi->proc = h; pi->thread = h; }
    return 1;
}

/* ---------------- memory ---------------- */
#define HEAP_H 0x00ABC000u
static HANDLE WINAPI GetProcessHeap(void) { return HEAP_H; }
static HANDLE WINAPI HeapCreate(DWORD o, DWORD i, DWORD m) { return HEAP_H; }
static BOOL WINAPI HeapDestroy(HANDLE h) { return 1; }
static void *WINAPI HeapAlloc(HANDLE h, DWORD flags, SIZE_T n) { void *p = w32_alloc(P, n); if (p && (flags & 8)) memset(p, 0, n); return p; }
static void *WINAPI HeapReAlloc(HANDLE h, DWORD flags, void *ptr, DWORD n) { uint32_t old = w32_msize(ptr); void *p = w32_realloc(P, ptr, n); if (p && (flags & 8) && n > old) memset((uint8_t *)p + old, 0, n - old); return p; }
static BOOL WINAPI HeapFree(HANDLE h, DWORD f, void *p) { w32_free(P, p); return 1; }
static SIZE_T WINAPI HeapSize(HANDLE h, DWORD f, void *p) { return w32_msize(p); }
static BOOL WINAPI HeapValidate(HANDLE h, DWORD f, void *p) { return 1; }
static void *WINAPI GlobalAlloc(UINT f, DWORD n) { void *p = w32_alloc(P, n); if (p && (f & 0x40)) memset(p, 0, n); return p; }
static void *WINAPI GlobalFree(void *p) { w32_free(P, p); return NULL; }
static void *WINAPI GlobalLock(void *p) { return p; }
static BOOL WINAPI GlobalUnlock(void *p) { return 1; }
static void *WINAPI LocalAlloc(UINT f, DWORD n) { return GlobalAlloc(f, n); }
static void *WINAPI LocalFree(void *p) { w32_free(P, p); return NULL; }
static void *WINAPI VirtualAlloc(void *addr, SIZE_T n, DWORD type, DWORD prot) {
    if (addr && !(type & 0x2000) && (type & 0x1000)) return addr;   /* commit of reserved region */
    if (n > 0x7FF00000u) return NULL;
    void *p = w32_alloc(P, n + 4096);
    if (!p) return NULL;
    uint8_t *a = (uint8_t *)(((uintptr_t)p + 4095) & ~(uintptr_t)4095);
    memset(a, 0, n);
    return a;
}
static BOOL WINAPI VirtualFree(void *a, DWORD n, DWORD t) { return 1; }
typedef struct { void *base, *alloc_base; DWORD alloc_prot; SIZE_T size; DWORD state, prot, type; } MBI;   /* same layout as Windows on x86 and x64 */
static SIZE_T WINAPI VirtualQuery(const void *addr, MBI *m, SIZE_T len) {
    if (!m || len < sizeof *m) { set_err(87); return 0; }
    w32_mbi_t q;
    w32_query_memory(P, (uintptr_t)addr, &q);
    memset(m, 0, sizeof *m);
    m->base = (void *)q.base; m->alloc_base = (void *)q.alloc_base; m->alloc_prot = q.alloc_prot;
    m->size = q.size; m->state = q.state; m->prot = q.prot; m->type = q.type;
    return sizeof *m;
}
static BOOL WINAPI VirtualProtect(void *a, DWORD n, DWORD np, DWORD *op) { if (op) *op = 0x40; return 1; }
static BOOL WINAPI FlushInstructionCache(HANDLE h, const void *a, DWORD n) { return 1; }
typedef struct { DWORD len, load; SIZE_T total_phys, avail_phys, total_page, avail_page, total_virt, avail_virt; } MEMORYSTATUS;
static void WINAPI GlobalMemoryStatus(MEMORYSTATUS *m) { uint64_t av = mm_total() > mm_used() ? mm_total() - mm_used() : 0; uint64_t ph = mm_phys_total(); m->len = sizeof *m; m->total_phys = ph > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)ph; m->avail_phys = av > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)av; m->load = mm_total() ? (uint32_t)(mm_used() * 100 / mm_total()) : 0; m->total_page = m->total_phys; m->avail_page = m->avail_phys; m->total_virt = 0x7FFE0000; m->avail_virt = m->avail_phys; }
typedef struct { DWORD len, load; uint64_t total_phys, avail_phys, total_page, avail_page, total_virt, avail_virt, ext; } MEMORYSTATUSEX;
static BOOL WINAPI GlobalMemoryStatusEx(MEMORYSTATUSEX *m) { m->load = mm_total() ? (uint32_t)(mm_used() * 100 / mm_total()) : 0; m->total_phys = mm_phys_total(); m->avail_phys = mm_total() - mm_used(); m->total_page = m->total_phys; m->avail_page = m->avail_phys; m->total_virt = 0x7FFE0000; m->avail_virt = m->avail_phys; m->ext = 0; return 1; }

/* ---------------- time ---------------- */
typedef struct { WORD y, mo, dow, d, h, mi, s, ms; } SYSTEMTIME;
static void fill_st(SYSTEMTIME *st, bool local) { rtc_time_t t; if (local) rtc_now(&t); else rtc_read(&t); st->y = t.year; st->mo = t.month; st->dow = t.weekday; st->d = t.day; st->h = t.hour; st->mi = t.minute; st->s = t.second; st->ms = timer_ticks() % 1000; }
static void WINAPI GetLocalTime(SYSTEMTIME *st) { fill_st(st, true); }
static void WINAPI GetSystemTime(SYSTEMTIME *st) { fill_st(st, false); }
static uint64_t filetime_now(void) {
    rtc_time_t t; rtc_read(&t);
    /* days since 1601-01-01 */
    int y = t.year, m = t.month;
    if (m <= 2) { y--; m += 12; }
    int64_t days = 365LL * y + y / 4 - y / 100 + y / 400 + (153 * (m - 3) + 2) / 5 + t.day - 1 - 584694;
    days += 0;  /* calibrated so 1601-01-01 = 0 */
    uint64_t secs = (uint64_t)days * 86400 + t.hour * 3600 + t.minute * 60 + t.second;
    return secs * 10000000ULL + (timer_ticks() % 1000) * 10000ULL;
}
static void WINAPI GetSystemTimeAsFileTime(uint64_t *ft) { *ft = filetime_now(); }
static BOOL WINAPI SystemTimeToFileTime(const SYSTEMTIME *st, uint64_t *ft) { *ft = filetime_now(); return 1; }
static BOOL WINAPI FileTimeToSystemTime(const uint64_t *ft, SYSTEMTIME *st) { fill_st(st, false); return 1; }
static BOOL WINAPI FileTimeToLocalFileTime(const uint64_t *a, uint64_t *b) { *b = *a + (int64_t)tz_offset_minutes * 600000000LL; return 1; }
static DWORD WINAPI GetTickCount(void) { return timer_ticks(); }
static uint64_t WINAPI GetTickCount64(void) { return timer_ticks(); }
static BOOL WINAPI QueryPerformanceCounter(int64_t *c) { uint32_t lo, hi; __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); (void)lo; (void)hi; *c = (int64_t)timer_ticks() * 1000; return 1; }
static BOOL WINAPI QueryPerformanceFrequency(int64_t *f) { *f = 1000000; return 1; }
typedef struct { LONG bias; WCHAR sname[32]; SYSTEMTIME sdate; LONG sbias; WCHAR dname[32]; SYSTEMTIME ddate; LONG dbias; } TZI;
static DWORD WINAPI GetTimeZoneInformation(TZI *t) { memset(t, 0, sizeof *t); t->bias = -tz_offset_minutes; return 0; }

/* ---------------- sync primitives (single CPU cooperative) ---------------- */
#define CS_SIZE (sizeof(void *) == 8 ? 40 : 24)       /* sizeof(CRITICAL_SECTION) */
static void WINAPI InitializeCriticalSection(void *cs) { memset(cs, 0, CS_SIZE); }
static BOOL WINAPI InitializeCriticalSectionAndSpinCount(void *cs, DWORD n) { memset(cs, 0, CS_SIZE); return 1; }
/* CRITICAL_SECTION: { DebugInfo, LockCount, RecursionCount, OwningThread, LockSemaphore, SpinCount };
 * the owner is the thread id. Threads switch only when they block, so taking a free lock is
 * one test; a held one is waited for by yielding. A lock whose owner ended is taken over. */
typedef struct { void *debug; LONG lock_count, recursion; uintptr_t owner, sem, spin; } cs_t;
static void WINAPI DeleteCriticalSection(void *cs) { (void)cs; }
static void WINAPI EnterCriticalSection(void *cs_) {
    cs_t *cs = cs_; uintptr_t me = (uintptr_t)task_current()->pid;
    for (int spins = 0;; spins++) {
        uintptr_t f = irq_save();
        if (!cs->owner || cs->owner == me || !task_find((int)cs->owner)) {
            if (cs->owner != me) { cs->owner = me; cs->recursion = 0; }
            cs->recursion++; cs->lock_count++;
            irq_restore(f); return;
        }
        irq_restore(f);
        if (spins < 4) task_yield(); else task_sleep(1);
    }
}
static void WINAPI LeaveCriticalSection(void *cs_) {
    cs_t *cs = cs_;
    if (cs->owner != (uintptr_t)task_current()->pid) return;
    cs->lock_count--;
    if (--cs->recursion <= 0) { cs->recursion = 0; cs->owner = 0; }
}
static BOOL WINAPI TryEnterCriticalSection(void *cs_) {
    cs_t *cs = cs_; uintptr_t me = (uintptr_t)task_current()->pid;
    uintptr_t f = irq_save();
    bool ok = !cs->owner || cs->owner == me || !task_find((int)cs->owner);
    if (ok) { if (cs->owner != me) { cs->owner = me; cs->recursion = 0; } cs->recursion++; cs->lock_count++; }
    irq_restore(f);
    return ok;
}
static LONG WINAPI InterlockedIncrement(volatile LONG *v) { return ++*v; }
static LONG WINAPI InterlockedDecrement(volatile LONG *v) { return --*v; }
static LONG WINAPI InterlockedExchange(volatile LONG *v, LONG n) { LONG o = *v; *v = n; return o; }
static LONG WINAPI InterlockedExchangeAdd(volatile LONG *v, LONG n) { LONG o = *v; *v += n; return o; }
static LONG WINAPI InterlockedCompareExchange(volatile LONG *v, LONG n, LONG cmp) { LONG o = *v; if (o == cmp) *v = n; return o; }
static void WINAPI InitializeSListHead(void *h) { memset(h, 0, 8); }
static void WINAPI InitOnceInitialize(void *p) { *(uint32_t *)p = 0; }
/* SRW locks: the word is 1 while held exclusively, else twice the number of shared holders */
void WINAPI w32_srw_acquire(volatile uintptr_t *l, bool excl) {
    for (int spins = 0;; spins++) {
        uintptr_t f = irq_save();
        uintptr_t v = *l;
        if (excl ? v == 0 : !(v & 1)) { *l = excl ? 1 : v + 2; irq_restore(f); return; }
        irq_restore(f);
        if (spins < 4) task_yield(); else task_sleep(1);
    }
}
BOOL WINAPI w32_srw_try(volatile uintptr_t *l, bool excl) {
    uintptr_t f = irq_save(), v = *l;
    bool ok = excl ? v == 0 : !(v & 1);
    if (ok) *l = excl ? 1 : v + 2;
    irq_restore(f);
    return ok;
}
void WINAPI w32_srw_release(volatile uintptr_t *l, bool excl) {
    uintptr_t f = irq_save();
    if (excl) *l = 0; else if (*l >= 2) *l -= 2;
    irq_restore(f);
}
static void WINAPI AcquireSRWLockExclusive(void *l) { w32_srw_acquire(l, true); }
static void WINAPI ReleaseSRWLockExclusive(void *l) { w32_srw_release(l, true); }
static void WINAPI InitializeSRWLock(void *l) { *(uint32_t *)l = 0; }

/* ---------------- TLS ---------------- */
static DWORD WINAPI TlsAlloc(void) { w32_proc_t *p = P; for (int i = 0; i < 64; i++) if (!(p->tls_used & (1ULL << i))) { p->tls_used |= 1ULL << i; p->tls_slots[i] = 0; return i; } return 0xFFFFFFFF; }
static BOOL WINAPI TlsFree(DWORD i) { if (i < 64) P->tls_used &= ~(1ULL << i); return 1; }
static void *WINAPI TlsGetValue(DWORD i) { set_err(0); return i < 64 ? (void *)P->tls_slots[i] : NULL; }
static BOOL WINAPI TlsSetValue(DWORD i, void *v) { if (i >= 64) return 0; P->tls_slots[i] = (uintptr_t)v; return 1; }
static DWORD WINAPI FlsAlloc(void *cb) { return TlsAlloc(); }
static void *WINAPI FlsGetValue(DWORD i) { return TlsGetValue(i); }
static BOOL WINAPI FlsSetValue(DWORD i, void *v) { return TlsSetValue(i, v); }
static BOOL WINAPI FlsFree(DWORD i) { return TlsFree(i); }

/* ---------------- errors / misc ---------------- */
static DWORD WINAPI GetLastError(void) { return P->last_error; }
static void WINAPI SetLastError(DWORD e) { P->last_error = e; }
static UINT WINAPI SetErrorMode(UINT m) { return 0; }
static void *WINAPI SetUnhandledExceptionFilter(void *f) { return NULL; }
static LONG WINAPI UnhandledExceptionFilter(void *e) { return 0; }
/* IA-32 structured exception handling for 32-bit (WoW64) programs. Delphi/VCL
 * and other Windows software raise catchable exceptions through RaiseException
 * and unwind through frames registered at fs:[0]. The 32-bit handler runs in
 * its own mode through wow_call; if it catches the exception it transfers
 * control into its except/finally code and abandons this kernel call frame,
 * just as the Windows dispatcher does. */
typedef struct __attribute__((packed)) {
    uint32_t code, flags, record, address, nparams, info[15];
} x86_exrec_t;
typedef struct {
    uint32_t context_flags, dr[6];
    uint8_t float_save[112];
    uint32_t seg_gs, seg_fs, seg_es, seg_ds;
    uint32_t edi, esi, ebx, edx, ecx, eax, ebp, eip, seg_cs, eflags, esp, seg_ss;
    uint8_t ext[512];
} x86_context_t;
static int seh_call32(w32_proc_t *p, uint32_t handler, x86_exrec_t *er, uint32_t frame, x86_context_t *ctx, uint32_t *disp) {
    uintptr_t a[4] = { (uintptr_t)er, (uintptr_t)frame, (uintptr_t)ctx, (uintptr_t)disp };
    (void)p;
    return (int)(uint32_t)wow_call((const void *)(uintptr_t)handler, 4, a);
}
static bool seh_dispatch32(w32_proc_t *p, x86_exrec_t *er, x86_context_t *ctx) {
    if (!p || !p->teb) return false;
    uint32_t frame = *(uint32_t *)(uintptr_t)p->teb;
    for (int depth = 0; depth < 512 && frame != 0xFFFFFFFFu && frame != 0; depth++) {
        if (frame & 3) return false;
        uint32_t next = *(uint32_t *)(uintptr_t)frame;
        uint32_t handler = *(uint32_t *)(uintptr_t)(frame + 4);
        if (!handler) return false;
        uint32_t disp[4] = { 0, 0, 0, 0 };
        int d = seh_call32(p, handler, er, frame, ctx, disp);
        if (d == 0) return true;                     /* ExceptionContinueExecution */
        if (d == 3) { frame = disp[0]; continue; }   /* ExceptionCollidedUnwind */
        frame = next;
    }
    return false;
}
static void seh_unwind32(w32_proc_t *p, uint32_t target_frame, x86_exrec_t *er) {
    if (!p || !p->teb) return;
    if (!er) return;
    er->flags |= 2;                                  /* EXCEPTION_UNWINDING */
    x86_context_t ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.context_flags = 0x10007;
    uint32_t frame = *(uint32_t *)(uintptr_t)p->teb;
    for (int depth = 0; depth < 512 && frame != 0xFFFFFFFFu && frame != 0; depth++) {
        if (frame == target_frame) break;
        if (frame & 3) break;
        uint32_t next = *(uint32_t *)(uintptr_t)frame;
        uint32_t handler = *(uint32_t *)(uintptr_t)(frame + 4);
        if (handler) {
            uint32_t disp[4] = { 0, 0, 0, 0 };
            int d = seh_call32(p, handler, er, frame, &ctx, disp);
            if (d == 3) { frame = disp[0]; continue; }
            if (d == 2) { /* nested */ }
        }
        *(uint32_t *)(uintptr_t)p->teb = next;
        frame = next;
    }
}
static void WINAPI RaiseException(DWORD code, DWORD flags, DWORD n, const DWORD *args) {
    w32_proc_t *p = P;
    if (p && p->wow && p->teb) {
        x86_exrec_t er; memset(&er, 0, sizeof er);
        er.code = code; er.flags = flags; er.nparams = MIN(n, 15u);
        uintptr_t ap = (uintptr_t)args;
        if (ap && ap < 0x100000000ull && n) {
            const uint32_t *a = (const uint32_t *)ap;
            for (DWORD i = 0; i < er.nparams; i++) er.info[i] = a[i];
        }
        uint32_t ret = (ap >= 4 && ap < 0x100000000ull) ? *(const uint32_t *)(ap - 4) : 0;
        er.address = ret;
        x86_context_t ctx; memset(&ctx, 0, sizeof ctx);
        ctx.context_flags = 0x10007;
        ctx.seg_gs = 0; ctx.seg_fs = 0x48; ctx.seg_es = 0x10; ctx.seg_ds = 0x10;
        ctx.seg_cs = 0x40; ctx.seg_ss = 0x10;
        ctx.eip = ret; ctx.esp = (uint32_t)ap; ctx.eflags = 0x202;
        if (seh_dispatch32(p, &er, &ctx)) {
            klog("wow64: pid %d exception 0x%08x handled by SEH", p->pid, code);
            return;                                  /* ExceptionContinueExecution */
        }
    }
    char m[100]; snprintf(m, sizeof m, "Unhandled exception 0x%08x raised by the program.", code);
    klog("w32: pid %d RaiseException code=0x%08x flags=0x%x nargs=%u", p ? p->pid : -1, code, flags, n);
    if (p->con) con_printf(p->con, "\n%s\n", m); else msgbox(path_basename(p->path), m, MBI_ERROR, MBX_OK, NULL, NULL);
    w32_exit_process(code);
}
static uintptr_t WINAPI RtlUnwind(void *target, void *ip, void *rec, void *retval) {
    (void)ip;
    w32_proc_t *p = P;
    if (p && p->wow && p->teb && rec && (uintptr_t)target < 0x100000000ull)
        seh_unwind32(p, (uint32_t)(uintptr_t)target, (x86_exrec_t *)rec);
    return (uintptr_t)retval;
}
static void WINAPI RtlMoveMemory(void *d, const void *s, SIZE_T n) { memmove(d, s, n); }
static void WINAPI RtlCopyMemory(void *d, const void *s, SIZE_T n) { memcpy(d, s, n); }
static void WINAPI RtlFillMemory(void *d, SIZE_T n, BYTE f) { memset(d, f, n); }
static void WINAPI RtlZeroMemory(void *d, SIZE_T n) { memset(d, 0, n); }
static BOOL WINAPI IsDebuggerPresent(void) { return 0; }
static void WINAPI OutputDebugStringA(const char *s) { klog("OutputDebugString: %s", s); }
static void WINAPI DebugBreak(void) {}
static BOOL WINAPI IsProcessorFeaturePresent(DWORD f) { return f == 0 || f == 1; }
static BOOL WINAPI Beep(DWORD f, DWORD d) { speaker_beep(f, d); return 1; }
static DWORD WINAPI GetVersion(void) { return 0x00000105; }   /* 5.1; THE WRLD OS, no XP build number */
typedef struct { DWORD size, major, minor, build, platform; char csd[128]; } OSVERSIONINFOA;
static BOOL WINAPI GetVersionExA(OSVERSIONINFOA *v) { v->major = 5; v->minor = 1; v->build = 0; v->platform = 2; strcpy(v->csd, "THE WRLD OS"); return 1; }
static BOOL WINAPI GetComputerNameA(char *b, DWORD *n) { strlcpy(b, computer_name, *n); *n = strlen(b); return 1; }
static BOOL WINAPI GetUserNameA(char *b, DWORD *n) { strlcpy(b, user_name, *n); *n = strlen(b) + 1; return 1; }
typedef struct { WORD arch, r; DWORD page; void *minaddr, *maxaddr; uintptr_t mask; DWORD ncpu, type, gran; WORD level, rev; } SYSTEM_INFO;
static void WINAPI GetSystemInfo(SYSTEM_INFO *s) { memset(s, 0, sizeof *s); s->page = 4096; s->minaddr = (void *)0x10000; s->maxaddr = (void *)(uintptr_t)(ARCH_BITS == 64 ? 0x7FFFFFFEFFFFull : 0x7FFEFFFF); s->mask = (uintptr_t)smp_online_mask64(); s->ncpu = (DWORD)smp_cpu_count();
    s->arch = ARCH_BITS == 64 ? 9 : 0; s->type = ARCH_BITS == 64 ? 8664 : 586; s->gran = 65536; s->level = 6; }
static void WINAPI GetNativeSystemInfo(SYSTEM_INFO *s) { GetSystemInfo(s); }
static UINT WINAPI GetACP(void) { return 1252; }
static UINT WINAPI GetOEMCP(void) { return 437; }
typedef struct { UINT max; BYTE def[2]; BYTE lead[12]; } CPINFO;
static BOOL WINAPI GetCPInfo(UINT cp, CPINFO *c) { memset(c, 0, sizeof *c); c->max = 1; c->def[0] = '?'; return 1; }
static BOOL WINAPI IsValidCodePage(UINT cp) { return 1; }
static BOOL WINAPI IsDBCSLeadByte(BYTE b) { return 0; }
static BOOL WINAPI IsDBCSLeadByteEx(UINT cp, BYTE b) { return 0; }
static int WINAPI MultiByteToWideChar(UINT cp, DWORD f, const char *s, int n, WCHAR *w, int wn) {
    if (n < 0) n = strlen(s) + 1;
    if (!wn) return n;
    int k = MIN(n, wn); for (int i = 0; i < k; i++) w[i] = (uint8_t)s[i];
    return k;
}
static int WINAPI WideCharToMultiByte(UINT cp, DWORD f, const WCHAR *w, int n, char *s, int sn, const char *def, BOOL *used) {
    if (n < 0) { n = 0; while (w[n]) n++; n++; }
    if (!sn) return n;
    int k = MIN(n, sn); for (int i = 0; i < k; i++) s[i] = w[i] < 256 ? (char)w[i] : '?';
    return k;
}
extern const char *w32_env_lookup(const char *name);   /* rsglue.c */
extern void w32_env_store(const char *name, const char *val);
static DWORD WINAPI GetEnvironmentVariableA(const char *n, char *b, DWORD sz) {
    if (!n || !*n) { set_err(87); return 0; }
    const char *v = w32_env_lookup(n);
    if (!v) {
        if (!strcasecmp(n, "OS")) v = "THE_WRLD_OS"; else if (!strcasecmp(n, "USERPROFILE") || !strcasecmp(n, "HOME")) v = USER_HOME;
        else if (!strcasecmp(n, "TEMP") || !strcasecmp(n, "TMP")) v = "C:\\tmp"; else if (!strcasecmp(n, "USERNAME")) v = user_name;
        else if (!strcasecmp(n, "SystemRoot") || !strcasecmp(n, "windir")) v = "C:\\WRLD"; else if (!strcasecmp(n, "PATH")) v = "C:\\WRLD\\System32;C:\\WRLD";
    }
    if (!v) { set_err(203); return 0; }
    DWORD l = strlen(v); if (b && sz > l) strcpy(b, v); return sz > l ? l : l + 1;
}
static BOOL WINAPI SetEnvironmentVariableA(const char *n, const char *v) { if (!n || !*n) { set_err(87); return 0; } w32_env_store(n, v); return 1; }
static char env_block[] = "OS=THE_WRLD_OS\0USERPROFILE=" USER_HOME "\0\0";
static char *WINAPI GetEnvironmentStringsA(void) { return env_block; }
static WCHAR envw[4] = { 0, 0, 0, 0 };
static WCHAR *WINAPI GetEnvironmentStringsW(void) { return envw; }
static BOOL WINAPI FreeEnvironmentStringsA(char *e) { return 1; }
static BOOL WINAPI FreeEnvironmentStringsW(WCHAR *e) { return 1; }
static int WINAPI lstrlenA(const char *s) { return s ? strlen(s) : 0; }
static char *WINAPI lstrcpyA(char *d, const char *s) { return strcpy(d, s); }
static char *WINAPI lstrcpynA(char *d, const char *s, int n) { strlcpy(d, s, n); return d; }
static char *WINAPI lstrcatA(char *d, const char *s) { return strcat(d, s); }
static int WINAPI lstrcmpA(const char *a, const char *b) { int r = strcmp(a, b); return r < 0 ? -1 : r > 0; }
static int WINAPI lstrcmpiA(const char *a, const char *b) { int r = strcasecmp(a, b); return r < 0 ? -1 : r > 0; }
static DWORD WINAPI GetLogicalDrives(void) { DWORD m = 0; for (char l = 'A'; l <= 'Z'; l++) if (vfs_drive_kind(l)) m |= 1 << (l - 'A'); return m; }
static UINT WINAPI GetDriveTypeA(const char *r) { return r && vfs_drive_kind(r[0]) == 2 ? 5 : 3; }
static UINT WINAPI GetWindowsDirectoryA(char *b, UINT n) { strlcpy(b, "C:\\WRLD", n); return 10; }
static UINT WINAPI GetSystemDirectoryA(char *b, UINT n) { strlcpy(b, "C:\\WRLD\\System32", n); return 19; }
static BOOL WINAPI GetDiskFreeSpaceExA(const char *d, uint64_t *a, uint64_t *t, uint64_t *f) { if (a) *a = mm_total() - mm_used(); if (t) *t = mm_total(); if (f) *f = mm_total() - mm_used(); return 1; }

/* ---------------- modules ---------------- */
#define KMOD(i) (0x7C000000u + (i) * 0x10000)
static const char *modnames[] = {
    "kernel32.dll", "msvcrt.dll", "user32.dll", "gdi32.dll", "advapi32.dll", "shell32.dll", "ntdll.dll", "kernelbase.dll", "ucrtbase.dll",
    "d3d10.dll", "dxgi.dll", "d3dcompiler_47.dll", "d3d9.dll", "opengl32.dll", "glu32.dll", "ws2_32.dll", "wsock32.dll", "oleaut32.dll", "imm32.dll", "ole32.dll", "comdlg32.dll", "comctl32.dll", "winspool.drv",
    "isskinu.dll", "isskin.dll"
};
static char kmod_extra[64][96]; static int kmod_nextra;   /* more built-in DLLs, numbered as asked for */
extern uintptr_t w32_load_library_flags(w32_proc_t *p, const char *name, uint32_t flags, int *status);
extern bool w32_free_library(w32_proc_t *p, uintptr_t base);
extern w32_mod_t *w32_mod_by_path(w32_proc_t *p, const char *path);
extern bool w32_set_dll_directory(w32_proc_t *p, const char *dir);
extern DWORD w32_get_dll_directory(w32_proc_t *p, char *buf, DWORD n);
extern void *w32_add_dll_directory(w32_proc_t *p, const char *dir);
extern bool w32_remove_dll_directory(w32_proc_t *p, void *cookie);
extern bool w32_set_default_dll_directories(w32_proc_t *p, uint32_t flags);
static HMODULE builtin_handle(const char *b) {
    for (unsigned i = 0; i < ARRAY_LEN(modnames); i++) if (!strcasecmp(b, modnames[i])) return KMOD(i);
    if (w32_is_system_dll(b)) {                          /* another built-in DLL: a handle of its own */
        for (int i = 0; i < kmod_nextra; i++) if (!strcasecmp(kmod_extra[i], b)) return KMOD(64 + i);
        if (kmod_nextra < 64) { strlcpy(kmod_extra[kmod_nextra], b, sizeof kmod_extra[0]); return KMOD(64 + kmod_nextra++); }
    }
    return 0;
}
static HMODULE mod_handle(const char *n) {
    if (!n) return P->base;
    char b[128]; const char *base = n;
    for (const char *s = n; *s; s++) if (*s == '\\' || *s == '/') base = s + 1;
    strlcpy(b, base, sizeof b);
    if (!strchr(b, '.')) strlcat(b, ".dll", sizeof b);
    if (strpbrk(n, "\\/:") != NULL) {                    /* an explicit path: a loaded copy from that path wins */
        w32_mod_t *m = w32_mod_by_path(P, n);
        if (m) return m->base;
        char full[512]; fixpath(n, full, sizeof full);
        static const char sys32[] = "C:\\WRLD\\System32\\", wow64[] = "C:\\WRLD\\SysWOW64\\";
        bool insys = (!strncasecmp(full, sys32, sizeof sys32 - 1) && !strchr(full + sizeof sys32 - 1, '\\')) ||
                     (!strncasecmp(full, wow64, sizeof wow64 - 1) && !strchr(full + sizeof wow64 - 1, '\\')) ||
                     (!strncasecmp(full, "C:\\WRLD\\", 8) && !strchr(full + 8, '\\'));
        if (!insys) return 0;                            /* a path to a file we do not have loaded is not the built-in */
    }
    HMODULE bh = builtin_handle(b);                      /* bare system names prefer the built-in DLLs */
    if (bh) return bh;
    w32_mod_t *m = w32_mod_by_name(P, b);
    if (m) return m->base;
    return 0;
}
static const char *kmod_name(HMODULE h) {
    if (h >= KMOD(0) && h < KMOD(ARRAY_LEN(modnames)) && !((h - KMOD(0)) & 0xFFFF)) return modnames[(h - KMOD(0)) / 0x10000];
    if (h >= KMOD(64) && h < KMOD(64 + kmod_nextra) && !((h - KMOD(64)) & 0xFFFF)) return kmod_extra[(h - KMOD(64)) / 0x10000];
    return NULL;
}
const char *k32_kmod_name(HMODULE h) { return kmod_name(h); }
static bool wchar_path(const WCHAR *w, char *out, int cap) {
    if (!w || cap <= 0) return false;
    int i = 0;
    for (; w[i] && i < cap - 1; i++) out[i] = (char)(w[i] < 128 ? w[i] : '?');
    out[i] = 0;
    return w[i] == 0;
}
static HMODULE WINAPI GetModuleHandleA(const char *n) { HMODULE h = mod_handle(n); if (!h) set_err(126); return h; }
static HMODULE WINAPI GetModuleHandleW(const WCHAR *n) {
    if (!n) return P ? P->base : 0;
    char b[520];
    if (!wchar_path(n, b, sizeof b)) { set_err(206); return 0; }
    HMODULE h = mod_handle(b); if (!h) set_err(126); return h;
}
static BOOL get_module_handle_ex(DWORD f, const void *n, bool wide, HMODULE *out) {
    if (!out) { set_err(87); return 0; }
    *out = 0;
    if (f & ~7u) { set_err(87); return 0; }
    HMODULE h = 0;
    if (f & 4) {                                          /* FROM_ADDRESS */
        uintptr_t a = (uintptr_t)n;
        if (!a) { set_err(87); return 0; }
        w32_mod_t *m = w32_mod_at(P, a);
        if (m) h = (HMODULE)m->base;
        else if (a >= P->base && a < P->base + P->size) h = P->base;
    } else if (!n) {
        h = P->base;
    } else if (wide) {
        char b[520];
        if (!wchar_path((const WCHAR *)n, b, sizeof b)) { set_err(206); return 0; }
        h = mod_handle(b);
    } else {
        h = mod_handle((const char *)n);
    }
    if (!h) { set_err(126); return 0; }
    *out = h;
    if ((f & 1) && !(f & 2)) { w32_mod_t *m = w32_mod_by_base(P, h); if (m && m->refs < 0x40000000) m->refs += 0x40000000; }   /* PIN: never unloads */
    return 1;
}
static BOOL WINAPI GetModuleHandleExA(DWORD f, const char *n, HMODULE *h) { return get_module_handle_ex(f, n, false, h); }
static BOOL WINAPI GetModuleHandleExW(DWORD f, const WCHAR *n, HMODULE *h) { return get_module_handle_ex(f, n, true, h); }
static HMODULE load_library_common(const char *n, DWORD fl) {
    if (!n) { set_err(87); return 0; }
    if (!*n) { set_err(126); klog("w32: LoadLibrary(\"\") failed"); return 0; }
    if (strlen(n) >= 500) { set_err(206); return 0; }
    bool ispath = strpbrk(n, "\\/:") != NULL;
    if (!ispath && w32_is_system_dll(n)) {               /* bare built-in system DLL: never a file with that name */
        HMODULE h = mod_handle(n);
        if (!h) { set_err(126); klog("w32: LoadLibrary(%s) failed", n); }
        return h;
    }
    int status = 0;
    uintptr_t base = w32_load_library_flags(P, n, fl, &status);
    if (base) {
        if (!(fl & 0x22)) w32_run_dll_inits(P);          /* datafile/image-resource loads never run DllMain */
        return (HMODULE)base;
    }
    const char *bname = path_basename(n);
    if (!strcasecmp(bname, "isskinu.dll") || !strcasecmp(bname, "isskin.dll")) {
        HMODULE h = builtin_handle(bname);               /* optional skin plugin: keep the default wizard */
        if (h) {
            klog("w32: %s: optional skin plugin skipped (its MFC42u runtime is unavailable)", bname);
            return h;
        }
    }
    if (w32_is_system_dll(bname)) {
        HMODULE h = mod_handle(n);                       /* e.g. an explicit path to a built-in without a real file */
        if (h) return h;
    }
    if (status == 2) set_err(193); else set_err(126);
    klog("w32: LoadLibrary(%s) failed (error %u)", n, P ? P->last_error : 0);
    return 0;
}
static HMODULE WINAPI LoadLibraryA(const char *n) { return load_library_common(n, 0); }
static HMODULE WINAPI LoadLibraryW(const WCHAR *n) {
    if (!n) { set_err(87); return 0; }
    char b[520]; if (!wchar_path(n, b, sizeof b)) { set_err(206); return 0; }
    return load_library_common(b, 0);
}
static HMODULE WINAPI LoadLibraryExA(const char *n, HANDLE f, DWORD fl) { (void)f; return load_library_common(n, fl); }
static HMODULE WINAPI LoadLibraryExW(const WCHAR *n, HANDLE f, DWORD fl) {
    if (!n) { set_err(87); return 0; }
    char b[520]; if (!wchar_path(n, b, sizeof b)) { set_err(206); return 0; }
    return load_library_common(b, fl);
}
static BOOL WINAPI FreeLibrary(HMODULE h) {
    if (!h) { set_err(6); return 0; }
    if (kmod_name(h)) return 1;                          /* built-in pseudo modules */
    if (!w32_mod_by_base(P, h)) { set_err(6); return 0; }
    return w32_free_library(P, h) ? 1 : 0;
}
static void *WINAPI GetProcAddress(HMODULE h, const char *name) {
    if (!name) { set_err(127); return NULL; }
    void *fn = NULL;
    w32_mod_t *m = w32_mod_by_base(P, h ? h : P->base);
    if (m) fn = w32_mod_export(P, m, (uintptr_t)name < 0x10000 ? NULL : name, (uint32_t)(uintptr_t)name);
    else {
        const char *dll = kmod_name(h);
        if (dll && (uintptr_t)name >= 0x10000) w32_lookup(dll, name, &fn);
        else if (dll && (uintptr_t)name) {               /* ordinal of a built-in DLL: "OrdinalN" */
            char ord[32]; snprintf(ord, sizeof ord, "Ordinal%u", (unsigned)(uintptr_t)name);
            w32_lookup(dll, ord, &fn);
        }
    }
    if (!fn) {
        set_err(127);
        const char *dn = kmod_name(h);
        klog("w32: pid %d GetProcAddress(%s, %s) failed", P ? P->pid : -1, dn ? dn : "?",
             (uintptr_t)name >= 0x10000 ? name : "(ordinal)");
    }
    return fn;
}
static BOOL WINAPI SetDllDirectoryA(const char *d) {
    if (!d || !*d) return w32_set_dll_directory(P, NULL) ? 1 : 0;
    if (strlen(d) >= 500) { set_err(206); return 0; }
    if (!w32_set_dll_directory(P, d)) { set_err(3); return 0; }
    return 1;
}
static BOOL WINAPI SetDllDirectoryW(const WCHAR *d) {
    if (!d) return SetDllDirectoryA(NULL);
    char a[520]; if (!wchar_path(d, a, sizeof a)) { set_err(206); return 0; }
    return SetDllDirectoryA(a);
}
static DWORD WINAPI GetDllDirectoryA(DWORD n, char *b) {
    char tmp[260]; DWORD l = w32_get_dll_directory(P, tmp, sizeof tmp);
    if (!b || !n) return l;
    if (n <= l) { set_err(122); return l; }
    memcpy(b, tmp, l + 1); return l;
}
static DWORD WINAPI GetDllDirectoryW(DWORD n, WCHAR *b) {
    char tmp[260]; DWORD l = w32_get_dll_directory(P, tmp, sizeof tmp);
    if (!b || !n) return l;
    if (n <= l) { set_err(122); return l; }
    for (DWORD i = 0; i <= l; i++) b[i] = (uint8_t)tmp[i];
    return l;
}
static void *WINAPI AddDllDirectoryA(const char *d) {
    if (!d) { set_err(87); return NULL; }
    if (strlen(d) >= 500) { set_err(206); return NULL; }
    void *c = w32_add_dll_directory(P, d);
    if (!c) set_err(3);
    return c;
}
static void *WINAPI AddDllDirectory(const WCHAR *d) {
    if (!d) { set_err(87); return NULL; }
    char a[520]; if (!wchar_path(d, a, sizeof a)) { set_err(206); return NULL; }
    return AddDllDirectoryA(a);
}
static BOOL WINAPI RemoveDllDirectory(void *cookie) {
    if (!cookie) { set_err(87); return 0; }
    if (!w32_remove_dll_directory(P, cookie)) { set_err(87); return 0; }
    return 1;
}
static BOOL WINAPI SetDefaultDllDirectories(DWORD f) {
    if (!w32_set_default_dll_directories(P, f)) { set_err(87); return 0; }
    return 1;
}
static BOOL WINAPI DisableThreadLibraryCalls(HMODULE h) { (void)h; return 1; }
static int WINAPI MulDiv(int a, int b, int c) { return c ? (int)((int64_t)a * b / c) : -1; }
static DWORD WINAPI FormatMessageA(DWORD f, const void *src, DWORD id, DWORD lang, char *buf, DWORD n, void *args) {
    if (f & 0x100) {
        char *mem = w32_alloc(P, 64);
        if (!mem) return 0;
        if (P && P->wow) { uint32_t q = (uint32_t)(uintptr_t)mem; memcpy(buf, &q, 4); }
        else { char *q = mem; memcpy(buf, &q, sizeof q); }
        buf = mem; n = 64;
    }
    snprintf(buf, n, "Error %u", id); return strlen(buf);
}
static int WINAPI CompareStringA(DWORD lc, DWORD f, const char *a, int na, const char *b, int nb) { int r = (f & 1) ? strcasecmp(a, b) : strcmp(a, b); return r < 0 ? 1 : r > 0 ? 3 : 2; }
static DWORD WINAPI GetUserDefaultLCID(void) { return 0x409; }
static int WINAPI GetLocaleInfoA(DWORD lc, DWORD t, char *b, int n) { if (n) strlcpy(b, ".", n); return 2; }
static BOOL WINAPI GetStringTypeW(DWORD t, const WCHAR *s, int n, WORD *o) { if (n < 0) { n = 0; while (s[n]) n++; } for (int i = 0; i < n; i++) o[i] = s[i] == ' ' ? 0x48 : (s[i] >= '0' && s[i] <= '9') ? 0x84 : 0x101; return 1; }
static int WINAPI LCMapStringW(DWORD lc, DWORD f, const WCHAR *s, int n, WCHAR *d, int dn) { if (n < 0) { n = 0; while (s[n]) n++; n++; } if (!dn) return n; for (int i = 0; i < n && i < dn; i++) d[i] = s[i]; return MIN(n, dn); }
static void *WINAPI EncodePointer(void *p) { return p; }
static void *WINAPI DecodePointer(void *p) { return p; }

/* advapi32 */
static LONG WINAPI RegOpenKeyExA(HANDLE k, const char *s, DWORD o, DWORD sam, HANDLE *r) { return 2; }
static LONG WINAPI RegQueryValueExA(HANDLE k, const char *n, DWORD *r, DWORD *t, BYTE *d, DWORD *sz) { return 2; }
static LONG WINAPI RegCloseKey(HANDLE k) { return 0; }
static LONG WINAPI RegCreateKeyExA(HANDLE k, const char *s, DWORD r, char *c, DWORD o, DWORD sam, void *sa, HANDLE *res, DWORD *d) { if (res) *res = 0x1234; return 0; }
static LONG WINAPI RegSetValueExA(HANDLE k, const char *n, DWORD r, DWORD t, const BYTE *d, DWORD sz) { return 0; }
static BOOL WINAPI CryptAcquireContextA(HANDLE *h, const char *a, const char *b, DWORD t, DWORD f) { *h = 1; return 1; }
static BOOL WINAPI CryptGenRandom(HANDLE h, DWORD n, BYTE *b) { for (DWORD i = 0; i < n; i++) b[i] = rand_next(); return 1; }
static BOOL WINAPI CryptReleaseContext(HANDLE h, DWORD f) { return 1; }
static BOOL WINAPI SystemFunction036(void *b, DWORD n) { for (DWORD i = 0; i < n; i++) ((BYTE *)b)[i] = rand_next(); return 1; }

/* shell32 */
typedef struct { void *fn; } shell_req_t;
static void do_open(void *a) { char *p = a; shell_open(p, NULL); kfree(p); }
static HANDLE WINAPI ShellExecuteA(HWND h, const char *op, const char *file, const char *params, const char *dir, int show) {
    char p[512]; fixpath(file, p, sizeof p);
    if (!vfs_resolve(p, NULL)) return 2;
    wm_defer(do_open, strdup(p));
    return 42;
}
static int WINAPI SHGetFolderPathA(HWND h, int csidl, HANDLE t, DWORD f, char *path) { strcpy(path, csidl == 0 || csidl == 0x10 ? USER_DESKTOP : csidl == 5 ? USER_DOCS : USER_HOME); return 0; }

#define E(n) { #n, (void *)n }
const w32_export_t kernel32_exports[] = {
    E(GetStdHandle), E(SetStdHandle), E(CreateFileA), E(CreateFileW), E(WriteFile), E(ReadFile), E(CloseHandle), E(GetFileSize), E(GetFileSizeEx),
    E(SetFilePointer), E(SetFilePointerEx), E(SetEndOfFile), E(FlushFileBuffers), E(GetFileType), E(DeleteFileA), E(CreateDirectoryA), E(RemoveDirectoryA),
    E(MoveFileA), E(CopyFileA), E(GetFileAttributesA), E(GetCurrentDirectoryA), E(SetCurrentDirectoryA), E(GetModuleFileNameA), E(GetModuleFileNameW),
    E(GetFullPathNameA), E(GetTempPathA), E(FindFirstFileA), E(FindNextFileA), E(FindClose),
    E(WriteConsoleA), E(WriteConsoleW), E(ReadConsoleA), E(SetConsoleTitleA), E(GetConsoleTitleA), E(SetConsoleTextAttribute), E(GetConsoleMode), E(SetConsoleMode),
    E(GetConsoleCP), E(GetConsoleOutputCP), E(SetConsoleCP), E(SetConsoleOutputCP), E(AllocConsole), E(FreeConsole), E(SetConsoleCtrlHandler),
    E(GetConsoleScreenBufferInfo), E(SetConsoleCursorPosition), E(FillConsoleOutputCharacterA), E(FillConsoleOutputAttribute),
    E(ExitProcess), E(TerminateProcess), E(GetCurrentProcess), E(GetCurrentThread), E(GetCurrentProcessId), E(GetCurrentThreadId), E(GetCommandLineA), E(GetCommandLineW),
    E(GetStartupInfoA), E(GetStartupInfoW), E(Sleep), E(SleepEx), E(SwitchToThread), E(CreateThread), E(WaitForSingleObject), E(WaitForMultipleObjects), E(GetExitCodeThread), E(TerminateThread),
    E(CreateEventA), E(SetEvent), E(ResetEvent), E(CreateMutexA), E(ReleaseMutex), E(CreateSemaphoreA), E(ReleaseSemaphore), E(DuplicateHandle), E(GetExitCodeProcess), E(CreateProcessA),
    E(GetProcessHeap), E(HeapCreate), E(HeapDestroy), E(HeapAlloc), E(HeapReAlloc), E(HeapFree), E(HeapSize), E(HeapValidate), E(GlobalAlloc), E(GlobalFree), E(GlobalLock), E(GlobalUnlock),
    E(LocalAlloc), E(LocalFree), E(VirtualAlloc), E(VirtualFree), E(VirtualQuery), E(VirtualProtect), E(FlushInstructionCache), E(GlobalMemoryStatus), E(GlobalMemoryStatusEx),
    E(GetLocalTime), E(GetSystemTime), E(GetSystemTimeAsFileTime), E(SystemTimeToFileTime), E(FileTimeToSystemTime), E(FileTimeToLocalFileTime), E(GetTickCount), E(GetTickCount64),
    E(QueryPerformanceCounter), E(QueryPerformanceFrequency), E(GetTimeZoneInformation),
    E(InitializeCriticalSection), E(InitializeCriticalSectionAndSpinCount), E(DeleteCriticalSection), E(EnterCriticalSection), E(LeaveCriticalSection), E(TryEnterCriticalSection),
    E(InterlockedIncrement), E(InterlockedDecrement), E(InterlockedExchange), E(InterlockedExchangeAdd), E(InterlockedCompareExchange), E(InitializeSListHead), E(InitOnceInitialize),
    E(AcquireSRWLockExclusive), E(ReleaseSRWLockExclusive), E(InitializeSRWLock),
    E(TlsAlloc), E(TlsFree), E(TlsGetValue), E(TlsSetValue), E(FlsAlloc), E(FlsGetValue), E(FlsSetValue), E(FlsFree),
    E(GetLastError), E(SetLastError), E(SetErrorMode), E(SetUnhandledExceptionFilter), E(UnhandledExceptionFilter), E(RaiseException), E(RtlUnwind),
    E(RtlMoveMemory), E(RtlCopyMemory), E(RtlFillMemory), E(RtlZeroMemory), E(IsDebuggerPresent),
    E(OutputDebugStringA), E(DebugBreak), E(IsProcessorFeaturePresent), E(Beep), E(GetVersion), E(GetVersionExA), E(GetComputerNameA), E(GetSystemInfo), E(GetNativeSystemInfo),
    E(GetACP), E(GetOEMCP), E(GetCPInfo), E(IsValidCodePage), E(IsDBCSLeadByte), E(IsDBCSLeadByteEx), E(MultiByteToWideChar), E(WideCharToMultiByte),
    E(GetEnvironmentVariableA), E(SetEnvironmentVariableA), E(GetEnvironmentStringsA), E(GetEnvironmentStringsW), E(FreeEnvironmentStringsA), E(FreeEnvironmentStringsW),
    E(lstrlenA), E(lstrcpyA), E(lstrcpynA), E(lstrcatA), E(lstrcmpA), E(lstrcmpiA), E(GetLogicalDrives), E(GetDriveTypeA), E(GetWindowsDirectoryA), E(GetSystemDirectoryA), E(GetDiskFreeSpaceExA),
    E(GetModuleHandleA), E(GetModuleHandleW), E(GetModuleHandleExA), E(GetModuleHandleExW), E(LoadLibraryA), E(LoadLibraryW), E(LoadLibraryExA), E(LoadLibraryExW),
    E(FreeLibrary), E(GetProcAddress), E(DisableThreadLibraryCalls), E(SetDllDirectoryA), E(SetDllDirectoryW), E(GetDllDirectoryA), E(GetDllDirectoryW),
    E(AddDllDirectory), E(AddDllDirectoryA), E(RemoveDllDirectory), E(SetDefaultDllDirectories),
    E(MulDiv), E(FormatMessageA), E(CompareStringA), E(GetUserDefaultLCID), E(GetLocaleInfoA), E(GetStringTypeW), E(LCMapStringW), E(EncodePointer), E(DecodePointer),
    { "RtlCaptureContext", (void *)RtlUnwind },
};
const int kernel32_count = ARRAY_LEN(kernel32_exports);
const w32_export_t advapi32_exports[] = {
    E(GetUserNameA), E(RegOpenKeyExA), E(RegQueryValueExA), E(RegCloseKey), E(RegCreateKeyExA), E(RegSetValueExA),
    E(CryptAcquireContextA), E(CryptGenRandom), E(CryptReleaseContext), E(SystemFunction036),
};
const int advapi32_count = ARRAY_LEN(advapi32_exports);
const w32_export_t shell32_exports[] = { E(ShellExecuteA), E(SHGetFolderPathA) };
const int shell32_count = ARRAY_LEN(shell32_exports);

/* WoW64: the signatures of this file's API functions (tools/gen_wow_sigs.py) */
#if defined(__x86_64__) && !defined(WOW_SCAN) && __has_include("kernel32.sig.inc")
#include "kernel32.sig.inc"
#endif
