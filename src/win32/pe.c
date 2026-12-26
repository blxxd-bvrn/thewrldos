/* PE loader and Win32 process model. The 32-bit edition loads PE32 (x86)
 * programs into a per-process 4..16 MiB window; the 64-bit edition loads PE32+
 * (x64) programs into a private 4-level address space at their preferred base.
 * The file format (headers, sections, relocations, imports, exports, resources, TLS)
 * is rust/src/pe.rs (pe_parse and friends, src/win32/w32.h); this is the process model:
 * address spaces, the module list, DLL search and binding to the built-in APIs, TEB/PEB. */
#include "w32.h"
#include "smp.h"

#define WIN_LO 0x00400000u
#define WIN_HI 0x01000000u
static w32_proc_t *procs[64];
/* pe_hdr_t's layout, for rust_init's check */
const uint32_t rust_pe_layout[4] = { sizeof(pe_hdr_t), offsetof(pe_hdr_t, entry), offsetof(pe_hdr_t, dir_rva), sizeof(pe_tls_t) };

w32_proc_t *w32_cur(void) { task_t *t = task_current(); return t ? (w32_proc_t *)t->proc : NULL; }

/* WoW64 (wow64.c, 64-bit edition): 32-bit programs */
#ifdef __x86_64__
extern bool pe_parse32(const uint8_t *file, uint32_t n, bool dll, pe_hdr_t *out, char *err, int ecap);
uintptr_t wow_bind(w32_proc_t *p, const char *dll, const char *name, void *fn64);
void wow_process_init(w32_proc_t *p);
void wow_process_exit(w32_proc_t *p);
uint8_t *wow_new_teb(w32_proc_t *p, task_t *t);
/* the image's headers, of either kind; *x86 says which */
static bool parse_any(const uint8_t *d, uint32_t n, bool dll, pe_hdr_t *h, char *err, int ecap, bool *x86) {
    *x86 = false;
    if (pe_parse(d, n, dll, h, err, ecap)) return true;
    char e2[300];
    if (pe_parse32(d, n, dll, h, e2, sizeof e2)) { *x86 = true; return true; }
    return false;
}
#else
static bool parse_any(const uint8_t *d, uint32_t n, bool dll, pe_hdr_t *h, char *err, int ecap, bool *x86) { *x86 = false; return pe_parse(d, n, dll, h, err, ecap); }
#endif

/* ---------------- process heap ---------------- */
#define AMAGIC 0x57334841
void *w32_alloc(w32_proc_t *p, uint32_t n) {
    /* A 32-bit program's heap pointers are 32-bit values: never hand it a
     * block above 4 GiB (fail closed when the low heap is exhausted). */
    alloc_hdr_t *h = (p && p->wow) ? kmalloc_low(n + sizeof(alloc_hdr_t)) : kmalloc(n + sizeof(alloc_hdr_t));
    if (!h) return NULL;
    h->size = n; h->magic = AMAGIC;
    if (!p) { h->next = h->prev = NULL; return h + 1; }
    h->next = p->heap.next; h->prev = &p->heap;
    if (p->heap.next) p->heap.next->prev = h;
    p->heap.next = h;
    p->heap_bytes += n;
    return h + 1;
}
void w32_free(w32_proc_t *p, void *ptr) {
    if (!ptr) return;
    alloc_hdr_t *h = (alloc_hdr_t *)ptr - 1;
    if (h->magic != AMAGIC) return;
    h->magic = 0;
    if (h->prev) h->prev->next = h->next;
    if (h->next) h->next->prev = h->prev;
    if (p && p->heap_bytes >= h->size) p->heap_bytes -= h->size;
    kfree(h);
}
uint32_t w32_msize(void *ptr) { if (!ptr) return 0; alloc_hdr_t *h = (alloc_hdr_t *)ptr - 1; return h->magic == AMAGIC ? h->size : 0; }
void *w32_realloc(w32_proc_t *p, void *ptr, uint32_t n) {
    if (!ptr) return w32_alloc(p, n);
    if (!n) { w32_free(p, ptr); return NULL; }
    uint32_t old = w32_msize(ptr);
    if (old >= n) return ptr;
    void *q = w32_alloc(p, n);
    if (q) { memcpy(q, ptr, old); w32_free(p, ptr); }
    return q;
}
/* Process-owned kernel allocations whose addresses a 32-bit program can see
 * (the process block itself, argument/environment strings, PEB/TEB/TLS): keep
 * them below 4 GiB so pointer truncation never happens. */
static void *proc_alloc(w32_proc_t *p, size_t n) { return p && p->wow ? kmalloc_low(n) : kmalloc(n); }
static void *proc_zalloc(w32_proc_t *p, size_t n) { return p && p->wow ? kzalloc_low(n) : kzalloc(n); }
static void *proc_realloc(w32_proc_t *p, void *q, size_t n) { return p && p->wow ? krealloc_low(q, n) : krealloc(q, n); }
static char *proc_strdup(w32_proc_t *p, const char *s) {
    size_t n = strlen(s) + 1; char *r = proc_alloc(p, n);
    if (r) memcpy(r, s, n);
    return r;
}

/* ---------------- import resolution ---------------- */
extern const w32_export_t ws2_exports[]; extern const int ws2_count;   /* ws2_32.c */
extern const w32_export_t imm32_exports[], ole32_exports[], comdlg32_exports[], comctl32_exports[];   /* user32_dlg.inc */
extern const int imm32_count, ole32_count, comdlg32_count, comctl32_count;
extern const w32_export_t winspool_exports[]; extern const int winspool_count;
typedef struct { const char *dll; const w32_export_t *tab; const int *count; } dll_t;
static const dll_t dlls[] = {
    { "kernel32.dll", kernel32_exports, &kernel32_count }, { "msvcrt.dll", msvcrt_exports, &msvcrt_count },
    { "user32.dll", user32_exports, &user32_count }, { "gdi32.dll", gdi32_exports, &gdi32_count },
    { "advapi32.dll", advapi32_exports, &advapi32_count }, { "shell32.dll", shell32_exports, &shell32_count },
    { "ucrtbase.dll", msvcrt_exports, &msvcrt_count }, { "msvcr100.dll", msvcrt_exports, &msvcrt_count },
    { "msvcr120.dll", msvcrt_exports, &msvcrt_count }, { "crtdll.dll", msvcrt_exports, &msvcrt_count },
    { "kernelbase.dll", kernel32_exports, &kernel32_count }, { "ntdll.dll", kernel32_exports, &kernel32_count },
    { "opengl32.dll", opengl32_exports, &opengl32_count }, { "glu32.dll", glu32_exports, &glu32_count },
    { "d3d9.dll", d3d9_exports, &d3d9_count }, { "d3d8.dll", d3d8_exports, &d3d8_count }, { "d3dx9_43.dll", d3dx9_exports, &d3dx9_count },
    { "vulkan-1.dll", vulkan_exports, &vulkan_count },
    { "d3d10.dll", d3d10_exports, &d3d10_count }, { "d3d11.dll", d3d11_exports, &d3d11_count }, { "dxgi.dll", dxgi_exports, &dxgi_count },
    { "d3dcompiler_47.dll", d3dcompiler_exports, &d3dcompiler_count },
    { "ws2_32.dll", ws2_exports, &ws2_count }, { "wsock32.dll", ws2_exports, &ws2_count },
    { "imm32.dll", imm32_exports, &imm32_count }, { "ole32.dll", ole32_exports, &ole32_count },
    { "comdlg32.dll", comdlg32_exports, &comdlg32_count }, { "comctl32.dll", comctl32_exports, &comctl32_count },
    { "winspool.drv", winspool_exports, &winspool_count },
};
/* A module name reduced to its base name, with ".dll" appended when it has no extension. */
static void dll_base_name(const char *name, char *out, int cap) {
    if (!cap) return;
    out[0] = 0;
    if (!name || !*name) return;
    const char *base = name;
    for (const char *s = name; *s; s++) if (*s == '\\' || *s == '/') base = s + 1;
    strlcpy(out, base, cap);
    if (!strchr(out, '.') && strlcat(out, ".dll", cap) >= (size_t)cap) out[cap - 1] = 0;
}
static const dll_t *find_dll_exact(const char *name) {
    for (unsigned i = 0; i < ARRAY_LEN(dlls); i++) if (!strcasecmp(dlls[i].dll, name)) return &dlls[i];
    return NULL;
}
static const dll_t *find_dll(const char *name) {
    if (!name || !*name) return NULL;
    char b[128]; dll_base_name(name, b, sizeof b);
    const dll_t *d = find_dll_exact(b);
    if (d) return d;
    if (!strncasecmp(b, "d3dx9_", 6)) return find_dll_exact("d3dx9_43.dll");
    if (!strncasecmp(b, "d3dcompiler_", 12)) return find_dll_exact("d3dcompiler_47.dll");
    /* The same alias folding GetProcAddress's extra/compat tables use (compat.c):
     * api-ms-win-*, vcruntime*, msvcp*, msvcr*, ucrtbase -> msvcrt; core/kernelbase/ntdll -> kernel32, etc. */
    char g[64]; w32_dll_group(b, g, sizeof g);
    static const struct { const char *group, *dll; } map[] = {
        { "kernel32", "kernel32.dll" }, { "msvcrt", "msvcrt.dll" }, { "user32", "user32.dll" }, { "gdi32", "gdi32.dll" },
        { "advapi32", "advapi32.dll" }, { "shell32", "shell32.dll" }, { "shlwapi", "shell32.dll" }, { "ws2_32", "ws2_32.dll" },
        { "ole32", "ole32.dll" }, { "comdlg32", "comdlg32.dll" }, { "comctl32", "comctl32.dll" },
        { "imm32", "imm32.dll" }, { "winspool", "winspool.drv" }, { "d3d9", "d3d9.dll" }, { "d3d8", "d3d8.dll" },
        { "d3d10", "d3d10.dll" }, { "d3d11", "d3d11.dll" }, { "dxgi", "dxgi.dll" }, { "opengl32", "opengl32.dll" },
        { "glu32", "glu32.dll" }, { "vulkan-1", "vulkan-1.dll" }, { "d3dcompiler_47", "d3dcompiler_47.dll" },
    };
    for (unsigned i = 0; i < ARRAY_LEN(map); i++) if (!strcmp(g, map[i].group)) return find_dll_exact(map[i].dll);
    return NULL;
}
void *w32_compat_find(const char *dll, const char *name);   /* compat.c */
bool w32_lookup(const char *dll, const char *name, void **out) {
    if (!name || !out) return false;
    void *xf = w32_extra_find(dll, name);
    if (xf) { *out = xf; return true; }
    if (!dll) {
        for (unsigned i = 0; i < ARRAY_LEN(dlls); i++)
            for (int k = 0; k < *dlls[i].count; k++) if (!strcmp(dlls[i].tab[k].name, name)) { *out = dlls[i].tab[k].fn; return true; }
    } else {
        const dll_t *d = find_dll(dll);
        if (d) for (int k = 0; k < *d->count; k++) if (!strcmp(d->tab[k].name, name)) { *out = d->tab[k].fn; return true; }
    }
    void *fn = w32_compat_find(dll, name);
    if (fn) { *out = fn; return true; }
    return false;
}
const char *w32_api_list(int dll, int idx) {
    if (dll < 0 || dll >= 6) return NULL;
    if (idx < 0 || idx >= *dlls[dll].count) return NULL;
    return dlls[dll].tab[idx].name;
}
/* ---------------- resources ----------------
 * Looking things up in a module's resource tree is pe_find_resource (rust/src/pe.rs); the
 * handle FindResource returns is the address of the IMAGE_RESOURCE_DATA_ENTRY. */
w32_mod_t *w32_mod_by_base(w32_proc_t *p, uintptr_t base);
w32_mod_t *w32_mod_at(w32_proc_t *p, uintptr_t a);
uintptr_t w32_find_resource(w32_proc_t *p, uintptr_t type, uintptr_t name, bool wide, int lang) {
    return w32_find_resource_in(p, 0, type, name, wide, lang);
}
/* in the module hmod (0 or the program: the program's own resources) */
uintptr_t w32_find_resource_in(w32_proc_t *p, uintptr_t hmod, uintptr_t type, uintptr_t name, bool wide, int lang) {
    if (!p) return 0;
    w32_mod_t *m = hmod && hmod != p->base ? w32_mod_by_base(p, hmod) : p->mods[0];
    if (!m || !m->res_rva || !m->img) return 0;
    uint32_t off = pe_find_resource(m->img, m->size, m->res_rva, type, name, wide, lang);
    return off ? m->base + off : 0;
}
void *w32_resource_data(w32_proc_t *p, uintptr_t hrsrc, uint32_t *size) {
    if (!p || !hrsrc) return NULL;
    w32_mod_t *m = w32_mod_at(p, hrsrc);             /* the data entry lies in its module's image */
    uint32_t rva, n;
    if (!m || !m->img || !pe_resource_data(m->img, m->size, (uint32_t)(hrsrc - m->base), &rva, &n)) return NULL;
    if (size) *size = n;
    return (void *)(m->base + rva);
}

typedef struct { char dll[32]; char name[160]; } unimpl_t;
static void __attribute__((used)) w32_unimplemented(unimpl_t *u) {
    w32_proc_t *p = w32_cur();
    char msg[200];
    snprintf(msg, sizeof msg, "The program called %s!%s, which is not implemented by the WRLD Win32 subsystem yet.", u->dll, u->name);
    klog("w32: pid %d: unimplemented %s!%s", p ? p->pid : -1, u->dll, u->name);
    if (p && p->con) { con_printf(p->con, "\n\x1b[91m%s\x1b[0m\n", msg); }
    else msgbox(p ? path_basename(p->path) : "Win32", msg, MBI_ERROR, MBX_OK, NULL, NULL);
    w32_exit_process(0xC0000139);
}
static void *make_thunk(const char *dll, const char *name) {
    unimpl_t *u = kzalloc(sizeof *u);
    strlcpy(u->dll, dll, sizeof u->dll); strlcpy(u->name, name, sizeof u->name);
#ifdef __x86_64__
    uint8_t *t = kmalloc(32);
    t[0] = 0x48; t[1] = 0xBF; *(uint64_t *)(t + 2) = (uintptr_t)u;                  /* mov rdi, u */
    t[10] = 0x48; t[11] = 0xB8; *(uint64_t *)(t + 12) = (uintptr_t)w32_unimplemented; /* mov rax, fn */
    t[20] = 0x48; t[21] = 0x83; t[22] = 0xE4; t[23] = 0xF0;                        /* and rsp, -16 */
    t[24] = 0xFF; t[25] = 0xD0;                                                    /* call rax */
    t[26] = 0xCC;
#else
    uint8_t *t = kmalloc(16);
    t[0] = 0xB8; *(uint32_t *)(t + 1) = (uint32_t)u;          /* mov eax, u */
    t[5] = 0x50;                                               /* push eax */
    t[6] = 0xB9; *(uint32_t *)(t + 7) = (uint32_t)w32_unimplemented; /* mov ecx, fn */
    t[11] = 0xFF; t[12] = 0xD1;                                /* call ecx */
    t[13] = 0xCC;
#endif
    return t;
}

/* ---------------- probing ---------------- */
bool pe_probe(vnode_t *n, char *desc, int cap) {
    pe_hdr_t pi; char err[300]; bool x86;
    if (!n || n->dir || !parse_any(n->data, n->size, false, &pi, err, sizeof err, &x86)) { if (desc) strlcpy(desc, n && !n->dir ? err : "Not a file", cap); return false; }
    if (desc) snprintf(desc, cap, "Win32 %s %s application%s, %u sections, image base 0x%llx", x86 ? "x86" : ARCH_NAME, pi.subsystem == 2 ? "GUI" : "console",
                       x86 && ARCH_BITS == 64 ? " (runs in WoW64)" : "", pi.nsections, (unsigned long long)pi.image_base);
    return true;
}
bool pe_is_gui(vnode_t *n) {
    pe_hdr_t pi; char err[300]; bool x86;
    if (!parse_any(n->data, n->size, false, &pi, err, sizeof err, &x86)) return false;
    return pi.subsystem == 2;
}

/* ---------------- process lifetime ---------------- */
static void free_proc(w32_proc_t *p) {
    w32_user_cleanup(p);
    for (int i = 0; i < MAX_HANDLES; i++) p->handles[i].kind = H_NONE;
    alloc_hdr_t *h = p->heap.next;
    while (h) { alloc_hdr_t *nx = h->next; h->magic = 0; kfree(h); h = nx; }
    p->heap.next = NULL;
    for (int i = 0; i < 64; i++) if (procs[i] == p) procs[i] = NULL;
    kfree_aligned(p->frames);
    for (int i = 0; i < p->nmods; i++) { if (!p->mods[i]->is_exe) kfree_aligned(p->mods[i]->img); kfree(p->mods[i]); }
    p->nmods = 0;
#ifdef __x86_64__
    vm_space_free(p->space);
    wow_process_exit(p);
#else
    paging_free_dir(p->pagedir);
    for (int i = 0; i < p->nptabs; i++) kfree_aligned(p->ptabs[i]);
#endif
    kfree(p->teb); kfree(p->peb); kfree(p->tls_block); kfree(p->tls_array);
    if (p->argv) { for (int i = 0; i < p->argc; i++) kfree(p->argv[i]); kfree(p->argv); }
    kfree(p->envp); kfree(p->acmdln);
    kfree(p);
}
void pe_task_cleanup(task_t *t) {
    w32_proc_t *p = t->proc;
    if (!p) return;
    t->proc = NULL;
    if (p->task != t) { p->threads--; return; }   /* secondary thread */
    /* kill other threads of this process */
    for (task_t *o = task_list(); o; o = o->next) if (o != t && o->proc == p) { o->proc = NULL; task_kill(o->pid); }
    if (p->own_console && p->con) { con_printf(p->con, "\n[%s exited with code %d]\n", path_basename(p->path), t->exit_code); }
    free_proc(p);
}
void w32_exit_process(int code) {
    w32_proc_t *p = w32_cur();
    if (p && !p->exiting) { p->exiting = true; for (int i = p->natexit - 1; i >= 0; i--) { if (WOW_CB(p->atexit_fns[i])) wow_call0(p->atexit_fns[i]); else p->atexit_fns[i](); } }
    task_exit(code);
    for (;;) {}
}
void pe_set_stdin(int pid, console_t *in) {
    for (int i = 0; i < 64; i++) if (procs[i] && procs[i]->pid == pid) procs[i]->in = in;
}
w32_proc_t *pe_find(int pid) { for (int i = 0; i < 64; i++) if (procs[i] && procs[i]->pid == pid) return procs[i]; return NULL; }

static void pe_main(void *arg) {
    w32_proc_t *p = arg;
    w32_run_dll_inits(p);
    if (p->tls_callbacks && p->wow) {                  /* a 32-bit image: 4-byte entries */
        uint32_t *cb = (uint32_t *)p->tls_callbacks;
        for (int i = 0; i < 16 && cb[i]; i++) call_tls_cb((void *)(uintptr_t)cb[i], p->base, 1, 0);
    } else if (p->tls_callbacks) {
        uintptr_t *cb = (uintptr_t *)p->tls_callbacks;
        for (int i = 0; i < 16 && cb[i]; i++) call_tls_cb((void *)cb[i], p->base, 1, 0);
    }
    uint32_t r = call_pe_entry((void *)(p->base + p->entry), 0);
    w32_exit_process(r);
}

static void build_args(w32_proc_t *p) {
    /* split cmdline (Windows rules, simplified) */
    char *s = p->cmdline; int cap = 8;
    p->argv = proc_zalloc(p, cap * sizeof(char *));
    while (*s) {
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) break;
        char buf[512]; int n = 0; bool q = false;
        while (*s && (q || (*s != ' ' && *s != '\t'))) { if (*s == '"') { q = !q; s++; continue; } if (n < 511) buf[n++] = *s; s++; }
        buf[n] = 0;
        if (p->argc + 2 >= cap) { cap *= 2; p->argv = proc_realloc(p, p->argv, cap * sizeof(char *)); }
        p->argv[p->argc++] = proc_strdup(p, buf);
        p->argv[p->argc] = NULL;
    }
    /* the environment: what Windows programs expect to find (each its own string, so
     * SetEnvironmentVariable and _putenv can replace entries) */
    static const char *const fixed[] = {
        "OS=Windows_NT", "WRLD_OS=THE_WRLD_OS", "SystemDrive=C:", "SystemRoot=C:\\WRLD", "windir=C:\\WRLD", "ComSpec=C:\\WRLD\\System32\\cmd.exe",
        "PATH=C:\\WRLD\\System32;C:\\WRLD", "PATHEXT=.COM;.EXE;.BAT;.CMD", "TEMP=C:\\tmp", "TMP=C:\\tmp", "USERPROFILE=" USER_HOME,
        "HOMEDRIVE=C:", "APPDATA=" USER_HOME "\\Application Data", "LOCALAPPDATA=" USER_HOME "\\Local Settings\\Application Data",
        "ProgramFiles=C:\\Program Files", "CommonProgramFiles=C:\\Program Files\\Common Files", "ALLUSERSPROFILE=C:\\Documents and Settings\\All Users",
#ifdef __x86_64__
        "PROCESSOR_ARCHITECTURE=AMD64",
#else
        "PROCESSOR_ARCHITECTURE=x86",
#endif
    };
    int nf = ARRAY_LEN(fixed);
    p->envp = proc_zalloc(p, (nf + 7) * sizeof(char *));
    for (int i = 0; i < nf; i++) p->envp[i] = (char *)fixed[i];
    char e[300];
    snprintf(e, sizeof e, "HOMEPATH=%s", USER_HOME + 2); p->envp[nf] = proc_strdup(p, e);
    snprintf(e, sizeof e, "USERNAME=%s", user_name); p->envp[nf + 1] = proc_strdup(p, e);
    snprintf(e, sizeof e, "COMPUTERNAME=%s", computer_name); p->envp[nf + 2] = proc_strdup(p, e);
    snprintf(e, sizeof e, "USERDOMAIN=%s", computer_name); p->envp[nf + 3] = proc_strdup(p, e);
    snprintf(e, sizeof e, "NUMBER_OF_PROCESSORS=%d", smp_cpu_count()); p->envp[nf + 4] = proc_strdup(p, e);
    if (p->wow) {                                        /* WoW64: what 32-bit programs see on 64-bit Windows */
        for (int i = 0; i < nf; i++) if (!strncmp(p->envp[i], "PROCESSOR_ARCHITECTURE=", 23)) p->envp[i] = (char *)"PROCESSOR_ARCHITECTURE=x86";
        p->envp[nf + 5] = (char *)"PROCESSOR_ARCHITEW6432=AMD64";
    }
    p->acmdln = proc_strdup(p, p->cmdline);
}

SIZE_T w32_query_memory(w32_proc_t *p, uintptr_t addr, w32_mbi_t *m) {
    memset(m, 0, sizeof *m);
    uintptr_t page = addr & ~(uintptr_t)4095;
    m->base = page; m->size = 4096; m->state = 0x10000; m->prot = 1;      /* MEM_FREE, PAGE_NOACCESS */
    if (!p || addr >= 0x100000000ull) return sizeof *m;
    for (int i = 0; i < p->nmods; i++) {
        w32_mod_t *mod = p->mods[i];
        if (addr >= mod->base && addr < mod->base + mod->size) {
            m->base = page; m->alloc_base = mod->base; m->alloc_prot = 0x40;
            m->size = mod->base + mod->size - page;
            m->state = 0x1000; m->prot = 0x40; m->type = 0x1000000;      /* MEM_COMMIT, MEM_IMAGE */
            return sizeof *m;
        }
    }
    for (alloc_hdr_t *h = p->heap.next; h; h = h->next) {
        uintptr_t lo = (uintptr_t)(h + 1), hi = lo + h->size;
        if (h->magic == AMAGIC && addr >= lo && addr < hi) {
            uintptr_t ab = lo & ~(uintptr_t)4095;
            m->base = page; m->alloc_base = ab; m->alloc_prot = 0x04;
            m->size = ((hi + 4095) & ~(uintptr_t)4095) - page;
            m->state = 0x1000; m->prot = 0x04; m->type = 0x20000;        /* MEM_COMMIT, MEM_PRIVATE */
            return sizeof *m;
        }
    }
    if (p->task && addr >= (uintptr_t)p->task->stack &&
        addr < (uintptr_t)p->task->stack + p->task->stack_size) {
        uintptr_t lo = (uintptr_t)p->task->stack;
        uintptr_t hi = (uintptr_t)p->task->stack + p->task->stack_size;
        m->base = page; m->alloc_base = lo & ~(uintptr_t)4095; m->alloc_prot = 0x04;
        m->size = ((hi + 4095) & ~(uintptr_t)4095) - page;
        m->state = 0x1000; m->prot = 0x04; m->type = 0x20000;
    }
    return sizeof *m;
}

/* TEB for a thread; the PEB is shared by the process */
uint8_t *w32_new_teb(w32_proc_t *p, task_t *t) {
#ifdef __x86_64__
    if (p->wow) return wow_new_teb(p, t);
#endif
    uint8_t *teb = kzalloc(4096);
    uintptr_t top = (uintptr_t)t->stack + t->stack_size, bottom = (uintptr_t)t->stack;
#ifdef __x86_64__
    uint64_t *q = (uint64_t *)teb;                     /* reached through GS */
    q[0x08 / 8] = top; q[0x10 / 8] = bottom;
    q[0x30 / 8] = (uintptr_t)teb;                     /* self */
    q[0x40 / 8] = p->pid; q[0x48 / 8] = t->pid;
    q[0x58 / 8] = (uintptr_t)p->tls_array;
    q[0x60 / 8] = (uintptr_t)p->peb;
#else
    uint32_t *q = (uint32_t *)teb;                     /* reached through FS */
    q[0] = 0xFFFFFFFF;                                 /* SEH chain end */
    q[1] = top; q[2] = bottom;
    q[0x18 / 4] = (uint32_t)teb;                       /* self */
    q[0x20 / 4] = p->pid; q[0x24 / 4] = t->pid;
    q[0x2C / 4] = (uint32_t)p->tls_array;
    q[0x30 / 4] = (uint32_t)p->peb;
#endif
    return teb;
}

/* ---------------- program DLLs ----------------
 * A DLL that is not one of the built-in system DLLs is loaded from a file: the
 * program's folder, the current folder, C:\WRLD\System32 or C:\WRLD. Each process
 * gets its own copy, mapped into its address space (x64: from 448 GiB up, or at the
 * DLL's preferred base; x86: in the 4..16 MiB window after the program, then in the
 * DLL area mm.c sets aside), relocated, with its own imports resolved the same way.
 * DllMain(DLL_PROCESS_ATTACH) runs in the process's task, dependencies first. */
#define DLL_BASE64 0x7000000000ull
#define DLL_TOP64  0x7F00000000ull
static void set_mod_dirs(w32_mod_t *m, const pe_hdr_t *pi) {
    m->exp_rva = pi->dir_rva[0]; m->exp_size = pi->dir_size[0];
    m->res_rva = pi->dir_rva[2]; m->res_size = pi->dir_size[2];
    m->pdata_rva = pi->dir_rva[3]; m->pdata_size = pi->dir_size[3];
}
bool w32_is_system_dll(const char *name) {
    if (!name || !*name) return false;
    char b[128]; dll_base_name(name, b, sizeof b);
    if (find_dll(b)) return true;
    if (!strncasecmp(b, "api-ms-", 7) || !strncasecmp(b, "ext-ms-", 7)) return true;
    static const char *sys[] = { "oleaut32.dll", "shlwapi.dll", "winmm.dll", "version.dll", "setupapi.dll", "crypt32.dll", "uxtheme.dll",
        "dwmapi.dll", "psapi.dll", "secur32.dll", "iphlpapi.dll", "bcrypt.dll", "userenv.dll", "netapi32.dll", "wtsapi32.dll", "oleacc.dll",
        "msimg32.dll", "powrprof.dll", "dbghelp.dll", "shcore.dll", "wldap32.dll", "normaliz.dll", "rpcrt4.dll", "mpr.dll", "dnsapi.dll",
        "winhttp.dll", "wininet.dll", "urlmon.dll", "msacm32.dll", "avrt.dll", "hid.dll", "dinput8.dll", "dinput.dll", "xinput1_3.dll",
        "xinput1_4.dll", "xinput9_1_0.dll", "dsound.dll", "ddraw.dll", "usp10.dll", "gdiplus.dll", "comctl32.dll", "msvcp60.dll", "imagehlp.dll", "cfgmgr32.dll", "bcryptprimitives.dll", "propsys.dll", "sechost.dll", "credui.dll", "dwrite.dll", "d2d1.dll", "winmm.dll" };
    for (unsigned i = 0; i < ARRAY_LEN(sys); i++) if (!strcasecmp(b, sys[i])) return true;
    /* side-by-side names folded to a built-in group (vcruntime140, msvcp140, msvcr110, ...) */
    char g[64]; w32_dll_group(b, g, sizeof g);
    static const char *groups[] = { "kernel32", "msvcrt", "user32", "gdi32", "advapi32", "shell32", "shlwapi", "ws2_32",
        "ole32", "oleaut32", "comdlg32", "comctl32", "imm32", "winspool", "msvcp60", "d3d8", "d3d9", "d3d10", "d3d11",
        "dxgi", "d3dcompiler_47", "d3dx9_43", "opengl32", "glu32", "vulkan-1", "dinput", "dinput8", "dsound", "gdiplus" };
    for (unsigned i = 0; i < ARRAY_LEN(groups); i++) if (!strcmp(g, groups[i])) return true;
    return false;
}
w32_mod_t *w32_mod_by_base(w32_proc_t *p, uintptr_t base) {
    for (int i = 0; p && i < p->nmods; i++) if (p->mods[i]->base == base) return p->mods[i];
    return NULL;
}
w32_mod_t *w32_mod_by_name(w32_proc_t *p, const char *name) {
    if (!name || !*name) return NULL;
    char b[128]; dll_base_name(name, b, sizeof b);
    for (int i = 0; p && i < p->nmods; i++) if (!strcasecmp(p->mods[i]->name, b)) return p->mods[i];
    return NULL;
}
w32_mod_t *w32_mod_by_path(w32_proc_t *p, const char *path) {
    if (!p || !path || !*path) return NULL;
    char full[512], tmp[512]; strlcpy(tmp, path, sizeof tmp);
    for (char *c = tmp; *c; c++) if (*c == '/') *c = '\\';
    if (isalpha(tmp[0]) && tmp[1] == ':') strlcpy(full, tmp, sizeof full);
    else if (tmp[0] == '\\') snprintf(full, sizeof full, "C:%s", tmp);
    else path_join(full, sizeof full, p->cwd, tmp);
    path_normalize(full);
    for (int i = 0; i < p->nmods; i++) if (!strcasecmp(p->mods[i]->path, full)) return p->mods[i];
    return NULL;
}
w32_mod_t *w32_mod_at(w32_proc_t *p, uintptr_t a) {
    for (int i = 0; p && i < p->nmods; i++) if (a >= p->mods[i]->base && a < p->mods[i]->base + p->mods[i]->size) return p->mods[i];
    return NULL;
}
/* map size bytes of frames at va in the process */
static bool map_pages(w32_proc_t *p, uintptr_t va, uint8_t *frames, uint32_t size) {
#ifdef __x86_64__
    for (uint32_t off = 0; off < size; off += 4096) if (!vm_map_4k(p->space, va + off, (uintptr_t)frames + off)) return false;
#else
    for (uint32_t off = 0; off < size; off += 4096) {
        uint32_t a = (uint32_t)va + off, pd = a >> 22;
        uint32_t *pt = (uint32_t *)(p->pagedir[pd] & ~0xFFFu);
        bool own = false;
        for (int i = 0; i < p->nptabs; i++) if (p->ptabs[i] == pt && !(p->pagedir[pd] & 0x80)) own = true;
        if (!own) {
            if (p->nptabs >= (int)ARRAY_LEN(p->ptabs)) return false;
            pt = kmalloc_aligned_low(4096, 4096);
            if (!pt) return false;
            memset(pt, 0, 4096);
            p->ptabs[p->nptabs++] = pt;
            p->pagedir[pd] = (uint32_t)pt | 0x07;
        }
        pt[(a >> 12) & 1023] = ((uint32_t)frames + off) | 0x07;
    }
    uint32_t cr3; __asm__ volatile("mov %%cr3,%0" : "=r"(cr3));
    if (cr3 == (uint32_t)p->pagedir) __asm__ volatile("mov %0,%%cr3" :: "r"(cr3) : "memory");
#endif
    return true;
}
/* remove a DLL's mappings (the page tables themselves are kept for reuse until process exit) */
static void unmap_pages(w32_proc_t *p, uintptr_t va, uint32_t size) {
#ifdef __x86_64__
    uint64_t *pml4 = (uint64_t *)p->space;
    if (!pml4) return;
    for (uint32_t off = 0; off < size; off += 4096) {
        uint64_t a = va + off;
        int i4 = (a >> 39) & 511, i3 = (a >> 30) & 511, i2 = (a >> 21) & 511, i1 = (a >> 12) & 511;
        if (!(pml4[i4] & 1)) continue;
        uint64_t *pdpt = (uint64_t *)(uintptr_t)(pml4[i4] & ~0xFFFull);
        if (!(pdpt[i3] & 1) || (pdpt[i3] & 0x80)) continue;
        uint64_t *pd = (uint64_t *)(uintptr_t)(pdpt[i3] & ~0xFFFull);
        if (!(pd[i2] & 1) || (pd[i2] & 0x80)) continue;
        uint64_t *pt = (uint64_t *)(uintptr_t)(pd[i2] & ~0xFFFull);
        pt[i1] = 0;
    }
    uintptr_t cr3; __asm__ volatile("mov %%cr3,%0" : "=r"(cr3));
    if (cr3 == p->space) __asm__ volatile("mov %0,%%cr3" :: "r"(cr3) : "memory");
#else
    for (uint32_t off = 0; off < size; off += 4096) {
        uint32_t a = (uint32_t)va + off, pd = a >> 22;
        if (!(p->pagedir[pd] & 1) || (p->pagedir[pd] & 0x80)) continue;
        uint32_t *pt = (uint32_t *)(p->pagedir[pd] & ~0xFFFu);
        bool owned = false;
        for (int i = 0; i < p->nptabs; i++) if (p->ptabs[i] == pt) owned = true;
        if (owned) pt[(a >> 12) & 1023] = 0;
    }
    uint32_t cr3; __asm__ volatile("mov %%cr3,%0" : "=r"(cr3));
    if (cr3 == (uint32_t)p->pagedir) __asm__ volatile("mov %0,%%cr3" :: "r"(cr3) : "memory");
#endif
}
static bool range_free(w32_proc_t *p, uint64_t a, uint32_t size) {
    for (int i = 0; i < p->nmods; i++) { w32_mod_t *m = p->mods[i]; if (a < m->base + m->size && m->base < a + size) return false; }
    return true;
}
/* an address for a DLL of this size: its preferred base when that is usable, else the next free one */
static uintptr_t dll_address(w32_proc_t *p, uint64_t pref, uint32_t size, bool reloc) {
#ifdef __x86_64__
    if (p->wow) {                                     /* a 32-bit DLL: in the 4..16 MiB window, after the program */
        if (!reloc) return pref >= WIN_LO && pref + size <= WIN_HI && !(pref & 0xFFF) && range_free(p, pref, size) ? (uintptr_t)pref : 0;
        uintptr_t a = (p->dll_next + 0xFFFF) & ~(uintptr_t)0xFFFF;
        if (a + size > WIN_HI) return 0;
        p->dll_next = a + size;
        return a;
    }
    if (pref >= 0x100000000ull && pref + size <= DLL_TOP64 && !(pref & 0xFFF) && range_free(p, pref, size)) return pref;
    if (!reloc) return 0;
    uintptr_t a = (p->dll_next + 0xFFFF) & ~(uintptr_t)0xFFFF;
    if (a + size > DLL_TOP64) return 0;
    p->dll_next = a + size;
    return a;
#else
    if (!reloc) {
        bool ok = (pref >= WIN_LO && pref + size <= WIN_HI) || (w32_dll_area && pref >= w32_dll_area && pref + size <= w32_dll_area + w32_dll_area_size);
        return ok && !(pref & 0xFFF) && range_free(p, pref, size) ? (uintptr_t)pref : 0;
    }
    uintptr_t a = (p->dll_next + 0xFFFF) & ~(uintptr_t)0xFFFF;
    if (a < WIN_HI && a + size > WIN_HI) a = w32_dll_area;            /* the window is full: the DLL area */
    if (!a || (a >= WIN_HI && (!w32_dll_area || a + size > w32_dll_area + w32_dll_area_size))) return 0;
    p->dll_next = a + size;
    return a;
#endif
}
/* ---------------- DLL search state (per process, keyed by pid) ---------------- */
#define W32_DLL_SEARCH_APP      0x200u
#define W32_DLL_SEARCH_SYS32    0x800u
#define W32_DLL_SEARCH_USER     0x400u
#define W32_DLL_SEARCH_DEFAULT  0x1000u
#define W32_DLL_SEARCH_MASK     (W32_DLL_SEARCH_APP | W32_DLL_SEARCH_SYS32 | W32_DLL_SEARCH_USER | W32_DLL_SEARCH_DEFAULT)
#define W32_DLL_MAX_USER_DIRS   16
typedef struct {
    bool used;
    int pid;
    char dll_dir[260];
    char user_dirs[W32_DLL_MAX_USER_DIRS][260];
    uintptr_t user_tokens[W32_DLL_MAX_USER_DIRS];
    uintptr_t next_token;
    uint32_t default_flags;
} dll_search_t;
static dll_search_t dll_searches[64];
static dll_search_t *dll_search_state(w32_proc_t *p) {
    if (!p || p->pid <= 0) return NULL;
    for (int i = 0; i < 64; i++) {
        if (dll_searches[i].used && dll_searches[i].pid == p->pid) return &dll_searches[i];
        if (!dll_searches[i].used) { memset(&dll_searches[i], 0, sizeof dll_searches[i]); dll_searches[i].used = true; dll_searches[i].pid = p->pid; dll_searches[i].next_token = 0x10001; return &dll_searches[i]; }
    }
    for (int i = 0; i < 64; i++) if (!pe_find(dll_searches[i].pid)) {   /* reuse an exited process's slot */
        memset(&dll_searches[i], 0, sizeof dll_searches[i]); dll_searches[i].used = true; dll_searches[i].pid = p->pid; dll_searches[i].next_token = 0x10001; return &dll_searches[i];
    }
    return NULL;
}
static void dll_search_reset_pid(int pid) {
    for (int i = 0; i < 64; i++) if (dll_searches[i].used && dll_searches[i].pid == pid) memset(&dll_searches[i], 0, sizeof dll_searches[i]);
}
static bool dll_normalize_dir(w32_proc_t *p, const char *dir, char *out, int cap) {
    if (!p || !dir || !*dir || strlen(dir) > 500) return false;
    char b[512]; strlcpy(b, dir, sizeof b);
    for (char *c = b; *c; c++) if (*c == '/') *c = '\\';
    if (isalpha(b[0]) && b[1] == ':') strlcpy(out, b, cap);
    else if (b[0] == '\\') snprintf(out, cap, "C:%s", b);
    else path_join(out, cap, p->cwd, b);
    path_normalize(out);
    vnode_t *v = vfs_resolve(out, NULL);
    return v && v->dir;
}
static bool try_dll_dir(const char *dir, const char *b, char *out, int cap) {
    if (!dir || !*dir || cap <= 0) return false;
    path_join(out, cap, dir, b); path_normalize(out);
    vnode_t *v = vfs_resolve(out, NULL);
    return v && !v->dir;
}
static bool try_dll_path_list(const char *list, const char *b, char *out, int cap) {
    if (!list || !*list) return false;
    const char *s = list;
    while (*s) {
        while (*s == ';' || *s == ' ' || *s == '\t') s++;
        if (!*s) break;
        const char *st = s, *e = s;
        while (*e && *e != ';') e++;
        const char *en = e;
        while (en > st && (en[-1] == ' ' || en[-1] == '\t')) en--;
        if (en - st >= 2 && *st == '"' && en[-1] == '"') { st++; en--; }
        int n = (int)(en - st);
        if (n > 0 && n < 500) {
            char dir[512]; memcpy(dir, st, n); dir[n] = 0;
            if (try_dll_dir(dir, b, out, cap)) return true;
        }
        s = *e ? e + 1 : e;
    }
    return false;
}
extern const char *settings_get(const char *key);          /* persist.c / disk.h */
static const char *proc_env_get(w32_proc_t *p, const char *name) {
    if (!p || !name || !*name) return NULL;
    size_t l = strlen(name);
    for (int i = 0; p->envp && p->envp[i]; i++)
        if (!strncasecmp(p->envp[i], name, l) && p->envp[i][l] == '=') return p->envp[i] + l + 1;
    return NULL;
}
static bool find_dll_file(w32_proc_t *p, const char *name, char *out, int cap, uint32_t flags, const char *alt_dir) {
    if (!p || !name || !*name || cap <= 0 || strlen(name) > 500) return false;
    char b[512]; strlcpy(b, name, sizeof b);
    for (char *c = b; *c; c++) if (*c == '/') *c = '\\';
    if (!strchr(path_basename(b), '.') && strlcat(b, ".dll", sizeof b) >= sizeof b) return false;
    if (strchr(b, '\\') || strchr(b, ':')) {
        char full[512];
        if (isalpha(b[0]) && b[1] == ':') strlcpy(full, b, sizeof full);
        else if (b[0] == '\\') snprintf(full, sizeof full, "C:%s", b);
        else path_join(full, sizeof full, p->cwd, b);
        path_normalize(full);
        if (strlen(full) >= (size_t)cap) return false;
        strlcpy(out, full, cap);
        vnode_t *v = vfs_resolve(out, NULL);
        return v && !v->dir;
    }
    char dir[256]; path_dirname(p->mods[0] ? p->mods[0]->path : p->path, dir, sizeof dir);
    const char *appdir = (alt_dir && *alt_dir) ? alt_dir : dir;
    dll_search_t *st = dll_search_state(p);
    uint32_t sflags = flags & W32_DLL_SEARCH_MASK;
    if (!sflags && st && st->default_flags) sflags = st->default_flags & W32_DLL_SEARCH_MASK;
    if (sflags) {
        if (sflags & W32_DLL_SEARCH_DEFAULT) sflags |= W32_DLL_SEARCH_APP | W32_DLL_SEARCH_SYS32 | W32_DLL_SEARCH_USER;
        if ((sflags & W32_DLL_SEARCH_APP) && try_dll_dir(appdir, b, out, cap)) return true;
        if ((sflags & W32_DLL_SEARCH_SYS32) && try_dll_dir("C:\\WRLD\\System32", b, out, cap)) return true;
        if ((sflags & W32_DLL_SEARCH_USER) && st)
            for (int i = 0; i < W32_DLL_MAX_USER_DIRS; i++) if (st->user_dirs[i][0] && try_dll_dir(st->user_dirs[i], b, out, cap)) return true;
        return false;
    }
    if (try_dll_dir(appdir, b, out, cap)) return true;
    if (st && st->dll_dir[0] && try_dll_dir(st->dll_dir, b, out, cap)) return true;
    if (try_dll_dir(p->cwd, b, out, cap)) return true;
    if (try_dll_dir("C:\\WRLD\\System32", b, out, cap)) return true;
    if (try_dll_dir("C:\\WRLD", b, out, cap)) return true;
    const char *path = proc_env_get(p, "PATH");
    if (try_dll_path_list(path, b, out, cap)) return true;
    const char *sp = settings_get("dll_path");
    if (!sp || !*sp) sp = settings_get("dllpath");
    if (try_dll_path_list(sp, b, out, cap)) return true;
    return false;
}
bool w32_set_dll_directory(w32_proc_t *p, const char *dir) {
    dll_search_t *st = dll_search_state(p);
    if (!st) return false;
    if (!dir || !*dir) { st->dll_dir[0] = 0; return true; }
    char norm[260];
    if (!dll_normalize_dir(p, dir, norm, sizeof norm) || strlen(norm) >= sizeof st->dll_dir) return false;
    strlcpy(st->dll_dir, norm, sizeof st->dll_dir);
    return true;
}
DWORD w32_get_dll_directory(w32_proc_t *p, char *buf, DWORD n) {
    dll_search_t *st = dll_search_state(p);
    const char *s = st ? st->dll_dir : "";
    DWORD l = strlen(s);
    if (buf && n) strlcpy(buf, s, n);
    return l;
}
void *w32_add_dll_directory(w32_proc_t *p, const char *dir) {
    dll_search_t *st = dll_search_state(p);
    if (!st || !dir || !*dir) return NULL;
    char norm[260];
    if (!dll_normalize_dir(p, dir, norm, sizeof norm) || strlen(norm) >= sizeof st->user_dirs[0]) return NULL;
    for (int i = 0; i < W32_DLL_MAX_USER_DIRS; i++) if (!st->user_dirs[i][0]) {
        strlcpy(st->user_dirs[i], norm, sizeof st->user_dirs[i]);
        st->user_tokens[i] = st->next_token++;
        return (void *)st->user_tokens[i];
    }
    return NULL;
}
bool w32_remove_dll_directory(w32_proc_t *p, void *cookie) {
    dll_search_t *st = dll_search_state(p);
    if (!st || !cookie) return false;
    uintptr_t tok = (uintptr_t)cookie;
    for (int i = 0; i < W32_DLL_MAX_USER_DIRS; i++) if (st->user_dirs[i][0] && st->user_tokens[i] == tok) {
        st->user_dirs[i][0] = 0; st->user_tokens[i] = 0; return true;
    }
    return false;
}
bool w32_set_default_dll_directories(w32_proc_t *p, uint32_t flags) {
    if (flags & ~W32_DLL_SEARCH_MASK) return false;
    dll_search_t *st = dll_search_state(p);
    if (!st) return false;
    st->default_flags = flags;
    return true;
}
uint32_t w32_get_default_dll_directories(w32_proc_t *p) {
    dll_search_t *st = dll_search_state(p);
    return st ? st->default_flags : 0;
}

static int resolve_imports(w32_proc_t *p, uint8_t *img, uint32_t size, const pe_hdr_t *pi, uint32_t flags, const char *alt_dir);
static w32_mod_t *load_mod(w32_proc_t *p, const char *name, int depth, uint32_t flags, const char *alt_dir, int *status) {
    if (status) *status = 0;
    if (!p || !name || !*name || strlen(name) > 500) return NULL;
    bool ispath = strpbrk(name, "\\/:") != NULL;
    if (!ispath) {
        if (w32_is_system_dll(name)) return NULL;      /* built-in system DLLs are handled by kernel32 */
        w32_mod_t *m = w32_mod_by_name(p, name);
        if (m) { m->refs++; if (status) *status = 1; return m; }
    }
    if (depth > 16 || p->nmods >= W32_MAX_MODS) { if (status) *status = 2; return NULL; }
    char path[512];
    if (!find_dll_file(p, name, path, sizeof path, flags, alt_dir)) return NULL;
    if (strlen(path) >= sizeof(((w32_mod_t *)0)->path)) { klog("w32: DLL path too long: %s", path); if (status) *status = 2; return NULL; }
    w32_mod_t *m = w32_mod_by_path(p, path);
    if (m) { m->refs++; if (status) *status = 1; return m; }
    vnode_t *n = vfs_resolve(path, NULL);
    if (!n || n->dir) return NULL;
    if (!n->data || !n->size) { klog("w32: %s: empty or unreadable DLL file", path); if (status) *status = 2; return NULL; }
    pe_hdr_t pi; char err[200]; bool x86;
    if (!parse_any(n->data, n->size, true, &pi, err, sizeof err, &x86)) { klog("w32: %s: %s", path, err); if (status) *status = 2; return NULL; }
    if (x86 != (bool)p->wow) { klog("w32: %s: a %s DLL cannot be loaded into a %s program", path, x86 ? "32-bit" : "64-bit", p->wow ? "32-bit" : "64-bit"); if (status) *status = 2; return NULL; }
    uint32_t size = (pi.size_image + 0xFFF) & ~0xFFFu;
    if (!size || size > 64u * 1024 * 1024) { if (status) *status = 2; return NULL; }
    bool reloc = pi.dir_size[5] && !(pi.characteristics & 1);
    uintptr_t base = dll_address(p, pi.image_base, size, reloc);
    if (!base) { klog("w32: no room for %s (%u KB)", path, size / 1024); if (status) *status = 2; return NULL; }
    uint8_t *img = kmalloc_aligned(size, 4096);
    if (!img) { if (status) *status = 2; return NULL; }
    memset(img, 0, size);
    if (!map_pages(p, base, img, size)) { kfree_aligned(img); if (status) *status = 2; return NULL; }
    pe_load_image(n->data, n->size, true, img, size);
    pe_relocate(img, size, &pi, (int64_t)(base - pi.image_base));
    m = kzalloc(sizeof *m);
    if (!m) { unmap_pages(p, base, size); kfree_aligned(img); if (status) *status = 2; return NULL; }
    bool datafile = (flags & 0x22) != 0;
    strlcpy(m->path, path, sizeof m->path); strlcpy(m->name, path_basename(path), sizeof m->name);
    m->base = base; m->size = size; m->entry = datafile ? 0 : pi.entry; m->img = img; m->refs = 1;
    set_mod_dirs(m, &pi);
    p->mods[p->nmods++] = m;                       /* before its imports, so circular imports find it */
    int un = 0;
    if (datafile) {
        m->inited = true;                          /* LOAD_LIBRARY_AS_DATAFILE / IMAGE_RESOURCE: no DllMain */
    } else {
        char thisdir[256]; path_dirname(path, thisdir, sizeof thisdir);
        const char *child_alt = (flags & 8) ? thisdir : NULL;
        un = resolve_imports(p, img, size, &pi, flags & ~0x22u, child_alt);
        if (un < 0) {
            klog("w32: %s: failed to load (missing DLL dependency)", path_basename(path));
            for (int i = 0; i < p->nmods; i++) if (p->mods[i] == m) {
                for (int j = i; j + 1 < p->nmods; j++) p->mods[j] = p->mods[j + 1];
                p->nmods--; break;
            }
            unmap_pages(p, m->base, m->size);
            kfree_aligned(m->img);
            kfree(m);
            if (status) *status = 2;
            return NULL;
        }
        if (p->ninitq < W32_MAX_MODS) p->initq[p->ninitq++] = m;
    }
    if (status) *status = 1;
    klog("w32: %s: loaded %s at 0x%llx (%u KB, %d unresolved imports)", path_basename(p->path), path, (unsigned long long)base, size / 1024, un);
    return m;
}
/* status: 0 not found, 1 loaded (or already loaded), 2 found but invalid/unloadable, 3 bare built-in system DLL */
uintptr_t w32_load_library_flags(w32_proc_t *p, const char *name, uint32_t flags, int *status) {
    if (status) *status = 0;
    if (!p || !name || !*name) return 0;
    if (strlen(name) > 500) { if (status) *status = 2; return 0; }
    bool ispath = strpbrk(name, "\\/:") != NULL;
    if (!ispath && w32_is_system_dll(name)) { if (status) *status = 3; return 0; }
    if (!ispath) {
        w32_mod_t *m = w32_mod_by_name(p, name);
        if (m) { m->refs++; if (status) *status = 1; return m->base; }
    }
    w32_mod_t *m = load_mod(p, name, 0, flags, NULL, status);
    return m ? m->base : 0;
}
uintptr_t w32_load_library(w32_proc_t *p, const char *name) {
    int status = 0; return w32_load_library_flags(p, name, 0, &status);
}
static void *builtin_import(w32_proc_t *p, const char *dll, const char *name);
static void *builtin_import_raw(w32_proc_t *p, const char *dll, const char *name);
static void *mod_export_depth(w32_proc_t *p, w32_mod_t *m, const char *name, uint32_t ord, int depth) {
    if (!p || !m || !m->exp_rva || !m->img || depth > 16) return NULL;
    char fw[128];
    uint32_t rva = pe_export(m->img, m->size, m->exp_rva, m->exp_size, name, ord, fw, sizeof fw);
    if (!rva) return NULL;
    if (rva == 0xFFFFFFFFu) {                                      /* forwarder: "OTHER.Name" or "OTHER.#12" */
        char *dot = strrchr(fw, '.');
        if (!dot || !dot[1]) return NULL;
        *dot = 0;
        char dll[160];
        size_t fl = strlen(fw);
        if (fl >= 150) return NULL;
        if (fl > 4 && !strcasecmp(fw + fl - 4, ".dll")) strlcpy(dll, fw, sizeof dll);
        else snprintf(dll, sizeof dll, "%s.dll", fw);
        const char *target = dot + 1;
        uint32_t ford = 0;
        char ordname[32] = "", *fname = NULL;
        if (target[0] == '#') {
            ford = (uint32_t)strtoul(target + 1, NULL, 10);
            if (!ford) return NULL;
            snprintf(ordname, sizeof ordname, "Ordinal%u", ford);
            target = NULL;
        } else fname = (char *)target;
        if (w32_is_system_dll(dll)) {
            const char *en = target ? target : ordname;
#ifdef __x86_64__
            if (p->wow) {
                void *fn = builtin_import_raw(p, dll, en);
                return (void *)wow_bind(p, dll, en, fn);
            }
#endif
            return builtin_import(p, dll, en);
        }
        w32_mod_t *o = load_mod(p, dll, 1, 0, NULL, NULL);
        if (!o || o == m) return NULL;
        return mod_export_depth(p, o, fname, ford, depth + 1);
    }
    return (void *)(m->base + rva);
}
void *w32_mod_export(w32_proc_t *p, w32_mod_t *m, const char *name, uint32_t ord) {
    return mod_export_depth(p, m, name, ord, 0);
}
/* C runtime exports that are variables/data, not functions: never wrap them in a
 * call thunk (on x64 the text-range check below also catches every data address). */
static bool import_is_data_name(const char *name) {
    static const char *const names[] = {
        "_fmode", "_commode", "_acmdln", "__argc", "__argv", "_environ", "__initenv",
        "__mb_cur_max", "_iob", "__sys_errlist", "_sys_errlist", "__sys_nerr", "_sys_nerr",
        "_daylight", "_timezone", "_tzname", "_winmajor", "_winminor", "_winver", "_osver",
        "_pctype", "_pwctype", "_adjust_fdiv",
    };
    if (!name) return false;
    for (unsigned i = 0; i < ARRAY_LEN(names); i++) if (!strcmp(name, names[i])) return true;
    return false;
}
static void *builtin_import_raw(w32_proc_t *p, const char *dll, const char *name) {
    void *fn = w32_extra_find(dll, name);
    if (fn) return fn;
    const dll_t *dl = find_dll(dll);
    if (dl) { for (int e = 0; e < *dl->count; e++) if (!strcmp(dl->tab[e].name, name)) { fn = dl->tab[e].fn; break; } }
    if (!fn && dl && dl->tab == msvcrt_exports) {   /* C runtime variables imported as data (x64 CRT) */
        if (!strcmp(name, "_fmode")) fn = &p->fmode;
        else if (!strcmp(name, "_commode")) fn = &p->commode;
        else if (!strcmp(name, "_acmdln")) fn = &p->acmdln;
        else if (!strcmp(name, "__argc")) fn = &p->argc;
        else if (!strcmp(name, "__argv")) fn = &p->argv;
        else if (!strcmp(name, "_environ") || !strcmp(name, "__initenv")) fn = &p->envp;
    }
    if (!fn) fn = w32_compat_find(dll, name);
    return fn;
}
static void *builtin_import(w32_proc_t *p, const char *dll, const char *name) {
    void *fn = builtin_import_raw(p, dll, name);
    if (!fn || import_is_data_name(name)) return fn;
    {
        extern char kernel_start[], kernel_text_end[];
        if ((char *)fn < kernel_start || (char *)fn >= kernel_text_end) return fn;
    }
    return apithunk_wrap(fn);
}
/* a function of one of the OS's own DLLs, for code inside them that calls another (gdiplus.inc) */
void *w32_builtin(const char *dll, const char *name) { return builtin_import(w32_cur(), dll, name); }
/* imports: pe_bind_imports (rust/src/pe.rs) walks the table and writes the import address
 * table; these say what each DLL and each entry binds to */
typedef struct { w32_proc_t *p; int unresolved; uint32_t flags; const char *alt_dir; bool missing_dep; } bind_ctx_t;
static uintptr_t bind_dll(void *ctx, const char *dll) {
    bind_ctx_t *b = ctx;
    return w32_is_system_dll(dll) ? 0 : (uintptr_t)load_mod(b->p, dll, 1, b->flags, b->alt_dir, NULL);
}
static uintptr_t bind_entry(void *ctx, uintptr_t mod, const char *dll, const char *fname, uint32_t ord) {
    bind_ctx_t *b = ctx;
    w32_mod_t *m = (w32_mod_t *)mod;
    /* A real DLL that could not be found is a failed load on Windows, not a set of
     * placeholder functions: e.g. an optional plugin that needs a runtime we do not
     * have must fail LoadLibrary so the program can use its fallback. */
    if (!m && dll && !w32_is_system_dll(dll)) { b->missing_dep = true; return 0; }
    char name[256];
    if (fname) strlcpy(name, fname, sizeof name); else snprintf(name, sizeof name, "Ordinal%u", ord);
#ifdef __x86_64__
    if (b->p->wow) {                                  /* a 32-bit program: its DLLs' code as it is, the built-in DLLs through WoW64 */
        void *fn = m ? w32_mod_export(b->p, m, fname ? name : NULL, fname ? 0 : ord) : NULL;
        if (fn) return (uintptr_t)fn;
        if (m) { b->unresolved++; klog("w32: %s: unresolved import %s!%s", path_basename(b->p->path), dll, name); }
        uintptr_t s = wow_bind(b->p, dll, name, m ? NULL : builtin_import_raw(b->p, dll, name));
        if (!m && !builtin_import_raw(b->p, dll, name)) { b->unresolved++; klog("w32: %s: unresolved import %s!%s", path_basename(b->p->path), dll, name); }
        return s;
    }
#endif
    void *fn = m ? w32_mod_export(b->p, m, fname ? name : NULL, fname ? 0 : ord) : builtin_import(b->p, dll, name);
    if (!fn) { fn = make_thunk(dll, name); b->unresolved++; klog("w32: %s: unresolved import %s!%s", path_basename(b->p->path), dll, name); }
    return (uintptr_t)fn;
}
static int resolve_imports(w32_proc_t *p, uint8_t *img, uint32_t size, const pe_hdr_t *pi, uint32_t flags, const char *alt_dir) {
    bind_ctx_t b = { p, 0, flags, alt_dir, false };
    pe_bind_imports(img, size, pi, &b, bind_dll, bind_entry);
    return b.missing_dep ? -1 : b.unresolved;
}
bool w32_free_library(w32_proc_t *p, uintptr_t base) {
    w32_mod_t *m = w32_mod_by_base(p, base);
    if (!p || !m) return false;
    if (m->is_exe) return true;
    if (m->refs > 1) { m->refs--; return true; }
    if (m->inited && m->entry) call_tls_cb((void *)(m->base + m->entry), m->base, 0, 0);   /* DLL_PROCESS_DETACH */
    for (int i = 0; i < p->ninitq; i++) if (p->initq[i] == m) { p->initq[i] = p->initq[--p->ninitq]; break; }
    for (int i = 0; i < p->nmods; i++) if (p->mods[i] == m) {
        for (int j = i; j + 1 < p->nmods; j++) p->mods[j] = p->mods[j + 1];
        p->nmods--; break;
    }
    unmap_pages(p, m->base, m->size);
    kfree_aligned(m->img);
    kfree(m);
    return true;
}
/* DllMain(hinst, DLL_PROCESS_ATTACH, NULL) for the DLLs loaded since the last call */
void w32_run_dll_inits(w32_proc_t *p) {
    for (int i = 0; i < p->ninitq; i++) {
        w32_mod_t *m = p->initq[i];
        if (m->inited) continue;
        m->inited = true;
        if (!m->entry) continue;
        uint32_t ok = call_tls_cb((void *)(m->base + m->entry), m->base, 1, 0);
        if (!(ok & 0xFF)) klog("w32: pid %d: DllMain of %s failed", p->pid, m->name);
    }
    p->ninitq = 0;
}

int pe_spawn(const char *path, const char *args, console_t *con, char *err, int ecap) {
    vnode_t *n = vfs_resolve(path, NULL);
    if (!n || n->dir) { snprintf(err, ecap, "File not found: %s", path); return -1; }
    pe_hdr_t pi; bool x86 = false;
    if (!parse_any(n->data, n->size, false, &pi, err, ecap, &x86)) return -1;
    uint32_t size = (pi.size_image + 0xFFF) & ~0xFFFu;
    uint64_t pref = pi.image_base, base = pref;
    bool has_reloc = pi.dir_size[5] && !(pi.characteristics & 1);
    bool wow = ARCH_BITS == 64 && x86;                    /* a 32-bit program on the 64-bit edition: WoW64 */
#ifdef __x86_64__
    /* the preferred base works if it is 2 MiB aligned and either in the program
     * window (4..16 MiB) or above the kernel's 4 GiB, inside the first 512 GiB;
     * a 32-bit program must be in the window */
    bool in_window = base >= WIN_LO && base + size <= WIN_HI;
    bool high_ok = !wow && base >= 0x100000000ull && base + size <= (1ull << 39);
    if (wow && size > WIN_HI - WIN_LO) { snprintf(err, ecap, "Program image too large (%u KB).", size / 1024); return -1; }
    if (!((in_window || high_ok) && !(base & 0xFFF) && size <= 64u * 1024 * 1024)) {
        if (!has_reloc) { snprintf(err, ecap, "Image base 0x%llx cannot be used here and the file has no relocations.", (unsigned long long)base); return -1; }
        base = WIN_LO;
    }
    if (size > 64u * 1024 * 1024) { snprintf(err, ecap, "Program image too large (%u KB).", size / 1024); return -1; }
#else
    if (base < WIN_LO || base + size > WIN_HI) {
        if (!has_reloc) { snprintf(err, ecap, "Image base 0x%08x is outside the supported range and the file has no relocations.", (uint32_t)base); return -1; }
        base = WIN_LO;
    }
    if (size > WIN_HI - WIN_LO) { snprintf(err, ecap, "Program image too large (%u KB).", size / 1024); return -1; }
#endif
    int slot = -1; for (int i = 0; i < 64; i++) if (!procs[i]) { slot = i; break; }
    if (slot < 0) { snprintf(err, ecap, "Too many Win32 processes."); return -1; }

    w32_proc_t *p = wow ? kzalloc_low(sizeof(w32_proc_t)) : kzalloc(sizeof(w32_proc_t));
    if (!p) { snprintf(err, ecap, "Not enough memory to load the program."); return -1; }
    strlcpy(p->path, path, sizeof p->path);
    vfs_path(n, p->path, sizeof p->path);
    snprintf(p->cmdline, sizeof p->cmdline, "\"%s\"%s%s", p->path, args && *args ? " " : "", args ? args : "");
    path_dirname(p->path, p->cwd, sizeof p->cwd);
    p->gui = pi.subsystem == 2;
    p->wow = wow;
    p->con = con; p->in = con;
    p->fmode = 0x4000; /* _O_TEXT */
    uint8_t *img;
#ifdef __x86_64__
    /* private address space: the image in 4 KiB pages, only as much memory as it needs */
    p->frames = kmalloc_aligned_low(size, 4096);
    p->space = p->frames ? vm_space_new() : 0;
    if (!p->space) { kfree_aligned(p->frames); kfree(p); snprintf(err, ecap, "Not enough memory to load the program."); return -1; }
    memset(p->frames, 0, size);
    for (uint32_t off = 0; off < size; off += 4096)
        if (!vm_map_4k(p->space, base + off, (uintptr_t)p->frames + off)) {
            vm_space_free(p->space); kfree_aligned(p->frames); kfree(p);
            snprintf(err, ecap, "Not enough memory to map the program."); return -1;
        }
    img = p->frames;                                   /* kernel-visible alias of the image */
#else
    /* private page directory; the image is mapped in 4 KiB pages through page tables */
    if (base & 0xFFF) { kfree(p); snprintf(err, ecap, "Image base 0x%08x is not page aligned.", (uint32_t)base); return -1; }
    p->frames = kmalloc_aligned_low(size, 4096);
    if (!p->frames) { kfree(p); snprintf(err, ecap, "Not enough memory to load the program."); return -1; }
    memset(p->frames, 0, size);
    p->pagedir = paging_new_dir();
    uint32_t pde_first = (uint32_t)base >> 22, pde_last = (uint32_t)(base + size - 1) >> 22;
    for (uint32_t pd = pde_first; pd <= pde_last && p->nptabs < (int)ARRAY_LEN(p->ptabs); pd++) {
        uint32_t *pt = kmalloc_aligned_low(4096, 4096);
        memset(pt, 0, 4096);
        p->ptabs[p->nptabs++] = pt;
        p->pagedir[pd] = (uint32_t)pt | 0x07;
    }
    for (uint32_t off = 0; off < size; off += 4096) {
        uint32_t va = (uint32_t)base + off;
        uint32_t *pt = (uint32_t *)(p->pagedir[va >> 22] & ~0xFFFu);
        pt[(va >> 12) & 1023] = ((uint32_t)p->frames + off) | 0x07;
    }
    p->space = (uintptr_t)p->pagedir;
    img = p->frames;
#endif
    p->base = base; p->size = size; p->entry = pi.entry;
    if (pi.dir_size[2]) { p->res_rva = pi.dir_rva[2]; p->res_size = pi.dir_size[2]; }
    /* headers + sections, then relocations */
    pe_load_image(n->data, n->size, false, img, size);
    if (has_reloc) pe_relocate(img, size, &pi, (int64_t)(base - pref));
    /* the program is module 0; DLLs it imports from files are loaded after it */
    w32_mod_t *me = kzalloc(sizeof *me);
    strlcpy(me->path, p->path, sizeof me->path); strlcpy(me->name, path_basename(p->path), sizeof me->name);
    me->base = base; me->size = size; me->entry = pi.entry; me->img = img; me->refs = 1; me->inited = true; me->is_exe = true;
    set_mod_dirs(me, &pi);
    p->mods[p->nmods++] = me;
#ifdef __x86_64__
    p->dll_next = wow ? (base + size + 0xFFFF) & ~(uintptr_t)0xFFFF : DLL_BASE64;
#else
    p->dll_next = (base + size + 0xFFFF) & ~(uintptr_t)0xFFFF;
#endif
    int unresolved = resolve_imports(p, img, size, &pi, 0, NULL);
    /* TLS */
    p->tls_array = wow ? kzalloc_low(64 * sizeof(uintptr_t)) : kzalloc(64 * sizeof(uintptr_t));
    pe_tls_t tls;
    if (pe_tls(img, size, &pi, base, &tls)) {                     /* its addresses were relocated already */
        p->tls_block = wow ? kzalloc_low(tls.data_len + tls.zero_fill + 16) : kzalloc(tls.data_len + tls.zero_fill + 16);
        if (tls.data_len) memcpy(p->tls_block, img + tls.data_off, tls.data_len);
        if (tls.index_off != 0xFFFFFFFFu) *(uint32_t *)(img + tls.index_off) = 0;
        p->tls_array[0] = (uintptr_t)p->tls_block;
        p->tls_callbacks = (uintptr_t)tls.callbacks;
    }
    build_args(p);
    /* PEB */
    p->peb = wow ? kzalloc_low(4096) : kzalloc(4096);
    if (!p->peb) { free_proc(p); snprintf(err, ecap, "Not enough memory to load the program."); return -1; }
#ifdef __x86_64__
    ((uint64_t *)p->peb)[0x10 / 8] = base;
    ((uint64_t *)p->peb)[0x30 / 8] = 0x00ABC000;   /* process heap pseudo handle */
#else
    ((uint32_t *)p->peb)[0x08 / 4] = (uint32_t)base;
    ((uint32_t *)p->peb)[0x18 / 4] = 0x00ABC000;
#endif
#ifdef __x86_64__
    if (wow) wow_process_init(p);                      /* 32-bit PEB, argument arrays, TLS array */
#endif
    /* task */
    char tname[48]; strlcpy(tname, path_basename(p->path), sizeof tname);
    uint32_t stack = (uint32_t)MAX(MIN(pi.stack_reserve, 2ull * 1024 * 1024), 256ull * 1024);
    task_t *t = wow ? task_create_low(tname, pe_main, p, stack) : task_create(tname, pe_main, p, stack);
    if (!t) { free_proc(p); snprintf(err, ecap, "Not enough memory to start the program."); return -1; }
    t->kind = 2; t->proc = p; t->cr3 = p->space; t->console = con;
    p->pid = t->pid;
    p->teb = w32_new_teb(p, t);
    t->teb = (uintptr_t)p->teb;
    p->task = t; p->threads = 1;
    dll_search_reset_pid(p->pid);
    procs[slot] = p;
    klog("w32: loaded %s (%s) at 0x%llx (%u KB, %s, %d unresolved imports) as pid %d", p->path, wow ? "x86, WoW64" : ARCH_NAME, (unsigned long long)base, size / 1024, p->gui ? "GUI" : "console", unresolved, t->pid);
    return t->pid;
}
int pe_proc_list(int *pids, int max) { int n = 0; for (int i = 0; i < 64 && n < max; i++) if (procs[i]) pids[n++] = procs[i]->pid; return n; }
