/* WoW64: 32-bit (x86) Windows programs on the 64-bit edition, as Windows runs them.
 *
 * A 32-bit program runs in the processor's compatibility mode (a 32-bit code segment, in
 * ring 0 like 64-bit programs, on its task's stack, which is below 4 GiB like all kernel
 * memory). Its image and its 32-bit DLLs are mapped in the 4..16 MiB window of its address
 * space. Every function it imports from a built-in DLL is bound to a small 32-bit stub that
 * switches to 64-bit mode (src/arch/x86_64/wow64.asm) and calls wow_dispatch here, which reads
 * the arguments from the 32-bit stack according to the function's signature (generated from
 * the sources by tools/gen_wow_sigs.py), calls the 64-bit implementation, and returns the way
 * the 32-bit caller expects (eax, edx:eax or st0; stdcall functions pop their arguments).
 * Pointers need no translation: everything the program and the kernel share lies below 4 GiB.
 * What does need it is any structure whose layout differs (pointer-sized fields): those
 * functions have translators below, as do the printf and scanf families, whose variable
 * arguments are 4 bytes each on the 32-bit stack. The API calls back into the program (window
 * procedures, threads, the entry point, CRT callbacks) through wow_call. */
#include "w32.h"
#include "smp.h"

#ifdef __x86_64__
/* ---------------------------------------------------------------- basics */
extern char kernel_start[], kernel_text_end[];
extern uint64_t wow_call64(const void *fn, const uint64_t *args, int n, uint32_t fpmask, double *xmm0);
extern uint64_t wow_call32(uint32_t fn, const uint32_t *args, int n);
extern void wow_entry64(void), wow_setjmp32(void), wow_longjmp32(void), wow_ftol32(void), wow_ftol2_32(void), wow_allshl32(void), wow_aullshr32(void);
extern void wow_set_teb32(uint32_t base);
extern const char *k32_kmod_name(HMODULE h);
void *w32_crt_iob(int i);                                 /* msvcrt.c: the 64-bit FILE of stdin/stdout/stderr */
int wow_active;

typedef struct { uint32_t kind, pop, edx, pad; uint64_t val; } wow_ret_t;   /* wow64.asm's layout */
typedef struct wow_fn wow_fn_t;
typedef uint64_t (*wow_custom_t)(wow_fn_t *f, uint32_t *a, wow_ret_t *r);
struct wow_fn {
    uint8_t stub[16];               /* first: this is the function's address for the program */
    const void *fn;                 /* the 64-bit implementation (NULL: not implemented) */
    const char *sig;
    wow_custom_t custom;
    int aux;
    char name[64];                  /* "dll!name", for messages */
    wow_fn_t *next, *addr_next;
};
#define NHASH 1024
static wow_fn_t *fns[NHASH];
static wow_fn_t *addr_fns[NHASH];
static uint32_t hash_str(const char *s) { uint32_t h = 2166136261u; while (*s) h = (h ^ (uint8_t)tolower(*s++)) * 16777619u; return h; }

static bool in_kernel_text(const void *p) { return (const char *)p >= kernel_start && (const char *)p < kernel_text_end; }
bool wow_is32(const void *fn) {
    w32_proc_t *p = w32_cur();
    uintptr_t a = (uintptr_t)fn;
    return p && p->wow && a && a < 0x100000000ull && !in_kernel_text(fn);
}

/* ---------------------------------------------------------------- signatures */
typedef struct { const void *fn; const char *sig; } wowsig_t;
extern const wowsig_t __start_wowsigs[], __stop_wowsigs[];
#include "rust.sig.inc"
static const wowsig_t **sorted; static int nsorted;
static void sig_index(void) {
    if (sorted) return;
    int n = __stop_wowsigs - __start_wowsigs;
    sorted = kmalloc(MAX(n, 1) * sizeof *sorted);
    if (!sorted) return;
    for (int i = 0; i < n; i++) sorted[i] = &__start_wowsigs[i];
    for (int gap = n / 2; gap > 0; gap /= 2)                      /* Shell sort by address */
        for (int i = gap; i < n; i++) {
            const wowsig_t *t = sorted[i]; int j = i;
            while (j >= gap && (uintptr_t)sorted[j - gap]->fn > (uintptr_t)t->fn) { sorted[j] = sorted[j - gap]; j -= gap; }
            sorted[j] = t;
        }
    nsorted = n;
    klog("wow64: %d API signatures", n);
}
static const char *sig_of(const void *fn, const char *dll, const char *name) {
    sig_index();
    int lo = 0, hi = nsorted - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        uintptr_t a = (uintptr_t)sorted[mid]->fn;
        if (a == (uintptr_t)fn) return sorted[mid]->sig;
        if (a < (uintptr_t)fn) lo = mid + 1; else hi = mid - 1;
    }
    if (name) {
        char g[64]; w32_dll_group(dll ? dll : "", g, sizeof g);
        if (!strcmp(g, "kernelbase") || !strcmp(g, "ntdll")) strlcpy(g, "kernel32", sizeof g);
        const char *any = NULL;
        for (int i = 0; wowsig_rust[i].name; i++) if (!strcmp(wowsig_rust[i].name, name)) { if (!strcmp(wowsig_rust[i].group, g)) return wowsig_rust[i].sig; any = wowsig_rust[i].sig; }
        if (any) return any;
    }
    return NULL;
}

/* ---------------------------------------------------------------- stubs */
static wow_fn_t *new_fn(const void *fn, const char *sig, wow_custom_t custom, int aux, const char *dll, const char *name) {
    /* The stub's address is written into a 32-bit process's IAT: it must be below 4 GiB. */
    wow_fn_t *f = kmalloc_low(sizeof *f);
    if (!f) return NULL;
    memset(f, 0, sizeof *f);
    uint32_t self = (uint32_t)(uintptr_t)f, entry = (uint32_t)(uintptr_t)wow_entry64;
    f->stub[0] = 0x68; memcpy(f->stub + 1, &self, 4);              /* push f */
    f->stub[5] = 0xEA; memcpy(f->stub + 6, &entry, 4);             /* jmp 0x08:wow_entry64 */
    f->stub[10] = 0x08; f->stub[11] = 0x00;
    f->stub[12] = 0xCC;
    f->fn = fn; f->sig = sig; f->custom = custom; f->aux = aux;
    snprintf(f->name, sizeof f->name, "%s!%s", dll ? dll : "?", name ? name : "?");
    uint32_t ah = (uint32_t)(((uintptr_t)f >> 4) * 2654435761u) % NHASH;
    f->addr_next = addr_fns[ah]; addr_fns[ah] = f;
    return f;
}
/* If a pointer handed to the kernel is one of our low 32-bit stubs (for
 * example a built-in window procedure returned to a program through
 * GetClassInfo/GetWindowLongPtr and passed back to RegisterClass/SetWindowLong/
 * CallWindowProc), return the real 64-bit implementation instead of entering
 * the stub in 32-bit mode. */
void *wow_unwrap_stub(const void *fn) {
    if (!fn) return NULL;
    uint32_t ah = (uint32_t)(((uintptr_t)fn >> 4) * 2654435761u) % NHASH;
    for (wow_fn_t *f = addr_fns[ah]; f; f = f->addr_next)
        if ((const void *)f == fn) return f->fn ? (void *)f->fn : (void *)fn;
    return (void *)fn;
}
/* one stub per (function, translator), shared by every 32-bit process */
static wow_fn_t *stub_for(const void *fn, const char *sig, wow_custom_t custom, int aux, const char *dll, const char *name) {
    char nm[64]; snprintf(nm, sizeof nm, "%s!%s", dll ? dll : "?", name ? name : "?");
    uint32_t h = (fn ? (uint32_t)(((uintptr_t)fn >> 4) * 2654435761u) : hash_str(nm)) % NHASH;
    for (wow_fn_t *f = fns[h]; f; f = f->next)
        if (f->fn == fn && f->custom == custom && f->aux == aux && (fn || !strcmp(f->name, nm))) return f;
    wow_fn_t *f = new_fn(fn, sig, custom, aux, dll, name);
    if (!f) return NULL;
    f->next = fns[h]; fns[h] = f;
    return f;
}

/* ---------------------------------------------------------------- argument conversion */
static uint8_t iob32[20][32];                             /* msvcrt's FILE for 32-bit programs */
static uint64_t wptr(uint32_t v) {
    if (v >= 0xFFFF0000u) return (uint64_t)(int64_t)(int32_t)v;   /* INVALID_HANDLE_VALUE, HWND_TOPMOST, pseudo handles */
    uintptr_t a = v;
    if (a >= (uintptr_t)iob32 && a < (uintptr_t)iob32 + sizeof iob32 && !((a - (uintptr_t)iob32) % 32)) {
        int i = (a - (uintptr_t)iob32) / 32;
        if (i < 3) return (uintptr_t)w32_crt_iob(i);
    }
    return v;
}
static uint64_t generic(const void *fn, const char *sig, uint32_t *a, wow_ret_t *r) {
    uint64_t v[32]; uint64_t outv[16]; uint32_t *outp[16];
    int n = 0, nout = 0; uint32_t fpm = 0; uint32_t *p = a;
    bool is_cdecl = strstr(sig, ":c") != NULL, var = strstr(sig, ":v") != NULL;
    for (const char *s = sig + 2; *s && *s != ':' && n < 24; s++) {
        switch (*s) {
        case 'i': case 's': v[n++] = (uint64_t)(int64_t)(int32_t)*p++; break;
        case 'p': v[n++] = wptr(*p++); break;
        case 'P': {
            uint32_t *q = (uint32_t *)(uintptr_t)*p++;
            if (q && nout < 16) { outp[nout] = q; outv[nout] = wptr(*q); v[n++] = (uintptr_t)&outv[nout]; nout++; }
            else v[n++] = (uintptr_t)q;
            break;
        }
        case 'q': v[n++] = p[0] | (uint64_t)p[1] << 32; p += 2; break;
        case 'd': memcpy(&v[n], p, 8); p += 2; fpm |= 1u << n; n++; break;
        case 'f': v[n] = p[0]; p++; fpm |= 1u << n; n++; break;
        default: v[n++] = *p++; break;
        }
    }
    if (var) for (int k = 0; k < 8 && n < 32; k++) v[n++] = wptr(*p++);
    r->pop = is_cdecl ? 0 : (uint32_t)((uint8_t *)p - (uint8_t *)a);
    while (n < 4) v[n++] = 0;
    double x0 = 0;
    uint64_t res = wow_call64(fn, v, n, fpm, &x0);
    for (int k = 0; k < nout; k++) *outp[k] = (uint32_t)outv[k];
    switch (sig[0]) {
    case 'q': r->edx = (uint32_t)(res >> 32); break;
    case 'd': r->kind = 2; memcpy(&r->val, &x0, 8); break;
    case 'f': r->kind = 3; memcpy(&r->val, &x0, 4); break;
    }
    return res;
}
uint64_t wow_dispatch(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    if (f->custom) return f->custom(f, a, r);
    uint64_t res = generic(f->fn, f->sig, a, r);
    if (f->aux > 0) r->pop = MAX(r->pop, (uint32_t)f->aux * 4);                /* a COM method: 'this' and the interface's arguments, whatever the implementation declares */
    return res;
}

/* ---------------------------------------------------------------- calling into the program */
uint64_t wow_call(const void *fn, int n, const uintptr_t *args) {
    uint32_t a[16];
    for (int i = 0; i < n && i < 16; i++) a[i] = (uint32_t)args[i];
    return wow_call32((uint32_t)(uintptr_t)fn, a, MIN(n, 16));
}
/* A built-in user32 window procedure is 64-bit kernel text. Give a 32-bit
 * program a 32-bit stdcall stub for it instead of a raw 64-bit code address. */
uintptr_t wow_export_wndproc(void *fn) {
    w32_proc_t *p = w32_cur();
    if (!fn) return 0;
    if (!p || !p->wow || !in_kernel_text(fn)) return (uintptr_t)fn;
    wow_fn_t *f = stub_for(fn, "i:pppp", NULL, 0, "user32.dll", "WndProc");
    return f ? (uintptr_t)f : 0;
}

/* messages whose lParam points at a structure with pointer-sized fields: a 32-bit copy for
 * the 32-bit window procedure, and what it changed copied back */
typedef struct { uintptr_t params, inst, menu, parent; int cy, cx, y, x; LONG style; uintptr_t name, cls; DWORD ex; } cs64_t;
typedef struct { uint32_t params, inst, menu, parent; int cy, cx, y, x; LONG style; uint32_t name, cls; DWORD ex; } cs32_t;
typedef struct { uintptr_t hwnd, after; int x, y, cx, cy; UINT flags; } wp64_t;
typedef struct { uint32_t hwnd, after; int x, y, cx, cy; UINT flags; } wp32_t;
typedef struct { int32_t r[12]; wp64_t *pos; } nc64_t;
typedef struct { int32_t r[12]; uint32_t pos; } nc32_t;
typedef struct { UINT type, id, item, action, state; uintptr_t hwnd, hdc; int32_t rc[4]; uintptr_t data; } di64_t;
typedef struct { UINT type, id, item, action, state; uint32_t hwnd, hdc; int32_t rc[4]; uint32_t data; } di32_t;
typedef struct { UINT type, id, item, w, h; uintptr_t data; } mi64_t;
typedef struct { UINT type, id, item, w, h; uint32_t data; } mi32_t;
typedef struct { uintptr_t data; DWORD n; uintptr_t p; } cd64_t;
typedef struct { uint32_t data; DWORD n; uint32_t p; } cd32_t;
LRESULT wow_wndproc(void *fn, HWND h, UINT m, WPARAM w, LPARAM l) {
    union { cs32_t cs; wp32_t wp; struct { nc32_t nc; wp32_t pos; } nc; di32_t di; mi32_t mi; cd32_t cd; uint8_t raw[160]; } u;
    uint32_t lp = (uint32_t)l;
    if (l) switch (m) {
    case 0x0001: case 0x0081: {                                   /* WM_CREATE, WM_NCCREATE */
        cs64_t *s = (cs64_t *)l;
        u.cs = (cs32_t){ (uint32_t)s->params, (uint32_t)s->inst, (uint32_t)s->menu, (uint32_t)s->parent, s->cy, s->cx, s->y, s->x, s->style, (uint32_t)s->name, (uint32_t)s->cls, s->ex };
        lp = (uint32_t)(uintptr_t)&u.cs;
        break;
    }
    case 0x0046: case 0x0047: {                                   /* WM_WINDOWPOSCHANGING / CHANGED */
        wp64_t *s = (wp64_t *)l;
        u.wp = (wp32_t){ (uint32_t)s->hwnd, (uint32_t)s->after, s->x, s->y, s->cx, s->cy, s->flags };
        lp = (uint32_t)(uintptr_t)&u.wp;
        break;
    }
    case 0x0083:                                                  /* WM_NCCALCSIZE */
        if (w) {
            nc64_t *s = (nc64_t *)l;
            memcpy(u.nc.nc.r, s->r, sizeof s->r);
            if (s->pos) u.nc.pos = (wp32_t){ (uint32_t)s->pos->hwnd, (uint32_t)s->pos->after, s->pos->x, s->pos->y, s->pos->cx, s->pos->cy, s->pos->flags };
            u.nc.nc.pos = s->pos ? (uint32_t)(uintptr_t)&u.nc.pos : 0;
            lp = (uint32_t)(uintptr_t)&u.nc.nc;
        }
        break;
    case 0x002B: {                                                /* WM_DRAWITEM */
        di64_t *s = (di64_t *)l;
        u.di = (di32_t){ s->type, s->id, s->item, s->action, s->state, (uint32_t)s->hwnd, (uint32_t)s->hdc, { s->rc[0], s->rc[1], s->rc[2], s->rc[3] }, (uint32_t)s->data };
        lp = (uint32_t)(uintptr_t)&u.di;
        break;
    }
    case 0x002C: {                                                /* WM_MEASUREITEM */
        mi64_t *s = (mi64_t *)l;
        u.mi = (mi32_t){ s->type, s->id, s->item, s->w, s->h, (uint32_t)s->data };
        lp = (uint32_t)(uintptr_t)&u.mi;
        break;
    }
    case 0x004A: {                                                /* WM_COPYDATA */
        cd64_t *s = (cd64_t *)l;
        u.cd = (cd32_t){ (uint32_t)s->data, s->n, (uint32_t)s->p };
        lp = (uint32_t)(uintptr_t)&u.cd;
        break;
    }
    case 0x004E: {                                                /* WM_NOTIFY: the header, then the rest as it is */
        const uint8_t *s = (const uint8_t *)l;
        uint32_t hdr[3] = { (uint32_t)*(const uint64_t *)s, (uint32_t)*(const uint64_t *)(s + 8), *(const uint32_t *)(s + 16) };
        memcpy(u.raw, hdr, 12);
        memcpy(u.raw + 12, s + 24, sizeof u.raw - 12);
        lp = (uint32_t)(uintptr_t)u.raw;
        break;
    }
    }
    uintptr_t args[4] = { h, m, (uint32_t)w, lp };
    LRESULT res = (LRESULT)(int32_t)(uint32_t)wow_call(fn, 4, args);
    if (l && lp != (uint32_t)l) switch (m) {
    case 0x0046: { wp64_t *s = (wp64_t *)l; s->after = wptr(u.wp.after); s->x = u.wp.x; s->y = u.wp.y; s->cx = u.wp.cx; s->cy = u.wp.cy; s->flags = u.wp.flags; break; }
    case 0x0083: { nc64_t *s = (nc64_t *)l; memcpy(s->r, u.nc.nc.r, sizeof s->r); break; }
    case 0x002C: { mi64_t *s = (mi64_t *)l; s->w = u.mi.w; s->h = u.mi.h; break; }
    }
    return res;
}

/* ---------------------------------------------------------------- translators */
#define ARG(i) (a[i])
#define PTR(i) ((void *)(uintptr_t)a[i])
#define POP(n) (r->pop = (n) * 4)
#define CALL(type, ...) (((type)f->fn)(__VA_ARGS__))
static void put16(uint8_t *b, int o, uint16_t v) { memcpy(b + o, &v, 2); }
static void put32(uint8_t *b, int o, uint32_t v) { memcpy(b + o, &v, 4); }
static uint32_t get32(const uint8_t *b, int o) { uint32_t v; memcpy(&v, b + o, 4); return v; }

/* kernel32 */
static uint64_t t_GetStartupInfo(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(1); uint8_t *s = PTR(0);
    if (s) { memset(s, 0, 68); put32(s, 0, 68); put16(s, 48, 1); }
    return 0;
}
static uint64_t t_GetSystemInfo(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(1); uint8_t *s = PTR(0);
    if (!s) return 0;
    bool native = f->aux;                                         /* GetNativeSystemInfo: the machine is x64 */
    memset(s, 0, 36);
    put16(s, 0, native ? 9 : 0); put32(s, 4, 4096); put32(s, 8, 0x10000); put32(s, 12, 0x7FFEFFFF);
    uint32_t ncpu = (uint32_t)smp_cpu_count();
    uint32_t mask = ncpu >= 32 ? 0xFFFFFFFFu : (uint32_t)(smp_online_mask64() & 0xFFFFFFFFu);
    put32(s, 16, mask); put32(s, 20, ncpu); put32(s, 24, native ? 8664 : 586); put32(s, 28, 65536); put16(s, 32, 6);
    return 0;
}
static uint64_t t_GlobalMemoryStatus(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(1); uint8_t *s = PTR(0);
    if (!s) return 0;
    uint64_t total = mm_phys_total(), avail = mm_total() > mm_used() ? mm_total() - mm_used() : 0;
    uint32_t t = (uint32_t)MIN(total, 0x7FFFFFFFull), av = (uint32_t)MIN(avail, 0x7FFFFFFFull);
    put32(s, 0, 32); put32(s, 4, mm_total() ? (uint32_t)((uint64_t)mm_used() * 100 / mm_total()) : 0);
    put32(s, 8, t); put32(s, 12, av); put32(s, 16, t); put32(s, 20, av); put32(s, 24, 0x7FFE0000); put32(s, 28, av);
    return 0;
}
static void fill_mbi32(uint8_t *m, uintptr_t addr) {
    w32_mbi_t q;
    w32_query_memory(w32_cur(), addr, &q);
    memset(m, 0, 28);
    put32(m, 0, (uint32_t)q.base); put32(m, 4, (uint32_t)q.alloc_base); put32(m, 8, q.alloc_prot);
    put32(m, 12, (uint32_t)q.size); put32(m, 16, q.state); put32(m, 20, q.prot); put32(m, 24, q.type);
}
static uint64_t t_VirtualQuery(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(3); uint8_t *m = PTR(1);
    if (!m || ARG(2) < 28) { return 0; }
    fill_mbi32(m, ARG(0));
    return 28;
}
static uint64_t t_VirtualQueryEx(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(4); uint8_t *m = PTR(2);
    if (!m || ARG(3) < 28) return 0;
    fill_mbi32(m, ARG(1));
    return 28;
}
/* CRITICAL_SECTION (24 bytes): DebugInfo, LockCount, RecursionCount, OwningThread, LockSemaphore, SpinCount */
typedef struct { uint32_t debug; int32_t lock, rec; uint32_t owner, sem, spin; } cs32x_t;
static uint64_t t_InitCS(wow_fn_t *f, uint32_t *a, wow_ret_t *r) { POP(f->aux); cs32x_t *cs = PTR(0); if (cs) memset(cs, 0, sizeof *cs); return 1; }
static uint64_t t_DeleteCS(wow_fn_t *f, uint32_t *a, wow_ret_t *r) { POP(1); return 0; }
static bool cs_take(cs32x_t *cs) {
    uint32_t me = task_current()->pid;
    uintptr_t fl = irq_save();
    bool ok = !cs->owner || cs->owner == me || !task_find((int)cs->owner);
    if (ok) { if (cs->owner != me) { cs->owner = me; cs->rec = 0; } cs->rec++; cs->lock++; }
    irq_restore(fl);
    return ok;
}
static uint64_t t_EnterCS(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(1); cs32x_t *cs = PTR(0);
    if (!cs) return 0;
    for (int spins = 0; !cs_take(cs); spins++) { if (spins < 4) task_yield(); else task_sleep(1); }
    return 0;
}
static uint64_t t_TryEnterCS(wow_fn_t *f, uint32_t *a, wow_ret_t *r) { POP(1); cs32x_t *cs = PTR(0); return cs && cs_take(cs); }
static uint64_t t_LeaveCS(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(1); cs32x_t *cs = PTR(0);
    if (!cs || cs->owner != (uint32_t)task_current()->pid) return 0;
    cs->lock--;
    if (--cs->rec <= 0) { cs->rec = 0; cs->owner = 0; }
    return 0;
}
/* a handle array: aux = (index of the count) | (index of the array) << 4 | (number of arguments) << 8 */
static uint64_t t_HandleArray(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    int ci = f->aux & 15, ai = (f->aux >> 4) & 15, n = f->aux >> 8;
    POP(n);
    uint32_t cnt = MIN(ARG(ci), 64u), *h32 = PTR(ai);
    HANDLE hs[64];
    for (uint32_t i = 0; i < cnt && h32; i++) hs[i] = (HANDLE)wptr(h32[i]);
    uint64_t v[8];
    for (int i = 0; i < n; i++) v[i] = i == ai ? (h32 ? (uintptr_t)hs : 0) : wptr(ARG(i));
    double x;
    return wow_call64(f->fn, v, MAX(n, 4), 0, &x);
}
static uint64_t t_GetProcAddress(wow_fn_t *f, uint32_t *a, wow_ret_t *r);
static uint64_t t_wglGetProcAddress(wow_fn_t *f, uint32_t *a, wow_ret_t *r);
static uint64_t t_IsWow64Process(wow_fn_t *f, uint32_t *a, wow_ret_t *r) { POP(2); uint32_t *b = PTR(1); if (b) *b = 1; return 1; }
static uint64_t t_IsWow64Process2(wow_fn_t *f, uint32_t *a, wow_ret_t *r) { POP(3); uint16_t *pm = PTR(1), *nm = PTR(2); if (pm) *pm = 0x014C; if (nm) *nm = 0x8664; return 1; }
static uint64_t t_SysWow64Dir(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(2); static const char d[] = "C:\\WRLD\\SysWOW64";
    if (f->aux) { uint16_t *b = PTR(0); for (uint32_t i = 0; b && i < ARG(1) && i <= sizeof d - 1; i++) b[i] = (uint8_t)d[i]; }
    else if (PTR(0)) strlcpy(PTR(0), d, ARG(1));
    return sizeof d - 1;
}
static uint64_t t_CreateProcess(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(10);
    uint8_t si[104] = { 0 }; si[0] = 104;
    struct { HANDLE proc, thread; DWORD pid, tid; } pi = { 0 };
    BOOL ok = CALL(BOOL (WINAPI *)(const void *, void *, void *, void *, BOOL, DWORD, void *, const void *, void *, void *),
                   PTR(0), PTR(1), NULL, NULL, (BOOL)ARG(4), ARG(5), PTR(6), PTR(7), si, &pi);
    uint32_t *o = PTR(9);
    if (o) { o[0] = (uint32_t)pi.proc; o[1] = (uint32_t)pi.thread; o[2] = pi.pid; o[3] = pi.tid; }
    return ok;
}
static uint64_t t_ICX64(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(5);
    int64_t *d = PTR(0), x = a[1] | (int64_t)a[2] << 32, c = a[3] | (int64_t)a[4] << 32;
    int64_t old = __sync_val_compare_and_swap(d, c, x);
    r->edx = (uint32_t)((uint64_t)old >> 32);
    return (uint32_t)old;
}

/* msvcrt */
static uint64_t t_getmainargs(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    w32_proc_t *p = w32_cur();
    uint32_t *argc = PTR(0), *argv = PTR(1), *env = PTR(2);
    if (argc) *argc = p->argc;
    if (argv) *argv = (uint32_t)(uintptr_t)(f->aux ? p->wow_wargv : p->wow_argv);
    if (env) *env = (uint32_t)(uintptr_t)p->wow_envp;
    p->wow_initenv = (uint32_t)(uintptr_t)p->wow_envp;
    return 0;
}
static uint64_t t_p_argv(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    w32_proc_t *p = w32_cur();
    switch (f->aux) {
    case 0: p->wow_argv_var = (uint32_t)(uintptr_t)p->wow_argv; return (uintptr_t)&p->wow_argv_var;
    case 1: p->wow_envp_var = (uint32_t)(uintptr_t)p->wow_envp; return (uintptr_t)&p->wow_envp_var;
    case 2: p->wow_wargv_var = (uint32_t)(uintptr_t)p->wow_wargv; return (uintptr_t)&p->wow_wargv_var;
    default: p->wow_initenv = (uint32_t)(uintptr_t)p->wow_envp; return (uintptr_t)&p->wow_initenv;
    }
}
static uint64_t t_iob_func(wow_fn_t *f, uint32_t *a, wow_ret_t *r) { return f->aux ? (uintptr_t)iob32[MIN(ARG(0), 2u)] : (uintptr_t)iob32; }
static uint32_t lconv32[24];
static uint64_t t_localeconv(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    static char dot[] = ".", empty[] = "";
    for (int i = 0; i < 10; i++) lconv32[i] = (uint32_t)(uintptr_t)(i == 0 ? dot : empty);
    memset(&lconv32[10], 0x7F, 8);
    return (uintptr_t)lconv32;
}

/* printf and scanf: the variable arguments, read by the format, into 8-byte slots */
static int marshal(const void *fmt, bool wide, bool scan, const uint32_t *ap, uint64_t *out, int cap) {
    int n = 0, i = 0;
    #define CH(k) (wide ? ((const uint16_t *)fmt)[k] : ((const uint8_t *)fmt)[k])
    if (!fmt || !ap) return 0;
    while (CH(i) && n < cap) {
        if (CH(i++) != '%') continue;
        if (CH(i) == '%') { i++; continue; }
        bool suppress = false;
        if (scan && CH(i) == '*') { suppress = true; i++; }
        while (CH(i) == '-' || CH(i) == '+' || CH(i) == ' ' || CH(i) == '#' || CH(i) == '0') i++;
        if (CH(i) == '*') { if (!scan) out[n++] = (uint64_t)(int64_t)(int32_t)*ap++; i++; }
        while (CH(i) >= '0' && CH(i) <= '9') i++;
        if (CH(i) == '.') {
            i++;
            if (CH(i) == '*') { if (!scan && n < cap) out[n++] = (uint64_t)(int64_t)(int32_t)*ap++; i++; }
            while (CH(i) >= '0' && CH(i) <= '9') i++;
        }
        int size = 4;                                             /* bytes the argument takes on the 32-bit stack */
        for (;;) {
            int c = CH(i);
            if (c == 'l' && CH(i + 1) == 'l') { size = 8; i += 2; }
            else if (c == 'I' && CH(i + 1) == '6' && CH(i + 2) == '4') { size = 8; i += 3; }
            else if (c == 'I' && CH(i + 1) == '3' && CH(i + 2) == '2') { size = 4; i += 3; }
            else if (c == 'q' || c == 'j') { size = 8; i++; }
            else if (c == 'h' || c == 'l' || c == 'L' || c == 'w' || c == 'z' || c == 't' || c == 'I') i++;
            else break;
        }
        int conv = CH(i);
        if (!conv) break;
        i++;
        if (scan) {
            if (conv == '[') { if (CH(i) == '^') i++; if (CH(i) == ']') i++; while (CH(i) && CH(i) != ']') i++; if (CH(i)) i++; }
            if (!suppress && n < cap) out[n++] = *ap++;          /* every conversion stores through a pointer */
            continue;
        }
        switch (conv) {
        case 'd': case 'i':
            if (size == 8) { out[n++] = ap[0] | (uint64_t)ap[1] << 32; ap += 2; } else out[n++] = (uint64_t)(int64_t)(int32_t)*ap++;
            break;
        case 'u': case 'o': case 'x': case 'X': case 'b': case 'B':
            if (size == 8) { out[n++] = ap[0] | (uint64_t)ap[1] << 32; ap += 2; } else out[n++] = *ap++;
            break;
        case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': case 'a': case 'A':
            out[n++] = ap[0] | (uint64_t)ap[1] << 32; ap += 2;           /* a double */
            break;
        case 'c': case 'C': out[n++] = *ap++; break;
        default: out[n++] = *ap++; break;                                 /* s S Z p n: a pointer */
        }
    }
    #undef CH
    return n;
}
enum { PF_PRINT = 0, PF_SCAN = 1, PF_WIDE = 2, PF_VALIST = 4 };
static const struct { const char *name; int fmt, flags; } fmts[] = {
    { "printf", 0, 0 }, { "fprintf", 1, 0 }, { "sprintf", 1, 0 }, { "snprintf", 2, 0 }, { "_snprintf", 2, 0 }, { "_scprintf", 0, 0 }, { "wsprintfA", 1, 0 },
    { "_sprintf_p", 2, 0 }, { "_printf_p", 0, 0 }, { "__mingw_printf", 0, 0 }, { "__mingw_sprintf", 1, 0 },
    { "vprintf", 0, PF_VALIST }, { "vfprintf", 1, PF_VALIST }, { "vsprintf", 1, PF_VALIST }, { "vsnprintf", 2, PF_VALIST }, { "_vsnprintf", 2, PF_VALIST },
    { "_vscprintf", 0, PF_VALIST }, { "wvsprintfA", 1, PF_VALIST },
    { "wprintf", 0, PF_WIDE }, { "fwprintf", 1, PF_WIDE }, { "swprintf", 1, PF_WIDE }, { "_swprintf", 1, PF_WIDE }, { "_snwprintf", 2, PF_WIDE },
    { "wsprintfW", 1, PF_WIDE }, { "_scwprintf", 0, PF_WIDE },
    { "vwprintf", 0, PF_WIDE | PF_VALIST }, { "vfwprintf", 1, PF_WIDE | PF_VALIST }, { "vswprintf", 1, PF_WIDE | PF_VALIST }, { "_vswprintf", 1, PF_WIDE | PF_VALIST },
    { "_vsnwprintf", 2, PF_WIDE | PF_VALIST }, { "wvsprintfW", 1, PF_WIDE | PF_VALIST }, { "_vscwprintf", 0, PF_WIDE | PF_VALIST },
    { "scanf", 0, PF_SCAN }, { "fscanf", 1, PF_SCAN }, { "sscanf", 1, PF_SCAN }, { "wscanf", 0, PF_SCAN | PF_WIDE }, { "fwscanf", 1, PF_SCAN | PF_WIDE },
    { "swscanf", 1, PF_SCAN | PF_WIDE }, { "vsscanf", 1, PF_SCAN | PF_VALIST }, { "vfscanf", 1, PF_SCAN | PF_VALIST }, { "vscanf", 0, PF_SCAN | PF_VALIST },
    { "vswscanf", 1, PF_SCAN | PF_WIDE | PF_VALIST },
};
static uint64_t t_format(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    int fi = fmts[f->aux].fmt, fl = fmts[f->aux].flags;
    r->pop = !strncmp(fmts[f->aux].name, "wvsprintf", 9) ? 12 : 0;   /* cdecl, except user32's wvsprintf (stdcall) */
    uint64_t v[80]; int n = 0;
    for (int i = 0; i <= fi; i++) v[n++] = wptr(a[i]);
    const void *fmt = PTR(fi);
    const uint32_t *ap = (fl & PF_VALIST) ? (const uint32_t *)(uintptr_t)a[fi + 1] : a + fi + 1;
    uint64_t va[64];
    int k = marshal(fmt, fl & PF_WIDE, fl & PF_SCAN, ap, va, 64);
    if (fl & PF_VALIST) v[n++] = (uintptr_t)va;
    else for (int i = 0; i < k; i++) v[n++] = va[i];
    while (n < 4) v[n++] = 0;
    double x;
    return wow_call64(f->fn, v, n, 0, &x);
}

/* UCRT's printf entry points: options is 64-bit, then the output, format, locale and a
 * 32-bit va_list pointer whose arguments are widened to 8-byte slots */
static uint64_t t_stdio_common(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    r->pop = 0;                                                    /* cdecl */
    uint64_t v[8]; int n = 0;
    v[n++] = (uint64_t)a[0] | ((uint64_t)a[1] << 32);
    uint64_t va[64];
    const char *fmt;
    if (f->aux) {                                                  /* __stdio_common_vfprintf(options, FILE*, fmt, locale, ap) */
        fmt = (const char *)PTR(3);
        marshal(fmt, false, false, (const uint32_t *)(uintptr_t)a[5], va, 64);
        v[n++] = wptr(a[2]); v[n++] = wptr(a[3]); v[n++] = wptr(a[4]);
    } else {                                                       /* __stdio_common_vsprintf(options, buf, count, fmt, locale, ap) */
        fmt = (const char *)PTR(4);
        marshal(fmt, false, false, (const uint32_t *)(uintptr_t)a[6], va, 64);
        v[n++] = wptr(a[2]); v[n++] = wptr(a[3]); v[n++] = wptr(a[4]); v[n++] = wptr(a[5]);
    }
    v[n++] = (uintptr_t)va;
    double x;
    return wow_call64(f->fn, v, n, 0, &x);
}

/* user32: classes, messages, painting */
typedef struct { UINT style; uintptr_t proc; int ce, we; uintptr_t inst, icon, cursor, bg, menu, name; } wc64_t;
typedef struct { UINT size, style; uintptr_t proc; int ce, we; uintptr_t inst, icon, cursor, bg, menu, name, sm; } wcx64_t;
static void wc_in(const uint8_t *s, wc64_t *d) { *d = (wc64_t){ get32(s, 0), get32(s, 4), (int)get32(s, 8), (int)get32(s, 12), get32(s, 16), get32(s, 20), get32(s, 24), get32(s, 28), get32(s, 32), get32(s, 36) }; d->proc = (uintptr_t)wow_unwrap_stub((void *)d->proc); }
static void wcx_in(const uint8_t *s, wcx64_t *d) { *d = (wcx64_t){ sizeof(wcx64_t), get32(s, 4), get32(s, 8), (int)get32(s, 12), (int)get32(s, 16), get32(s, 20), get32(s, 24), get32(s, 28), get32(s, 32), get32(s, 36), get32(s, 40), get32(s, 44) }; d->proc = (uintptr_t)wow_unwrap_stub((void *)d->proc); }
static uint64_t t_RegisterClass(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(1); const uint8_t *s = PTR(0);
    if (!s) return 0;
    if (f->aux) { wcx64_t w; wcx_in(s, &w); return CALL(ATOM (WINAPI *)(const void *), &w); }
    wc64_t w; wc_in(s, &w); return CALL(ATOM (WINAPI *)(const void *), &w);
}
static uint64_t t_GetClassInfo(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(3); uint8_t *d = PTR(2);
    if (!d) return 0;
    if (f->aux) {
        wcx64_t w = { sizeof w };
        BOOL ok = CALL(BOOL (WINAPI *)(uintptr_t, const void *, void *), wptr(ARG(0)), PTR(1), &w);
        if (ok) { put32(d, 4, w.style); put32(d, 8, (uint32_t)wow_export_wndproc((void *)(uintptr_t)w.proc)); put32(d, 12, w.ce); put32(d, 16, w.we); put32(d, 20, w.inst); put32(d, 24, w.icon); put32(d, 28, w.cursor); put32(d, 32, w.bg); put32(d, 36, w.menu); put32(d, 40, w.name); put32(d, 44, w.sm); }
        return ok;
    }
    wc64_t w = { 0 };
    BOOL ok = CALL(BOOL (WINAPI *)(uintptr_t, const void *, void *), wptr(ARG(0)), PTR(1), &w);
    if (ok) { put32(d, 0, w.style); put32(d, 4, (uint32_t)wow_export_wndproc((void *)(uintptr_t)w.proc)); put32(d, 8, w.ce); put32(d, 12, w.we); put32(d, 16, w.inst); put32(d, 20, w.icon); put32(d, 24, w.cursor); put32(d, 28, w.bg); put32(d, 32, w.menu); put32(d, 36, w.name); }
    return ok;
}
static void msg_out(const MSG32 *m, uint8_t *d) { put32(d, 0, m->hwnd); put32(d, 4, m->message); put32(d, 8, m->wParam); put32(d, 12, m->lParam); put32(d, 16, m->time); put32(d, 20, m->ptx); put32(d, 24, m->pty); }
static void msg_in(const uint8_t *s, MSG32 *m) { m->hwnd = wptr(get32(s, 0)); m->message = get32(s, 4); m->wParam = get32(s, 8); m->lParam = (LPARAM)(int32_t)get32(s, 12); m->time = get32(s, 16); m->ptx = get32(s, 20); m->pty = get32(s, 24); }
/* aux: arguments, and where the MSG is: GetMessage / PeekMessage write it, the others read it */
static uint64_t t_MsgOut(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    int n = f->aux; POP(n);
    MSG32 m; memset(&m, 0, sizeof m);
    uint64_t v[6]; v[0] = (uintptr_t)&m; for (int i = 1; i < n; i++) v[i] = wptr(ARG(i));
    for (int i = n; i < 4; i++) v[i] = 0;
    double x;
    uint64_t res = wow_call64(f->fn, v, MAX(n, 4), 0, &x);
    if (PTR(0) && (n == 4 || (uint32_t)res)) msg_out(&m, PTR(0));
    return res;
}
static uint64_t t_MsgIn(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    int at = f->aux & 15, n = f->aux >> 4; POP(n);
    MSG32 m; memset(&m, 0, sizeof m);
    if (PTR(at)) msg_in(PTR(at), &m);
    uint64_t v[6];
    for (int i = 0; i < n; i++) v[i] = i == at ? (PTR(at) ? (uintptr_t)&m : 0) : wptr(ARG(i));
    for (int i = n; i < 4; i++) v[i] = 0;
    double x;
    return wow_call64(f->fn, v, MAX(n, 4), 0, &x);
}
typedef struct { uint32_t size, mask; uintptr_t hwnd; const void *verb, *file, *params, *dir; int32_t show; uintptr_t inst; void *idl; const void *cls; void *key; uint32_t hotkey, pad; uintptr_t icon, proc_; } sei64_t;
static uint64_t t_ShellExecuteEx(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(1); const uint8_t *s = PTR(0);
    if (!s) return 0;
    sei64_t q; memset(&q, 0, sizeof q);
    q.size = get32(s, 0); q.mask = get32(s, 4); q.hwnd = wptr(get32(s, 8));
    q.verb = (const void *)wptr(get32(s, 12)); q.file = (const void *)wptr(get32(s, 16));
    q.params = (const void *)wptr(get32(s, 20)); q.dir = (const void *)wptr(get32(s, 24));
    q.show = (int32_t)get32(s, 28); q.inst = wptr(get32(s, 32));
    q.idl = (void *)wptr(get32(s, 36)); q.cls = (const void *)wptr(get32(s, 40));
    q.key = (void *)wptr(get32(s, 44)); q.hotkey = get32(s, 48);
    q.icon = wptr(get32(s, 52)); q.proc_ = wptr(get32(s, 56));
    uint64_t res = CALL(BOOL (WINAPI *)(void *), &q);
    put32((uint8_t *)s, 32, (uint32_t)q.inst);
    if (q.mask & 0x40) put32((uint8_t *)s, 56, (uint32_t)q.proc_);
    return (uint32_t)res;
}
typedef struct { uintptr_t hdc; BOOL erase; int32_t rc[4]; BOOL restore, inc; uint8_t res[32]; } ps64_t;
static uint64_t t_BeginPaint(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(2); uint8_t *d = PTR(1);
    ps64_t ps; memset(&ps, 0, sizeof ps);
    uintptr_t dc = CALL(uintptr_t (WINAPI *)(uintptr_t, void *), wptr(ARG(0)), &ps);
    if (d) { memset(d, 0, 64); put32(d, 0, ps.hdc); put32(d, 4, ps.erase); memcpy(d + 8, ps.rc, 16); put32(d, 24, ps.restore); put32(d, 28, ps.inc); }
    return dc;
}
static uint64_t t_EndPaint(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(2); const uint8_t *s = PTR(1);
    ps64_t ps; memset(&ps, 0, sizeof ps);
    if (s) { ps.hdc = get32(s, 0); ps.erase = get32(s, 4); memcpy(ps.rc, s + 8, 16); }
    return CALL(BOOL (WINAPI *)(uintptr_t, const void *), wptr(ARG(0)), &ps);
}
static uint64_t t_TrackMouseEvent(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(1); const uint8_t *s = PTR(0);
    struct { DWORD size, flags; uintptr_t hwnd; DWORD hover; } t = { 24, s ? get32(s, 4) : 0, s ? get32(s, 8) : 0, s ? get32(s, 12) : 0 };
    return CALL(BOOL (WINAPI *)(void *), &t);
}
/* comdlg32: OPENFILENAME (76 or 88 bytes for 32-bit programs, 152 for 64-bit ones) */
typedef struct {
    DWORD size; uintptr_t owner, inst, filter, cfilter; DWORD ncf, findex; uintptr_t file; DWORD nfile; uintptr_t ftitle; DWORD nftitle;
    uintptr_t idir, title; DWORD flags; WORD foff, fext; uintptr_t defext, cust, hook, tmpl, r1; DWORD r2, flagsex;
} ofn64_t;
static uint64_t t_FileDialog(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(1); uint8_t *s = PTR(0);
    if (!s) return 0;
    ofn64_t o = { sizeof o, get32(s, 4), get32(s, 8), get32(s, 12), get32(s, 16), get32(s, 20), get32(s, 24), get32(s, 28), get32(s, 32), get32(s, 36), get32(s, 40),
                  get32(s, 44), get32(s, 48), get32(s, 52), 0, 0, get32(s, 60), get32(s, 64), get32(s, 68), get32(s, 72), 0, 0, 0 };
    BOOL ok = CALL(BOOL (WINAPI *)(void *), &o);
    put32(s, 24, o.findex); put32(s, 52, o.flags); put16(s, 56, o.foff); put16(s, 58, o.fext);
    return ok;
}

/* SendMessage to the built-in common controls: the item structures a 32-bit program passes
 * (LVITEM, LVCOLUMN, TCITEM, TBBUTTON, TVITEM, TVINSERTSTRUCT) in their 64-bit layout, and
 * what the control filled in copied back */
typedef struct { UINT mask; int item, sub; UINT state, smask; uintptr_t text; int cch, image; intptr_t lp; } lvi64_t;
typedef struct { UINT mask; int fmt, cx; uintptr_t text; int cch, sub, image, order; } lvc64_t;
typedef struct { UINT mask; DWORD state, smask; uintptr_t text; int cch, image; intptr_t lp; } tci64_t;
typedef struct { int bmp, id; uint8_t state, style, pad[6]; uintptr_t data; intptr_t str; } tbb64_t;
typedef struct { UINT mask; uintptr_t item; UINT state, smask; uintptr_t text; int cch, image, simage, children; intptr_t lp; } tvi64_t;
typedef struct { uintptr_t parent, after; tvi64_t item; } tvins64_t;
static int32_t S32(const uint8_t *b, int o) { return (int32_t)get32(b, o); }
static void tvi_in(const uint8_t *s, tvi64_t *d) { *d = (tvi64_t){ get32(s, 0), wptr(get32(s, 4)), get32(s, 8), get32(s, 12), get32(s, 16), S32(s, 20), S32(s, 24), S32(s, 28), S32(s, 32), S32(s, 36) }; }
static void tvi_out(const tvi64_t *s, uint8_t *d) { put32(d, 0, s->mask); put32(d, 4, s->item); put32(d, 8, s->state); put32(d, 12, s->smask); put32(d, 16, s->text); put32(d, 20, s->cch); put32(d, 24, s->image); put32(d, 28, s->simage); put32(d, 32, s->children); put32(d, 36, (uint32_t)s->lp); }
static uint64_t send_translated(const void *fn, uint64_t *v, int nargs, int mi) {
    UINT m = (UINT)v[mi]; uint8_t *s = (uint8_t *)(uintptr_t)(uint32_t)v[mi + 2];
    union { lvi64_t lvi; lvc64_t lvc; tci64_t tci; tvi64_t tvi; tvins64_t tvins; tbb64_t tbb[64]; } u;
    int kind = 0, n = 0; double x;
    if (s) switch (m) {
    case 0x1005: case 0x104B: case 0x1006: case 0x104C: case 0x1007: case 0x104D: case 0x102E: case 0x1074: case 0x102D: case 0x1073: case 0x102B: case 0x102C:
        u.lvi = (lvi64_t){ get32(s, 0), S32(s, 4), S32(s, 8), get32(s, 12), get32(s, 16), get32(s, 20), S32(s, 24), S32(s, 28), S32(s, 32) }; kind = 1; break;
    case 0x1019: case 0x105F: case 0x101A: case 0x1060: case 0x101B: case 0x1061:
        u.lvc = (lvc64_t){ get32(s, 0), S32(s, 4), S32(s, 8), get32(s, 12), S32(s, 16), S32(s, 20), S32(s, 24), S32(s, 28) }; kind = 2; break;
    case 0x1305: case 0x133C: case 0x1306: case 0x133D: case 0x1307: case 0x133E:
        u.tci = (tci64_t){ get32(s, 0), get32(s, 4), get32(s, 8), get32(s, 12), S32(s, 16), S32(s, 20), S32(s, 24) }; kind = 3; break;
    case 0x110C: case 0x113E: case 0x110D: case 0x113F: tvi_in(s, &u.tvi); kind = 4; break;
    case 0x1100: case 0x1132: u.tvins.parent = wptr(get32(s, 0)); u.tvins.after = wptr(get32(s, 4)); tvi_in(s + 8, &u.tvins.item); kind = 5; break;
    case 0x414: case 0x444: case 0x415: case 0x443: case 0x417:
        n = (m == 0x414 || m == 0x444) ? (int)MIN((uint32_t)v[mi + 1], 64u) : 1;
        for (int i = 0; i < n; i++) { const uint8_t *b = s + i * 20; u.tbb[i] = (tbb64_t){ S32(b, 0), S32(b, 4), b[8], b[9], { 0 }, get32(b, 12), S32(b, 16) }; }
        kind = 6; break;
    }
    if (m == 0x41E) v[mi + 1] = sizeof(tbb64_t);                  /* TB_BUTTONSTRUCTSIZE: ours */
    if (kind) v[mi + 2] = (uintptr_t)&u;
    uint64_t res = wow_call64(fn, v, MAX(nargs, 4), 0, &x);
    switch (kind) {
    case 1: put32(s, 0, u.lvi.mask); put32(s, 12, u.lvi.state); put32(s, 20, u.lvi.text); put32(s, 28, u.lvi.image); put32(s, 32, (uint32_t)u.lvi.lp); break;
    case 2: put32(s, 4, u.lvc.fmt); put32(s, 8, u.lvc.cx); put32(s, 12, u.lvc.text); put32(s, 24, u.lvc.image); put32(s, 28, u.lvc.order); break;
    case 3: put32(s, 4, u.tci.state); put32(s, 12, u.tci.text); put32(s, 20, u.tci.image); put32(s, 24, (uint32_t)u.tci.lp); break;
    case 4: tvi_out(&u.tvi, s); break;
    case 6: if (m == 0x417) { uint8_t *b = s; put32(b, 0, u.tbb[0].bmp); put32(b, 4, u.tbb[0].id); b[8] = u.tbb[0].state; b[9] = u.tbb[0].style; put32(b, 12, u.tbb[0].data); put32(b, 16, (uint32_t)u.tbb[0].str); } break;
    }
    return res;
}
/* SendMessage(h, m, w, l) and SendDlgItemMessage(h, id, m, w, l) */
static uint64_t t_SendMessage(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    int n = f->aux ? 5 : 4, mi = f->aux ? 2 : 1;
    POP(n);
    uint64_t v[6];
    v[0] = wptr(ARG(0));
    for (int i = 1; i < n; i++) v[i] = i == n - 1 ? (uint64_t)(int64_t)(int32_t)ARG(i) : (uint64_t)ARG(i);   /* LPARAM is signed */
    return send_translated(f->fn, v, n, mi);
}

/* ---------------------------------------------------------------- COM: Direct3D, DXGI, DirectInput, DirectSound
 * Their objects are the same for 32-bit programs; only the method table differs: a table of
 * 32-bit stubs (wow_vtable), so 'this' and the other arguments are converted like any call.
 * These methods take or fill structures with pointer-sized fields. */
static uint64_t t_unimplemented(wow_fn_t *f, uint32_t *a, wow_ret_t *r);
static void put64(uint8_t *b, int o, uint64_t v) { memcpy(b + o, &v, 8); }
static uint64_t call_v(wow_fn_t *f, uint64_t *v, int n) { double x; while (n < 4) v[n++] = 0; return wow_call64(f->fn, v, n, 0, &x); }
static void out_obj(uint32_t at, uint64_t v) { if (at) *(uint32_t *)(uintptr_t)at = (uint32_t)v; }
/* D3DPRESENT_PARAMETERS: Direct3D 9 (aux 9: hwnd at 28 of 56 bytes, 32 of 64) or 8 (24 of 52, 24 of 56) */
static void pp_in(int aux, const uint8_t *s, uint8_t *d) {
    memset(d, 0, 64);
    if (!s) return;
    int at = aux == 9 ? 28 : 24, at64 = aux == 9 ? 32 : 24;
    memcpy(d, s, at); put64(d, at64, wptr(get32(s, at))); memcpy(d + at64 + 8, s + at + 4, 24);
}
static void pp_out(int aux, const uint8_t *s, uint8_t *d) {
    if (!d) return;
    int at = aux == 9 ? 28 : 24, at64 = aux == 9 ? 32 : 24;
    memcpy(d, s, at); memcpy(d + at + 4, s + at64 + 8, 24);
}
static uint64_t m_CreateDevice(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(7); uint8_t pp[64]; uint64_t o = 0;
    pp_in(f->aux, PTR(5), pp);
    uint64_t v[8] = { wptr(ARG(0)), ARG(1), ARG(2), wptr(ARG(3)), ARG(4), PTR(5) ? (uintptr_t)pp : 0, PTR(6) ? (uintptr_t)&o : 0 };
    uint64_t res = call_v(f, v, 7);
    pp_out(f->aux, pp, PTR(5)); out_obj(ARG(6), o);
    return res;
}
static uint64_t m_Reset(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(2); uint8_t pp[64];
    pp_in(f->aux, PTR(1), pp);
    uint64_t v[4] = { wptr(ARG(0)), PTR(1) ? (uintptr_t)pp : 0 };
    uint64_t res = call_v(f, v, 2);
    pp_out(f->aux, pp, PTR(1));
    return res;
}
/* D3DLOCKED_RECT { Pitch, pBits }: a texture's LockRect(level, lr, rect, flags) (aux 0) or a surface's (lr, rect, flags) */
static uint64_t m_LockRect(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    int li = f->aux ? 1 : 2, n = f->aux ? 4 : 5;
    POP(n);
    struct { int32_t pitch; uintptr_t bits; } lr = { 0, 0 };
    uint64_t v[6]; for (int i = 0; i < n; i++) v[i] = wptr(ARG(i));
    v[li] = PTR(li) ? (uintptr_t)&lr : 0;
    uint64_t res = call_v(f, v, n);
    if (PTR(li)) { put32(PTR(li), 0, lr.pitch); put32(PTR(li), 4, (uint32_t)lr.bits); }
    return res;
}
/* D3D10_SUBRESOURCE_DATA { pSysMem, SysMemPitch, SysMemSlicePitch }: 12 bytes, 16 for 64-bit */
static void *subres_in(const uint8_t *s, uint32_t n) {
    if (!s || !n) return NULL;
    uint8_t *d = kzalloc(n * 16);
    for (uint32_t i = 0; d && i < n; i++) { put64(d, i * 16, get32(s, i * 12)); put32(d, i * 16 + 8, get32(s, i * 12 + 4)); put32(d, i * 16 + 12, get32(s, i * 12 + 8)); }
    return d;
}
static uint64_t m_CreateBuffer10(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(4); uint64_t o = 0;
    void *init = subres_in(PTR(2), 1);
    uint64_t v[4] = { wptr(ARG(0)), ARG(1), (uintptr_t)init, PTR(3) ? (uintptr_t)&o : 0 };
    uint64_t res = call_v(f, v, 4);
    kfree(init); out_obj(ARG(3), o);
    return res;
}
static uint64_t m_CreateTexture2D10(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(4); uint64_t o = 0;
    const uint8_t *td = PTR(1);
    uint32_t mips = td ? get32(td, 8) : 1, arr = td ? MAX(get32(td, 12), 1u) : 1;
    if (!mips && td) { uint32_t s = MAX(get32(td, 0), get32(td, 4)); mips = 1; while (s > 1) { s >>= 1; mips++; } }
    void *init = subres_in(PTR(2), MIN(MAX(mips, 1u) * arr, 1024u));
    uint64_t v[4] = { wptr(ARG(0)), ARG(1), (uintptr_t)init, PTR(3) ? (uintptr_t)&o : 0 };
    uint64_t res = call_v(f, v, 4);
    kfree(init); out_obj(ARG(3), o);
    return res;
}
/* D3D10_INPUT_ELEMENT_DESC: SemanticName, then six UINTs: 28 bytes, 32 for 64-bit */
static uint64_t m_CreateInputLayout10(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(6); uint64_t o = 0;
    uint32_t n = MIN(ARG(2), 64u); const uint8_t *s = PTR(1);
    uint8_t *el = kzalloc(MAX(n, 1u) * 32);
    for (uint32_t i = 0; el && s && i < n; i++) { put64(el, i * 32, get32(s, i * 28)); memcpy(el + i * 32 + 8, s + i * 28 + 4, 24); }
    uint64_t v[6] = { wptr(ARG(0)), s ? (uintptr_t)el : 0, ARG(2), ARG(3), ARG(4), PTR(5) ? (uintptr_t)&o : 0 };
    uint64_t res = call_v(f, v, 6);
    kfree(el); out_obj(ARG(5), o);
    return res;
}
/* D3D10_MAPPED_TEXTURE2D { pData, RowPitch } */
static uint64_t m_Map2D(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(5);
    struct { uintptr_t data; uint32_t pitch; } m = { 0, 0 };
    uint64_t v[5] = { wptr(ARG(0)), ARG(1), ARG(2), ARG(3), PTR(4) ? (uintptr_t)&m : 0 };
    uint64_t res = call_v(f, v, 5);
    if (PTR(4)) { put32(PTR(4), 0, (uint32_t)m.data); put32(PTR(4), 4, m.pitch); }
    return res;
}
/* D3D11: D3D11_BUFFER_DESC, D3D11_TEXTURE2D_DESC and D3D11_INPUT_ELEMENT_DESC need the same
 * D3D10 translations (the D3D11_*_DESC types are all 32-bit fields). The context's Map uses
 * D3D11_MAPPED_SUBRESOURCE { pData, RowPitch, DepthPitch } (12 bytes, 16 for 64-bit). */
static uint64_t m_Map11(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(6);
    struct { uintptr_t data; uint32_t row, depth; } m = { 0, 0, 0 };
    uint64_t v[6] = { wptr(ARG(0)), wptr(ARG(1)), ARG(2), ARG(3), ARG(4), PTR(5) ? (uintptr_t)&m : 0 };
    uint64_t res = call_v(f, v, 6);
    if (PTR(5)) { put32(PTR(5), 0, (uint32_t)m.data); put32(PTR(5), 4, m.row); put32(PTR(5), 8, m.depth); }
    return res;
}
/* getters that fill an array of interface pointers (four arguments after this) */
static uint64_t m_GetObjArray11(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(4);
    uint32_t n = MIN(ARG(2), 16u);
    uint64_t objs[16] = { 0 };
    uint64_t v[4] = { wptr(ARG(0)), ARG(1), ARG(2), PTR(3) ? (uintptr_t)objs : 0 };
    uint64_t res = call_v(f, v, 4);
    if (PTR(3)) { uint32_t *out = PTR(3); for (uint32_t i = 0; i < n; i++) out[i] = (uint32_t)objs[i]; }
    return res;
}
static uint64_t m_GetRenderTargets11(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(4);
    uint32_t n = MIN(ARG(1), 8u);
    uint64_t objs[8] = { 0 }, ds = 0;
    uint64_t v[4] = { wptr(ARG(0)), ARG(1), PTR(2) ? (uintptr_t)objs : 0, PTR(3) ? (uintptr_t)&ds : 0 };
    uint64_t res = call_v(f, v, 4);
    if (PTR(2)) { uint32_t *out = PTR(2); for (uint32_t i = 0; i < n; i++) out[i] = (uint32_t)objs[i]; }
    if (PTR(3)) out_obj(ARG(3), ds);
    return res;
}
static uint64_t m_GetVertexBuffers11(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(6);
    uint32_t n = MIN(ARG(2), 8u);
    uint64_t objs[8] = { 0 };
    uint64_t v[6] = { wptr(ARG(0)), ARG(1), ARG(2), PTR(3) ? (uintptr_t)objs : 0, wptr(ARG(4)), wptr(ARG(5)) };
    uint64_t res = call_v(f, v, 6);
    if (PTR(3)) { uint32_t *out = PTR(3); for (uint32_t i = 0; i < n; i++) out[i] = (uint32_t)objs[i]; }
    return res;
}
/* DXGI_SWAP_CHAIN_DESC: OutputWindow at 44 of 60 bytes, 48 of 72 for 64-bit */
static void swd_in(const uint8_t *s, uint8_t *d) { memset(d, 0, 72); if (!s) return; memcpy(d, s, 44); put64(d, 48, wptr(get32(s, 44))); memcpy(d + 56, s + 48, 12); }
static void swd_out(const uint8_t *s, uint8_t *d) { if (!d) return; memcpy(d, s, 44); put32(d, 44, (uint32_t)*(const uint64_t *)(s + 48)); memcpy(d + 48, s + 56, 12); }
static uint64_t m_SwapGetDesc(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(2); uint8_t d[72] = { 0 };
    uint64_t v[4] = { wptr(ARG(0)), PTR(1) ? (uintptr_t)d : 0 };
    uint64_t res = call_v(f, v, 2);
    swd_out(d, PTR(1));
    return res;
}
static uint64_t m_CreateSwapChain(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(4); uint8_t d[72]; uint64_t o = 0;
    swd_in(PTR(2), d);
    uint64_t v[4] = { wptr(ARG(0)), wptr(ARG(1)), PTR(2) ? (uintptr_t)d : 0, PTR(3) ? (uintptr_t)&o : 0 };
    uint64_t res = call_v(f, v, 4);
    out_obj(ARG(3), o);
    return res;
}
static uint64_t t_D3D11CreateDeviceAndSwapChain(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(12); uint8_t d[72]; uint64_t sw = 0, dev = 0, ctx = 0; uint32_t fl = 0;
    swd_in(PTR(7), d);
    uint64_t v[12] = { wptr(ARG(0)), ARG(1), wptr(ARG(2)), ARG(3), wptr(ARG(4)), ARG(5), ARG(6),
        PTR(7) ? (uintptr_t)d : 0, PTR(8) ? (uintptr_t)&sw : 0, PTR(9) ? (uintptr_t)&dev : 0,
        PTR(10) ? (uintptr_t)&fl : 0, PTR(11) ? (uintptr_t)&ctx : 0 };
    uint64_t res = call_v(f, v, 12);
    out_obj(ARG(8), sw); out_obj(ARG(9), dev); out_obj(ARG(11), ctx);
    if (PTR(10)) put32(PTR(10), 0, fl);
    return res;
}
static uint64_t t_D3D10CreateDeviceAndSwapChain(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(8); uint8_t d[72]; uint64_t sw = 0, dev = 0;
    swd_in(PTR(5), d);
    uint64_t v[8] = { wptr(ARG(0)), ARG(1), wptr(ARG(2)), ARG(3), ARG(4), PTR(5) ? (uintptr_t)d : 0, PTR(6) ? (uintptr_t)&sw : 0, PTR(7) ? (uintptr_t)&dev : 0 };
    uint64_t res = call_v(f, v, 8);
    out_obj(ARG(6), sw); out_obj(ARG(7), dev);
    return res;
}
/* DIDATAFORMAT and its DIOBJECTDATAFORMATs (pguid first): 24 + 16 per object, 32 + 24 for 64-bit */
static uint64_t m_SetDataFormat(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(2);
    const uint8_t *s = PTR(1);
    if (!s) { uint64_t v[4] = { wptr(ARG(0)), 0 }; return call_v(f, v, 2); }
    uint32_t osz = MAX(get32(s, 4), 16u), n = MIN(get32(s, 16), 300u);
    const uint8_t *objs = (const uint8_t *)(uintptr_t)get32(s, 20);
    uint8_t *d = kzalloc(32 + n * 24);
    if (!d) return 0x8007000E;
    put32(d, 0, 32); put32(d, 4, 24); put32(d, 8, get32(s, 8)); put32(d, 12, get32(s, 12)); put32(d, 16, n); put64(d, 24, objs ? (uintptr_t)(d + 32) : 0);
    for (uint32_t i = 0; objs && i < n; i++) {
        const uint8_t *o = objs + i * osz; uint8_t *e = d + 32 + i * 24;
        put64(e, 0, get32(o, 0)); put32(e, 8, get32(o, 4)); put32(e, 12, get32(o, 8)); put32(e, 16, get32(o, 12));
    }
    uint64_t v[4] = { wptr(ARG(0)), (uintptr_t)d };
    uint64_t res = call_v(f, v, 2);
    kfree(d);
    return res;
}
/* DSBUFFERDESC: lpwfxFormat at 16, then guid3DAlgorithm: 36 bytes, 40 for 64-bit */
static uint64_t m_CreateSoundBuffer(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(4); uint8_t d[40] = { 0 }; uint64_t o = 0;
    const uint8_t *s = PTR(1);
    if (s) { memcpy(d, s, 16); put32(d, 0, 40); put64(d, 16, get32(s, 16)); if (get32(s, 0) >= 36) memcpy(d + 24, s + 20, 16); }
    uint64_t v[4] = { wptr(ARG(0)), s ? (uintptr_t)d : 0, PTR(2) ? (uintptr_t)&o : 0, wptr(ARG(3)) };
    uint64_t res = call_v(f, v, 4);
    out_obj(ARG(2), o);
    return res;
}
/* DSBPOSITIONNOTIFY { dwOffset, hEventNotify }: 8 bytes, 16 for 64-bit */
static uint64_t m_SetNotify(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(3);
    uint32_t n = MIN(ARG(1), 64u); const uint8_t *s = PTR(2);
    uint8_t d[64 * 16];
    for (uint32_t i = 0; s && i < n; i++) { put32(d, i * 16, get32(s, i * 8)); put32(d, i * 16 + 4, 0); put64(d, i * 16 + 8, wptr(get32(s, i * 8 + 4))); }
    uint64_t v[4] = { wptr(ARG(0)), ARG(1), s ? (uintptr_t)d : 0 };
    return call_v(f, v, 3);
}
#define ARR(ci, ai, n) ((ci) | (ai) << 4 | (n) << 8)
static const struct { const char *name; wow_custom_t fn; int aux; } mcustoms[] = {
    { "IDirect3D9::CreateDevice", m_CreateDevice, 9 }, { "IDirect3D8::CreateDevice", m_CreateDevice, 8 },
    { "IDirect3DDevice9::Reset", m_Reset, 9 }, { "IDirect3DDevice8::Reset", m_Reset, 8 },
    { "IDirect3DTexture9::LockRect", m_LockRect, 0 }, { "IDirect3DTexture8::LockRect", m_LockRect, 0 },
    { "IDirect3DSurface9::LockRect", m_LockRect, 1 }, { "IDirect3DSurface8::LockRect", m_LockRect, 1 },
    { "ID3D10Device::CreateBuffer", m_CreateBuffer10, 0 }, { "ID3D10Device::CreateTexture2D", m_CreateTexture2D10, 0 },
    { "ID3D10Device::CreateInputLayout", m_CreateInputLayout10, 0 }, { "ID3D10Texture2D::Map", m_Map2D, 0 },
    { "IDXGISwapChain::GetDesc", m_SwapGetDesc, 0 }, { "IDXGIFactory::CreateSwapChain", m_CreateSwapChain, 0 },
    { "ID3D10Device::IASetVertexBuffers", t_HandleArray, ARR(2, 3, 6) }, { "ID3D10Device::SOSetTargets", t_HandleArray, ARR(1, 2, 4) },
    { "ID3D10Device::OMSetRenderTargets", t_HandleArray, ARR(1, 2, 4) },
    { "ID3D10Device::VSSetConstantBuffers", t_HandleArray, ARR(2, 3, 4) }, { "ID3D10Device::PSSetConstantBuffers", t_HandleArray, ARR(2, 3, 4) },
    { "ID3D10Device::GSSetConstantBuffers", t_HandleArray, ARR(2, 3, 4) }, { "ID3D10Device::VSSetShaderResources", t_HandleArray, ARR(2, 3, 4) },
    { "ID3D10Device::PSSetShaderResources", t_HandleArray, ARR(2, 3, 4) }, { "ID3D10Device::GSSetShaderResources", t_HandleArray, ARR(2, 3, 4) },
    { "ID3D10Device::VSSetSamplers", t_HandleArray, ARR(2, 3, 4) }, { "ID3D10Device::PSSetSamplers", t_HandleArray, ARR(2, 3, 4) },
    { "ID3D10Device::GSSetSamplers", t_HandleArray, ARR(2, 3, 4) },
    { "ID3D11Device::CreateBuffer", m_CreateBuffer10, 0 }, { "ID3D11Device::CreateTexture2D", m_CreateTexture2D10, 0 },
    { "ID3D11Device::CreateInputLayout", m_CreateInputLayout10, 0 },
    { "ID3D11DeviceContext::Map", m_Map11, 0 },
    { "ID3D11DeviceContext::VSSetConstantBuffers", t_HandleArray, ARR(2, 3, 4) },
    { "ID3D11DeviceContext::PSSetConstantBuffers", t_HandleArray, ARR(2, 3, 4) },
    { "ID3D11DeviceContext::GSSetConstantBuffers", t_HandleArray, ARR(2, 3, 4) },
    { "ID3D11DeviceContext::PSSetShaderResources", t_HandleArray, ARR(2, 3, 4) },
    { "ID3D11DeviceContext::VSSetShaderResources", t_HandleArray, ARR(2, 3, 4) },
    { "ID3D11DeviceContext::GSSetShaderResources", t_HandleArray, ARR(2, 3, 4) },
    { "ID3D11DeviceContext::PSSetSamplers", t_HandleArray, ARR(2, 3, 4) },
    { "ID3D11DeviceContext::VSSetSamplers", t_HandleArray, ARR(2, 3, 4) },
    { "ID3D11DeviceContext::GSSetSamplers", t_HandleArray, ARR(2, 3, 4) },
    { "ID3D11DeviceContext::IASetVertexBuffers", t_HandleArray, ARR(2, 3, 6) },
    { "ID3D11DeviceContext::OMSetRenderTargets", t_HandleArray, ARR(1, 2, 4) },
    { "ID3D11DeviceContext::VSGetConstantBuffers", m_GetObjArray11, 0 },
    { "ID3D11DeviceContext::PSGetConstantBuffers", m_GetObjArray11, 0 },
    { "ID3D11DeviceContext::PSGetShaderResources", m_GetObjArray11, 0 },
    { "ID3D11DeviceContext::PSGetSamplers", m_GetObjArray11, 0 },
    { "ID3D11DeviceContext::OMGetRenderTargets", m_GetRenderTargets11, 0 },
    { "ID3D11DeviceContext::IAGetVertexBuffers", m_GetVertexBuffers11, 0 },
    { "IDirectInputDevice8A::SetDataFormat", m_SetDataFormat, 0 },
    { "IDirectSound8::CreateSoundBuffer", m_CreateSoundBuffer, 0 }, { "IDirectSoundNotify::SetNotificationPositions", m_SetNotify, 0 },
};
/* a 32-bit method table for a 64-bit one; names[i] is method i's name (for the translators above) */
void **wow_vtable(void *const *vt64, int n, const char *iface, const char *const *names, const int *nargs) {
    static struct { void *const *vt64; uint32_t *vt32; } maps[96]; static int nmaps;
    for (int i = 0; i < nmaps; i++) if (maps[i].vt64 == vt64) return (void **)(uintptr_t)maps[i].vt32;
    uint32_t *t = kzalloc(n * 4);
    if (!t) return NULL;
    for (int i = 0; i < n; i++) {
        if (!vt64[i]) continue;
        const char *mn = names && names[i] ? names[i] : "?";
        char full[96]; snprintf(full, sizeof full, "%s::%s", iface, mn);
        wow_fn_t *f = NULL;
        for (unsigned k = 0; k < ARRAY_LEN(mcustoms) && !f; k++) if (!strcmp(mcustoms[k].name, full)) f = stub_for(vt64[i], NULL, mcustoms[k].fn, mcustoms[k].aux, iface, mn);
        if (!f) {
            const char *sig = sig_of(vt64[i], NULL, NULL);
            if (sig) f = stub_for(vt64[i], sig, NULL, nargs[i] + 1, iface, mn);
            else { klog("wow64: no signature for %s", full); f = stub_for(NULL, "v:", t_unimplemented, 0, iface, mn); }
        }
        t[i] = (uint32_t)(uintptr_t)f;
    }
    if (nmaps < (int)ARRAY_LEN(maps)) { maps[nmaps].vt64 = vt64; maps[nmaps].vt32 = t; nmaps++; }
    return (void **)(uintptr_t)t;
}

/* ---------------------------------------------------------------- binding */
static const struct { const char *name; wow_custom_t fn; int aux; } customs[] = {
    { "D3D10CreateDeviceAndSwapChain", t_D3D10CreateDeviceAndSwapChain, 0 },
    { "D3D11CreateDeviceAndSwapChain", t_D3D11CreateDeviceAndSwapChain, 0 },
    { "__stdio_common_vfprintf", t_stdio_common, 1 }, { "__stdio_common_vsprintf", t_stdio_common, 0 },
    { "GetStartupInfoA", t_GetStartupInfo, 0 }, { "GetStartupInfoW", t_GetStartupInfo, 0 },
    { "GetSystemInfo", t_GetSystemInfo, 0 }, { "GetNativeSystemInfo", t_GetSystemInfo, 1 },
    { "GlobalMemoryStatus", t_GlobalMemoryStatus, 0 }, { "VirtualQuery", t_VirtualQuery, 0 }, { "VirtualQueryEx", t_VirtualQueryEx, 0 },
    { "InitializeCriticalSection", t_InitCS, 1 }, { "InitializeCriticalSectionAndSpinCount", t_InitCS, 2 }, { "InitializeCriticalSectionEx", t_InitCS, 3 },
    { "DeleteCriticalSection", t_DeleteCS, 0 }, { "EnterCriticalSection", t_EnterCS, 0 }, { "LeaveCriticalSection", t_LeaveCS, 0 },
    { "TryEnterCriticalSection", t_TryEnterCS, 0 },
    { "WaitForMultipleObjects", t_HandleArray, 0x0 | (1 << 4) | (4 << 8) }, { "WaitForMultipleObjectsEx", t_HandleArray, 0x0 | (1 << 4) | (5 << 8) },
    { "MsgWaitForMultipleObjects", t_HandleArray, 0x0 | (1 << 4) | (5 << 8) }, { "MsgWaitForMultipleObjectsEx", t_HandleArray, 0x0 | (1 << 4) | (5 << 8) },
    { "WSAWaitForMultipleEvents", t_HandleArray, 0x0 | (1 << 4) | (5 << 8) },
    { "GetProcAddress", t_GetProcAddress, 0 }, { "wglGetProcAddress", t_wglGetProcAddress, 0 }, { "IsWow64Process", t_IsWow64Process, 0 }, { "IsWow64Process2", t_IsWow64Process2, 0 },
    { "GetSystemWow64DirectoryA", t_SysWow64Dir, 0 }, { "GetSystemWow64DirectoryW", t_SysWow64Dir, 1 },
    { "CreateProcessA", t_CreateProcess, 0 }, { "CreateProcessW", t_CreateProcess, 1 }, { "InterlockedCompareExchange64", t_ICX64, 0 },
    { "__getmainargs", t_getmainargs, 0 }, { "__wgetmainargs", t_getmainargs, 1 },
    { "__p___argv", t_p_argv, 0 }, { "__p__environ", t_p_argv, 1 }, { "__p___wargv", t_p_argv, 2 }, { "__p___initenv", t_p_argv, 3 },
    { "__iob_func", t_iob_func, 0 }, { "__acrt_iob_func", t_iob_func, 1 }, { "localeconv", t_localeconv, 0 },
    { "RegisterClassA", t_RegisterClass, 0 }, { "RegisterClassW", t_RegisterClass, 0 }, { "RegisterClassExA", t_RegisterClass, 1 }, { "RegisterClassExW", t_RegisterClass, 1 },
    { "GetClassInfoA", t_GetClassInfo, 0 }, { "GetClassInfoW", t_GetClassInfo, 0 }, { "GetClassInfoExA", t_GetClassInfo, 1 }, { "GetClassInfoExW", t_GetClassInfo, 1 },
    { "GetMessageA", t_MsgOut, 4 }, { "GetMessageW", t_MsgOut, 4 }, { "PeekMessageA", t_MsgOut, 5 }, { "PeekMessageW", t_MsgOut, 5 },
    { "DispatchMessageA", t_MsgIn, 0 | (1 << 4) }, { "DispatchMessageW", t_MsgIn, 0 | (1 << 4) }, { "TranslateMessage", t_MsgIn, 0 | (1 << 4) },
    { "IsDialogMessageA", t_MsgIn, 1 | (2 << 4) }, { "IsDialogMessageW", t_MsgIn, 1 | (2 << 4) }, { "IsDialogMessage", t_MsgIn, 1 | (2 << 4) },
    { "ShellExecuteExA", t_ShellExecuteEx, 0 }, { "ShellExecuteExW", t_ShellExecuteEx, 0 }, { "ShellExecuteEx", t_ShellExecuteEx, 0 },
    { "TranslateAcceleratorA", t_MsgIn, 2 | (3 << 4) }, { "TranslateAcceleratorW", t_MsgIn, 2 | (3 << 4) }, { "TranslateMDISysAccel", t_MsgIn, 1 | (2 << 4) },
    { "SendMessageA", t_SendMessage, 0 }, { "SendMessageW", t_SendMessage, 0 }, { "SendDlgItemMessageA", t_SendMessage, 1 }, { "SendDlgItemMessageW", t_SendMessage, 1 },
    { "BeginPaint", t_BeginPaint, 0 }, { "EndPaint", t_EndPaint, 0 }, { "TrackMouseEvent", t_TrackMouseEvent, 0 }, { "_TrackMouseEvent", t_TrackMouseEvent, 0 },
    { "GetOpenFileNameA", t_FileDialog, 0 }, { "GetOpenFileNameW", t_FileDialog, 0 }, { "GetSaveFileNameA", t_FileDialog, 0 }, { "GetSaveFileNameW", t_FileDialog, 0 },
};
/* the C runtime's names whose 32-bit meaning is its 32-bit variant (time_t and friends) */
static const struct { const char *name, *as; } renames[] = {
    { "time", "_time32" }, { "localtime", "_localtime32" }, { "gmtime", "_gmtime32" }, { "mktime", "_mktime32" }, { "difftime", "_difftime32" },
    { "ctime", "_ctime32" }, { "_ftime", "_ftime32" }, { "localtime_s", "_localtime32_s" }, { "gmtime_s", "_gmtime32_s" },
    { "_stat", "_stat32" }, { "stat", "_stat32" }, { "_wstat", "_wstat32" }, { "_fstat", "_fstat32" }, { "fstat", "_fstat32" },
    { "_findfirst", "_findfirst32" }, { "_findnext", "_findnext32" }, { "_wfindfirst", "_wfindfirst32" }, { "_wfindnext", "_wfindnext32" },
};
static uint64_t t_unimplemented(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    w32_proc_t *p = w32_cur();
    char msg[200];
    snprintf(msg, sizeof msg, "The 32-bit program called %s, which is not implemented by the WRLD Win32 subsystem yet.", f->name);
    klog("wow64: pid %d: unimplemented %s", p ? p->pid : -1, f->name);
    if (p && p->con) con_printf(p->con, "\n\x1b[91m%s\x1b[0m\n", msg);
    else msgbox(p ? path_basename(p->path) : "Win32", msg, MBI_ERROR, MBX_OK, NULL, NULL);
    w32_exit_process(0xC0000139);
    return 0;
}

/* What a 32-bit program gets for dll!name, whose 64-bit implementation is fn64 (NULL if none):
 * the 32-bit runtime helpers, 32-bit copies of the C runtime's data, or a stub. */
uintptr_t wow_bind(w32_proc_t *p, const char *dll, const char *name, void *fn64) {
    if (name) {
        if (!strcmp(name, "_setjmp") || !strcmp(name, "_setjmp3") || !strcmp(name, "setjmp") || !strcmp(name, "_setjmpex")) return (uintptr_t)wow_setjmp32;
        if (!strcmp(name, "longjmp")) return (uintptr_t)wow_longjmp32;
        if (!strcmp(name, "_ftol")) return (uintptr_t)wow_ftol32;
        if (!strcmp(name, "_ftol2") || !strcmp(name, "_ftol2_sse")) return (uintptr_t)wow_ftol2_32;
        if (!strcmp(name, "_allshl")) return (uintptr_t)wow_allshl32;
        if (!strcmp(name, "_aullshr")) return (uintptr_t)wow_aullshr32;
        if (!strcmp(name, "_iob")) return (uintptr_t)iob32;
        if (!strcmp(name, "__p__iob")) { wow_fn_t *f = stub_for(NULL, NULL, t_iob_func, 0, dll, name); return f ? (uintptr_t)f : 0; }
        if (!strcmp(name, "__initenv")) return (uintptr_t)&p->wow_initenv;
        if (!strcmp(name, "_environ")) { p->wow_envp_var = (uint32_t)(uintptr_t)p->wow_envp; return (uintptr_t)&p->wow_envp_var; }
        if (!strcmp(name, "__argv")) { p->wow_argv_var = (uint32_t)(uintptr_t)p->wow_argv; return (uintptr_t)&p->wow_argv_var; }
        if (!strcmp(name, "__wargv")) { p->wow_wargv_var = (uint32_t)(uintptr_t)p->wow_wargv; return (uintptr_t)&p->wow_wargv_var; }
        for (unsigned i = 0; i < ARRAY_LEN(renames); i++)
            if (!strcmp(name, renames[i].name)) { void *x = NULL; if (w32_lookup("msvcrt.dll", renames[i].as, &x)) { fn64 = x; name = renames[i].as; } break; }
    }
    if (fn64 && !in_kernel_text(fn64)) return (uintptr_t)fn64;            /* data (variables the C runtime exports) */
    if (!fn64) { wow_fn_t *f = stub_for(NULL, "v:", t_unimplemented, 0, dll, name); return f ? (uintptr_t)f : 0; }
    if (name) {
        for (unsigned i = 0; i < ARRAY_LEN(customs); i++)
            if (!strcmp(name, customs[i].name)) { wow_fn_t *f = stub_for(fn64, NULL, customs[i].fn, customs[i].aux, dll, name); return f ? (uintptr_t)f : 0; }
        for (unsigned i = 0; i < ARRAY_LEN(fmts); i++)
            if (!strcmp(name, fmts[i].name)) { wow_fn_t *f = stub_for(fn64, NULL, t_format, i, dll, name); return f ? (uintptr_t)f : 0; }
    }
    const char *sig = sig_of(fn64, dll, name);
    if (!sig) { klog("wow64: %s: no signature for %s!%s (it will not run)", path_basename(p->path), dll ? dll : "?", name ? name : "?"); wow_fn_t *f = stub_for(NULL, "v:", t_unimplemented, 0, dll, name); return f ? (uintptr_t)f : 0; }
    if (strchr(sig, 'X')) klog("wow64: %s!%s passes a structure by value (%s): it may not work", dll ? dll : "?", name ? name : "?", sig);
    wow_fn_t *f = stub_for(fn64, sig, NULL, 0, dll, name);
    return f ? (uintptr_t)f : 0;
}
/* GetProcAddress: a 32-bit DLL's export as it is, a built-in function through a stub */
static uint64_t t_GetProcAddress(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(2);
    w32_proc_t *p = w32_cur();
    void *fn = CALL(void *(WINAPI *)(uintptr_t, const char *), wptr(ARG(0)), (const char *)PTR(1));
    if (!fn || w32_mod_at(p, (uintptr_t)fn)) return (uintptr_t)fn;
    const char *dll = k32_kmod_name(ARG(0));
    const char *name = ARG(1) >= 0x10000 ? (const char *)PTR(1) : NULL;
    if (!name) return 0;
    return wow_bind(p, dll ? dll : "kernel32.dll", name, fn);
}
static uint64_t t_wglGetProcAddress(wow_fn_t *f, uint32_t *a, wow_ret_t *r) {
    POP(1);
    void *fn = CALL(void *(WINAPI *)(const char *), (const char *)PTR(0));
    return fn && PTR(0) ? wow_bind(w32_cur(), "opengl32.dll", (const char *)PTR(0), fn) : 0;
}

/* ---------------------------------------------------------------- processes and threads */
static uint32_t *ptr_array32(char **v, int n) {
    uint32_t *a = kzalloc_low((n + 1) * 4);
    if (a) for (int i = 0; i < n && v[i]; i++) a[i] = (uint32_t)(uintptr_t)v[i];
    return a;
}
/* after the image is loaded and the arguments built (pe.c) */
void wow_process_init(w32_proc_t *p) {
    static bool told;
    if (!told) { told = true; klog("wow64: running 32-bit programs (WoW64)"); }
    wow_active++;
    for (int i = 0; i < 3; i++) put32(iob32[i], 16, i);
    int ne = 0; while (p->envp && p->envp[ne]) ne++;
    p->wow_argv = ptr_array32(p->argv, p->argc);
    p->wow_envp = ptr_array32(p->envp, ne);
    /* wide arguments, for __wgetmainargs */
    p->wow_wargv = kzalloc_low((p->argc + 1) * 4);
    for (int i = 0; i < p->argc && p->wow_wargv; i++) {
        int l = strlen(p->argv[i]);
        uint16_t *w = kzalloc_low((l + 1) * 2);
        if (w) for (int k = 0; k < l; k++) w[k] = (uint8_t)p->argv[i][k];
        p->wow_wargv[i] = (uint32_t)(uintptr_t)w;
    }
    p->wow_tls_array = kzalloc_low(64 * 4);
    if (p->wow_tls_array && p->tls_block) p->wow_tls_array[0] = (uint32_t)(uintptr_t)p->tls_block;
    /* the PEB as 32-bit programs read it */
    uint32_t *peb = (uint32_t *)p->peb;
    memset(peb, 0, 4096);
    peb[0x08 / 4] = (uint32_t)p->base;
    peb[0x18 / 4] = 0x00ABC000;                                  /* the process heap's pseudo handle */
    peb[0x64 / 4] = (uint32_t)smp_cpu_count();                   /* NumberOfProcessors */
    peb[0xA4 / 4] = 6; peb[0xA8 / 4] = 1; peb[0xAC / 4] = 7601; peb[0xB0 / 4] = 2;
}
void wow_process_exit(w32_proc_t *p) {
    if (!p->wow) return;
    wow_active--;
    if (p->wow_wargv) for (int i = 0; i < p->argc; i++) kfree((void *)(uintptr_t)p->wow_wargv[i]);
    kfree(p->wow_argv); kfree(p->wow_envp); kfree(p->wow_wargv); kfree(p->wow_tls_array);
}
/* a 32-bit TEB for a thread (reached through FS) */
uint8_t *wow_new_teb(w32_proc_t *p, task_t *t) {
    uint8_t *teb = kzalloc_low(4096);
    if (!teb) return NULL;
    uint32_t *q = (uint32_t *)teb;
    q[0] = 0xFFFFFFFF;                                           /* end of the SEH chain */
    q[1] = (uint32_t)((uintptr_t)t->stack + t->stack_size); q[2] = (uint32_t)(uintptr_t)t->stack;
    q[0x18 / 4] = (uint32_t)(uintptr_t)teb;
    q[0x20 / 4] = p->pid; q[0x24 / 4] = t->pid;
    q[0x2C / 4] = (uint32_t)(uintptr_t)p->wow_tls_array;
    q[0x30 / 4] = (uint32_t)(uintptr_t)p->peb;
    return teb;
}
void wow_task_switched(task_t *t) {
    w32_proc_t *p = t->proc;
    if (p && p->wow && t->teb) wow_set_teb32((uint32_t)t->teb);
}
#else
void wow_task_switched(task_t *t) { (void)t; }
#endif
