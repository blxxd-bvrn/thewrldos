/* Physical memory discovery, paging and the kernel heap.
 * x86: 4 MiB pages identity-map all 4 GiB. x64: the boot stub's tables identity-map
 * the first 4 GiB with 2 MiB pages; Win32 processes get private address spaces. */
#include "kernel.h"
#include "bootinfo.h"
#include "fbmap.h"

extern uint8_t kernel_end[];
#ifndef __x86_64__
static uint32_t page_dir[1024] __attribute__((aligned(4096)));
#endif
static uintptr_t heap_start, heap_end;
static uint64_t heap_used, heap_total; static uint64_t phys_total;
static uint64_t identity_limit = 0x100000000ull;      /* low 4 GiB are always identity-mapped */

/* ---------- heap: address-ordered block list with coalescing ---------- */
typedef struct block {
    uint64_t size;          /* total size including header (64-bit: heaps past 4 GiB) */
    uint32_t magic;         /* 0xF2EE / 0xA110C */
    uint32_t rsvd;
    struct block *next, *prev;
#ifndef __x86_64__
    uint64_t pad;           /* keep the header 32 bytes so hand-outs stay 16-aligned */
#endif
} block_t;
#define HDR sizeof(block_t)
#define MAGIC_FREE 0xF2EEF2EE
#define MAGIC_USED 0xA110CA7E
static block_t *heap_first;
static block_t *heap_rover;       /* next-fit cursor over the whole heap */
static block_t *heap_low_rover;   /* next-fit cursor restricted to RAM below 4 GiB */
#define HEAP_LOW_LIMIT 0x100000000ull

/* Keep every cursor pointing at a live block when blocks are coalesced: if
 * `old` disappears into `rep`, a cursor aimed at it moves to `rep`. */
static void rovers_replace(block_t *old, block_t *rep) {
    if (heap_rover == old) heap_rover = rep;
    if (heap_low_rover == old) heap_low_rover = rep;
}
static void rovers_reset(void) { heap_rover = heap_low_rover = heap_first; }

static void heap_init(uintptr_t start, uintptr_t end) {
    start = (start + 15) & ~(uintptr_t)15;
    heap_start = start; heap_end = end; heap_total = end - start;
    heap_first = (block_t *)start;
    heap_first->size = end - start;
    heap_first->magic = MAGIC_FREE;
    heap_first->next = heap_first->prev = NULL;
    rovers_reset();
}

/* Marks [p, p + n) of the heap as one allocated block (memory already in use
 * there, such as the initrd, or a reserved hole the heap must never hand out).
 * Works with any number of existing blocks: splits the free block that contains
 * the range into free-before / used / free-after. */
static void *heap_reserve(uintptr_t p, uint64_t n) {
    uintptr_t s = p & ~(uintptr_t)15;
    uint64_t need = (n + HDR + 15) & ~(uint64_t)15;
    for (block_t *b = heap_first; b; b = b->next) {
        uintptr_t bs = (uintptr_t)b, be = bs + b->size;
        if (b->magic != MAGIC_FREE || s < bs + HDR || s + need > be) continue;
        uint64_t front = s - bs, rest = be - (s + need);
        block_t *used = (block_t *)s;
        if (front < HDR + 64) { s = bs; need += front; front = 0; used = b; }
        if (rest < HDR + 64) { need += rest; rest = 0; }
        used->size = need; used->magic = MAGIC_USED;
        if (front) {
            b->size = front;
            used->next = b->next; used->prev = b;
            if (b->next) b->next->prev = used;
            b->next = used;
        } else {
            used->next = b->next; used->prev = b->prev;
            if (b->prev) b->prev->next = used; else heap_first = used;
            if (b->next) b->next->prev = used;
        }
        if (rest) {
            block_t *t = (block_t *)(s + need);
            t->size = rest; t->magic = MAGIC_FREE;
            t->next = used->next; t->prev = used;
            if (used->next) used->next->prev = t;
            used->next = t;
        }
        heap_used += need;
        rovers_reset();
        return (void *)(s + HDR);
    }
    return NULL;
}

/* Next-fit search restricted to blocks whose allocation fits below 4 GiB.
 * DMA buffers (USB, network, GPU) need 32-bit physical addresses, so low
 * memory is always tried before high RAM; using a low rover keeps this O(1)
 * even when the heap spans 127 GiB. */
static block_t *heap_find_low(uint32_t need) {
    if (!heap_first) return NULL;
    block_t *start = heap_low_rover ? heap_low_rover : heap_first;
    if ((uintptr_t)start >= HEAP_LOW_LIMIT) start = heap_first;
    if ((uintptr_t)start >= HEAP_LOW_LIMIT) return NULL;
    block_t *b = start;
    bool wrapped = false;
    for (;;) {
        if (!b || (uintptr_t)b >= HEAP_LOW_LIMIT) {
            if (wrapped) return NULL;
            wrapped = true;
            b = heap_first;
            if (!b || (uintptr_t)b >= HEAP_LOW_LIMIT || b == start) return NULL;
            continue;
        }
        if (b->magic == MAGIC_FREE && b->size >= need && (uint64_t)(uintptr_t)b + need <= HEAP_LOW_LIMIT) return b;
        block_t *nx = b->next;
        if (!nx || (uintptr_t)nx >= HEAP_LOW_LIMIT) {
            if (wrapped) return NULL;
            wrapped = true;
            b = heap_first;
            if (!b || (uintptr_t)b >= HEAP_LOW_LIMIT || b == start) return NULL;
            continue;
        }
        b = nx;
        if (wrapped && b == start) return NULL;
    }
}
/* Fallback next-fit over the whole address-ordered list (high RAM, or a large
 * allocation that has to cross the 4 GiB boundary). */
static block_t *heap_find_any(uint32_t need) {
    if (!heap_first) return NULL;
    block_t *start = heap_rover ? heap_rover : heap_first;
    block_t *b = start;
    do {
        if (b->magic == MAGIC_FREE && b->size >= need) return b;
        b = b->next ? b->next : heap_first;
    } while (b != start);
    return NULL;
}
static void *heap_take(block_t *b, uint32_t need) {
    if (b->size - need >= HDR + 64) {
        block_t *nb = (block_t *)((uint8_t *)b + need);
        nb->size = b->size - need; nb->magic = MAGIC_FREE;
        nb->next = b->next; nb->prev = b;
        if (b->next) b->next->prev = nb;
        b->next = nb; b->size = need;
    }
    b->magic = MAGIC_USED;
    heap_used += b->size;
    block_t *next = b->next ? b->next : heap_first;
    heap_rover = next;
    if ((uintptr_t)b < HEAP_LOW_LIMIT) {
        heap_low_rover = ((uintptr_t)next < HEAP_LOW_LIMIT) ? next : NULL;
    }
    task_t *t = task_current(); if (t) t->mem_bytes += b->size;
    return (uint8_t *)b + HDR;
}
void *kmalloc(size_t n) {
    if (!n) n = 1;
    if (n > 0x7FFF0000u) { klog("kmalloc: refusing %u MB", (uint32_t)(n >> 20)); return NULL; }
    uint32_t need = (n + HDR + 15) & ~15u;
    uintptr_t f = irq_save();
    block_t *b = heap_find_low(need);
    if (!b) b = heap_find_any(need);
    if (!b) {
        irq_restore(f);
        klog("kmalloc: out of memory (%u bytes, from %p)", (uint32_t)n, __builtin_return_address(0));
        return NULL;
    }
    void *p = heap_take(b, need);
    irq_restore(f);
    return p;
}
void kfree(void *p) {
    if (!p) return;
    block_t *b = (block_t *)((uint8_t *)p - HDR);
    if (b->magic != MAGIC_USED) { klog("kfree: bad pointer %p (from %p)", p, __builtin_return_address(0)); return; }
    uintptr_t f = irq_save();
    b->magic = MAGIC_FREE;
    heap_used -= b->size;
    task_t *t = task_current(); if (t && t->mem_bytes >= b->size) t->mem_bytes -= b->size;
    if (b->next && b->next->magic == MAGIC_FREE && (uint8_t *)b + b->size == (uint8_t *)b->next) {
        block_t *n = b->next;
        rovers_replace(n, b);
        b->size += n->size; b->next = n->next; if (n->next) n->next->prev = b;
    }
    if (b->prev && b->prev->magic == MAGIC_FREE && (uint8_t *)b->prev + b->prev->size == (uint8_t *)b) {
        block_t *pv = b->prev;
        rovers_replace(b, pv);
        pv->size += b->size; pv->next = b->next; if (b->next) b->next->prev = pv;
    }
    irq_restore(f);
}
void *kzalloc(size_t n) { void *p = kmalloc(n); if (p) memset(p, 0, n); return p; }
/* Process page tables and images are referenced through 32-bit fields (Win32 /
 * WOW64), so they must live below 4 GiB even when the kernel heap spans high
 * RAM. Allocate only from free blocks entirely inside the first 4 GiB. */
void *kmalloc_low(size_t n) {
    if (!n) n = 1;
    if (n > 0x7FFF0000u) return NULL;
    uint32_t need = (n + HDR + 15) & ~15u;
    uintptr_t f = irq_save();
    block_t *b = heap_find_low(need);
    if (!b) { irq_restore(f); return NULL; }
    void *p = heap_take(b, need);
    irq_restore(f);
    return p;
}
void *kzalloc_low(size_t n) { void *p = kmalloc_low(n); if (p) memset(p, 0, n); return p; }
static void *krealloc_impl(void *p, size_t n, bool low) {
    if (!p) return low ? kmalloc_low(n) : kmalloc(n);
    block_t *b = (block_t *)((uint8_t *)p - HDR);
    size_t old = b->size - HDR;
    if (old >= n) return p;
    void *q = low ? kmalloc_low(n) : kmalloc(n);
    if (!q) return NULL;
    memcpy(q, p, old);
    kfree(p);
    return q;
}
void *krealloc(void *p, size_t n) { return krealloc_impl(p, n, false); }
void *krealloc_low(void *p, size_t n) { return krealloc_impl(p, n, true); }
void *kmalloc_aligned(size_t n, size_t align) {
    uint8_t *raw = kmalloc(n + align + 8);
    if (!raw) return NULL;
    uintptr_t a = ((uintptr_t)raw + 8 + align - 1) & ~(uintptr_t)(align - 1);
    ((uintptr_t *)a)[-1] = (uintptr_t)raw;
    return (void *)a;
}
void *kmalloc_aligned_low(size_t n, size_t align) {
    uint8_t *raw = kmalloc_low(n + align + 8);
    if (!raw) return NULL;
    uintptr_t a = ((uintptr_t)raw + 8 + align - 1) & ~(uintptr_t)(align - 1);
    ((uintptr_t *)a)[-1] = (uintptr_t)raw;
    return (void *)a;
}
size_t kmalloc_usable(void *p) {
    if (!p) return 0;
    block_t *b = (block_t *)((uint8_t *)p - HDR);
    return b->magic == MAGIC_USED ? b->size - HDR : 0;
}
void kfree_aligned(void *p) { if (p) kfree((void *)((uintptr_t *)p)[-1]); }
uint64_t mm_total(void) { return heap_total; }
uint64_t mm_used(void) { return heap_used; }
uint64_t mm_phys_total(void) { return phys_total; }
uint64_t mm_identity_limit(void) { return identity_limit; }

/* ---------- paging ---------- */
static bool pat_checked, pat_wc;
static bool framebuffer_pat(void) {
    if (pat_checked) return pat_wc;
    pat_checked = true;
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(d & (1u << 16)) || !(d & (1u << 5))) return false;
    uintptr_t flags = irq_save();
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x277));
    lo = (lo & ~0xFF00u & ~0xFF000000u) | 0x0100u; /* PA1 = WC, PA3 = UC */
    __asm__ volatile("wbinvd; wrmsr" :: "c"(0x277), "a"(lo), "d"(hi) : "memory");
    pat_wc = true; irq_restore(flags); return true;
}
void mm_init_pat(void) { (void)framebuffer_pat(); }
#ifdef __x86_64__
extern uint64_t boot_pml4[512], boot_pdpt[512], boot_pd[2048];
uintptr_t paging_kernel_root(void) { return (uintptr_t)boot_pml4; }
static void flush_tlb(void) { uintptr_t cr3; __asm__ volatile("mov %%cr3,%0; mov %0,%%cr3" : "=r"(cr3) :: "memory"); }
/* device registers (MMIO) must not be cached: set PCD|PWT on the 2 MiB page */
void paging_set_uncached(uintptr_t addr) {
    if (addr >= 0x100000000ull) return;
    boot_pd[addr >> 21] = fbmap_cache_bits(boot_pd[addr >> 21], false);
    flush_tlb();
}
/* The framebuffer is written far more than it is read: mark its page as
 * write-combining (PAT entry 1) so full-screen composites leave the CPU in
 * bursts instead of one uncached store at a time. */
void paging_set_wc(uintptr_t addr, uint32_t size) {
    if (addr >= 0x100000000ull) return;
    uint64_t end = (uint64_t)addr + size;
    if (end > 0x100000000ull) end = 0x100000000ull;
    bool wc = framebuffer_pat(); bool changed = false;
    uintptr_t flags = irq_save();
    for (uint64_t a = addr & ~0x1FFFFFull; a < end; a += 0x200000)
        if (boot_pd[a >> 21] != fbmap_cache_bits(boot_pd[a >> 21], wc)) changed = true;
    if (changed) __asm__ volatile("wbinvd" ::: "memory");
    for (uint64_t a = addr & ~0x1FFFFFull; a < end; a += 0x200000)
        boot_pd[a >> 21] = fbmap_cache_bits(boot_pd[a >> 21], wc);
    flush_tlb();
    irq_restore(flags);
}
/* A dedicated supervisor-only window for every x64 framebuffer, including
 * apertures above 4 GiB. Application mappings must not shadow low framebuffer
 * addresses. Static tables are inherited by later process roots; high RAM
 * allocation is not enabled. Maximum framebuffer aperture is 256 MiB. */
static uint64_t framebuffer_pdpt[512] __attribute__((aligned(4096)));
static uint64_t framebuffer_pd[512] __attribute__((aligned(4096)));
static unsigned physical_bits(void) {
    uint32_t a,b,c,d;
    __asm__ volatile("cpuid" : "=a"(a),"=b"(b),"=c"(c),"=d"(d) : "a"(0x80000000u),"c"(0));
    if(a<0x80000008u)return 36;
    __asm__ volatile("cpuid" : "=a"(a),"=b"(b),"=c"(c),"=d"(d) : "a"(0x80000008u),"c"(0));
    return a&255;
}
uintptr_t paging_map_framebuffer(uint64_t physical, uint32_t size, bool *wc) {
    if (wc) *wc = false;
    mmio_plan_t plan;
    if (!mmio_plan(physical,size,256u*1024*1024,physical_bits(),&plan)) return 0;
    uint64_t end = physical + size;
    bool combined = framebuffer_pat();
    if (physical < 0x100000000ull) paging_set_wc((uintptr_t)physical,
        end > 0x100000000ull ? (uint32_t)(0x100000000ull - physical) : size);
    if (wc) *wc = combined;
    uintptr_t flags = irq_save();
    memset(framebuffer_pdpt, 0, sizeof framebuffer_pdpt); memset(framebuffer_pd, 0, sizeof framebuffer_pd);
    for (unsigned i = 0; i < plan.pages; i++) framebuffer_pd[i] = fbmap_cache_bits((plan.base + (uint64_t)i * 0x200000) | 0x83, combined);
    framebuffer_pdpt[0] = (uintptr_t)framebuffer_pd | 3;
    boot_pml4[256] = (uintptr_t)framebuffer_pdpt | 3;
    flush_tlb(); irq_restore(flags);
    return (uintptr_t)(0xFFFF800000000000ull + plan.offset);
}
/* Device registers never use WC. A separate bounded supervisor window is
 * installed before any process roots are cloned, then populated on demand. */
static uint64_t mmio_pdpt[512] __attribute__((aligned(4096)));
static uint64_t mmio_pd[512] __attribute__((aligned(4096)));
static struct { uint64_t physical; uint32_t pages, first; } mmio_maps[64];
static unsigned mmio_count,mmio_pages;
uintptr_t paging_map_mmio(uint64_t physical,uint32_t size) {
    mmio_plan_t plan;if(!mmio_plan(physical,size,16u*1024*1024,physical_bits(),&plan))return 0;
    if(physical<0x100000000ull)
        for(uint64_t a=plan.base;a<physical+size&&a<0x100000000ull;a+=0x200000)paging_set_uncached(a);
    if(physical+size<=0x100000000ull) {
        return (uintptr_t)physical;
    }
    uintptr_t flags=irq_save();
    for(unsigned i=0;i<mmio_count;i++)if(mmio_maps[i].physical==plan.base&&mmio_maps[i].pages>=plan.pages) {
        uintptr_t result=0xFFFF808000000000ull+(uint64_t)mmio_maps[i].first*0x200000+plan.offset;
        irq_restore(flags);return result;
    }
    if(mmio_count==ARRAY_LEN(mmio_maps)||plan.pages>512-mmio_pages){irq_restore(flags);return 0;}
    unsigned first=mmio_pages;
    for(unsigned i=0;i<plan.pages;i++)mmio_pd[first+i]=fbmap_cache_bits((plan.base+(uint64_t)i*0x200000)|0x83,false);
    mmio_maps[mmio_count].physical=plan.base;mmio_maps[mmio_count].pages=plan.pages;mmio_maps[mmio_count++].first=first;
    mmio_pages+=plan.pages;flush_tlb();irq_restore(flags);
    return 0xFFFF808000000000ull+(uint64_t)first*0x200000+plan.offset;
}
/* Private address spaces for Win32 programs. Each has its own PML4 and PDPT;
 * page directories are shared with the kernel (identity 0..4 GiB) until a 2 MiB
 * page inside one is replaced, then that directory is copied. Tables are
 * remembered so the space can be freed. */
typedef struct { uint64_t *pml4; void *tables[192]; int ntables; } vmspace_t;
static vmspace_t spaces[64];
static uint64_t *new_table(vmspace_t *v, const uint64_t *copy) {
    if (v->ntables >= 192) return NULL;
    uint64_t *t = kmalloc_aligned_low(4096, 4096);   /* process tables stay < 4 GiB */
    if (!t) return NULL;
    if (copy) memcpy(t, copy, 4096); else memset(t, 0, 4096);
    v->tables[v->ntables++] = t;
    return t;
}
static vmspace_t *space_of(uintptr_t root) { for (int i = 0; i < 64; i++) if (spaces[i].pml4 && (uintptr_t)spaces[i].pml4 == root) return &spaces[i]; return NULL; }
static bool owned(vmspace_t *v, const void *t) { for (int i = 0; i < v->ntables; i++) if (v->tables[i] == t) return true; return false; }
uintptr_t vm_space_new(void) {
    vmspace_t *v = NULL;
    for (int i = 0; i < 64; i++) if (!spaces[i].pml4) { v = &spaces[i]; break; }
    if (!v) return 0;
    v->ntables = 0;
    uint64_t *pml4 = new_table(v, boot_pml4);
    uint64_t *pdpt = new_table(v, boot_pdpt);
    if (!pml4 || !pdpt) { for (int i = 0; i < v->ntables; i++) kfree_aligned(v->tables[i]); return 0; }
    pml4[0] = (uintptr_t)pdpt | 7;
    v->pml4 = pml4;
    return (uintptr_t)pml4;
}
bool vm_map_2m(uintptr_t root, uint64_t va, uintptr_t pa) {
    vmspace_t *v = space_of(root);
    if (!v || (va >> 39) != 0 || (va & 0x1FFFFF) || (pa & 0x1FFFFF)) return false;   /* first 512 GiB only */
    uint64_t *pdpt = (uint64_t *)(uintptr_t)(v->pml4[0] & ~0xFFFull);
    int gi = (va >> 30) & 511, di = (va >> 21) & 511;
    uint64_t *pd = (pdpt[gi] & 1) ? (uint64_t *)(uintptr_t)(pdpt[gi] & ~0xFFFull) : NULL;
    if (!pd || !owned(v, pd)) {                         /* shared kernel directory, or none: make a private one */
        pd = new_table(v, pd);
        if (!pd) return false;
        pdpt[gi] = (uintptr_t)pd | 7;
    }
    pd[di] = pa | 0x87;                                  /* present, writable, user, 2 MiB */
    if (root == ({ uintptr_t c; __asm__ volatile("mov %%cr3,%0" : "=r"(c)); c; })) flush_tlb();
    return true;
}
/* map one 4 KiB page; a 2 MiB page that was there (the kernel's identity map) is replaced */
bool vm_map_4k(uintptr_t root, uint64_t va, uintptr_t pa) {
    vmspace_t *v = space_of(root);
    if (!v || (va >> 39) != 0 || (va & 0xFFF) || (pa & 0xFFF)) return false;
    uint64_t *pdpt = (uint64_t *)(uintptr_t)(v->pml4[0] & ~0xFFFull);
    int gi = (va >> 30) & 511, di = (va >> 21) & 511, ti = (va >> 12) & 511;
    uint64_t *pd = (pdpt[gi] & 1) ? (uint64_t *)(uintptr_t)(pdpt[gi] & ~0xFFFull) : NULL;
    if (!pd || !owned(v, pd)) {
        pd = new_table(v, pd);
        if (!pd) return false;
        pdpt[gi] = (uintptr_t)pd | 7;
    }
    uint64_t *pt = ((pd[di] & 1) && !(pd[di] & 0x80)) ? (uint64_t *)(uintptr_t)(pd[di] & ~0xFFFull) : NULL;
    if (!pt || !owned(v, pt)) {
        pt = new_table(v, NULL);
        if (!pt) return false;
        pd[di] = (uintptr_t)pt | 7;
    }
    pt[ti] = pa | 7;                                     /* present, writable, user */
    if (root == ({ uintptr_t c; __asm__ volatile("mov %%cr3,%0" : "=r"(c)); c; })) flush_tlb();
    return true;
}
void vm_space_free(uintptr_t root) {
    vmspace_t *v = space_of(root);
    if (!v) return;
    for (int i = 0; i < v->ntables; i++) kfree_aligned(v->tables[i]);
    v->ntables = 0; v->pml4 = NULL;
}
static void paging_init(void) {
    mmio_pdpt[0]=(uintptr_t)mmio_pd|3;boot_pml4[257]=(uintptr_t)mmio_pdpt|3;flush_tlb();
}
#else
uint32_t *paging_kernel_dir(void) { return page_dir; }
uintptr_t paging_kernel_root(void) { return (uintptr_t)page_dir; }
uint32_t *paging_new_dir(void) {
    uint32_t *d = kmalloc_aligned_low(4096, 4096);
    memcpy(d, page_dir, 4096);
    return d;
}
/* device registers (MMIO) must not be cached: set PCD|PWT on the 4 MiB page */
void paging_set_uncached(uintptr_t addr) {
    page_dir[addr >> 22] = fbmap_cache_bits(page_dir[addr >> 22], false);
    uint32_t cr3; __asm__ volatile("mov %%cr3,%0; mov %0,%%cr3" : "=r"(cr3) :: "memory");
}
void paging_set_wc(uintptr_t addr, uint32_t size) {
    uint64_t end = (uint64_t)addr + size; if (end > 0x100000000ull) end = 0x100000000ull;
    bool wc = framebuffer_pat(); bool changed = false; uintptr_t flags = irq_save();
    for (uint64_t a = (uint64_t)addr & ~0x3FFFFFull; a < end; a += 0x400000)
        if (page_dir[a >> 22] != (uint32_t)fbmap_cache_bits(page_dir[a >> 22], wc)) changed = true;
    if (changed) __asm__ volatile("wbinvd" ::: "memory");
    for (uint64_t a = (uint64_t)addr & ~0x3FFFFFull; a < end; a += 0x400000)
        page_dir[a >> 22] = fbmap_cache_bits(page_dir[a >> 22], wc);
    uint32_t cr3; __asm__ volatile("mov %%cr3,%0; mov %0,%%cr3" : "=r"(cr3) :: "memory");
    irq_restore(flags);
}
uintptr_t paging_map_framebuffer(uint64_t physical, uint32_t size, bool *wc) {
    if (wc) *wc = false;
    if (!physical || !size || size > 256u * 1024 * 1024 || physical + size < physical || physical + size > 0x100000000ull) return 0;
    paging_set_wc((uintptr_t)physical, size); if (wc) *wc = pat_wc;
    return (uintptr_t)physical;
}
uintptr_t paging_map_mmio(uint64_t physical,uint32_t size) {
    if(!physical||!size||size>16u*1024*1024||physical+size<physical||physical+size>0x100000000ull)return 0;
    for(uint64_t a=physical&~0x3FFFFFull;a<physical+size;a+=0x400000)paging_set_uncached(a);
    return (uintptr_t)physical;
}
void paging_free_dir(uint32_t *d) { if (d && d != page_dir) kfree_aligned(d); }

static void paging_init(void) {
    for (int i = 0; i < 1024; i++) page_dir[i] = (i << 22) | 0x83;  /* present, rw, 4 MiB */
    uint32_t cr4; __asm__ volatile("mov %%cr4,%0" : "=r"(cr4));
    cr4 |= 0x10;                                                    /* PSE */
    __asm__ volatile("mov %0,%%cr4" :: "r"(cr4));
    __asm__ volatile("mov %0,%%cr3" :: "r"(page_dir));
    uint32_t cr0; __asm__ volatile("mov %%cr0,%0" : "=r"(cr0));
    cr0 |= 0x80000000u;  /* PG */
    cr0 &= ~(1u << 2);   /* EM off: use the x87 FPU */
    cr0 |= (1u << 1) | (1u << 5);
    __asm__ volatile("mov %0,%%cr0" :: "r"(cr0));
    __asm__ volatile("fninit");
}
#endif

/* the initrd's files now live in the VFS: free the archive */
uint8_t *initrd_data;
uint32_t initrd_size;
static uint32_t initrd_full_size;
void mm_release_initrd(void) {
    if (!initrd_data) return;
    klog("memory: %u KB initrd archive freed after unpacking", initrd_full_size / 1024);
    kfree(initrd_data);
    initrd_data = NULL; initrd_size = 0;
}
/* Gives the part of the initrd before `upto` back to the heap while it is unpacked (its
 * files have been copied out), so unpacking needs little more memory than the archive. The
 * initrd's block shrinks from the front; its new header goes into the consumed bytes. */
void mm_initrd_consumed(const uint8_t *upto) {
    if (!initrd_data || upto <= initrd_data || upto > initrd_data + initrd_size) return;
    uint32_t k = (uint32_t)(upto - initrd_data) & ~15u;
    uintptr_t f = irq_save();
    block_t *b = (block_t *)(initrd_data - HDR);
    if (b->magic != MAGIC_USED || k < 2 * HDR + 64 || b->size < k + HDR + 64) { irq_restore(f); return; }
    block_t *nb = (block_t *)((uint8_t *)b + k), *next = b->next;
    nb->size = b->size - k; nb->magic = MAGIC_USED; nb->next = next; nb->prev = b;
    if (next) next->prev = nb;
    b->size = k; b->magic = MAGIC_FREE; b->next = nb;
    heap_used -= k;
    if (b->prev && b->prev->magic == MAGIC_FREE && (uint8_t *)b->prev + b->prev->size == (uint8_t *)b) {
        block_t *pv = b->prev;
        rovers_replace(b, pv);
        pv->size += b->size; pv->next = nb; nb->prev = pv;
    }
    initrd_data += k; initrd_size -= k;
    irq_restore(f);
}
uintptr_t w32_dll_area; uint32_t w32_dll_area_size;
bool boot_verbose, boot_safe_mode, boot_force_lapic, boot_nosmp;

/* The heap may span up to 384 GiB: PML4[0] with 1 GiB pages covers 512 GiB. */
#define MM_MAX_RAM (384ull * 1024 * 1024 * 1024)
#ifdef __x86_64__
/* Page directories for RAM above the boot stub's 4 GiB identity map, one per
 * GiB up to 384 GiB. Static so they need no heap allocation before the heap
 * exists, and 2 MiB pages so no 1 GiB-page CPU support is required. */
static uint64_t high_pd[384 * 512] __attribute__((aligned(4096)));
#endif
/* mem=230M / mem=64G: a boot-time cap on the usable heap (default: all real RAM). */
static uint64_t parse_memcap(const char *s) {
    uint64_t v = 0;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (uint64_t)(*s - '0'); s++; }
    if (*s == 'k' || *s == 'K') v <<= 10;
    else if (*s == 'm' || *s == 'M') v <<= 20;
    else if (*s == 'g' || *s == 'G') v <<= 30;
    return v;
}
/* Reserved holes (ACPI, runtime services, the PCI aperture) inside the heap's
 * range become allocated blocks so the linear heap never hands them out. */
static bool mm_is_ram(uint64_t a, uint64_t n) {
    for (int i = 0; i < bootinfo.mmap_count; i++) {
        const boot_mmap_t *e = &bootinfo.mmap[i];
        if (e->type == 1 && a >= e->addr && a + n <= e->addr + e->len) return true;
    }
    return false;
}
static void heap_emit_region(block_t **last, uint64_t s, uint64_t en, uintptr_t mod_start, uintptr_t mod_end) {
    /* The original module must remain untouched until its copy completes. */
    if (mod_start < mod_end && mod_start < en && mod_end > s) {
        if (s < mod_start) heap_emit_region(last, s, MIN(en, (uint64_t)mod_start), 0, 0);
        if (en > mod_end) heap_emit_region(last, MAX(s, (uint64_t)mod_end), en, 0, 0);
        return;
    }
    s = (s + 15) & ~15ull;
    en &= ~15ull;
    if (en <= s || en - s < HDR + 64) return;
    block_t *b = (block_t *)(uintptr_t)s;
    b->size = en - s; b->magic = MAGIC_FREE;
    b->prev = *last; b->next = NULL;
    if (*last) (*last)->next = b; else heap_first = b;
    *last = b;
    heap_total += b->size;
}
static void heap_init_regions(uintptr_t lowest, uint64_t top, uintptr_t mod_start, uintptr_t mod_end) {
    /* A reserved hole is not writable allocator storage. Build free blocks only
     * in RAM, merge overlapping map entries, and let reserved ranges win. */
    if (!bootinfo.mmap_count) { heap_init(lowest, top); return; }
    /* Both available and reserved intervals are address-ordered before any
     * subtraction. Overlapping reserved entries then naturally coalesce by the
     * advancing start position. */
    for (int i = 1; i < bootinfo.mmap_count; i++) {
        boot_mmap_t e = bootinfo.mmap[i];
        int j = i - 1;
        while (j >= 0 && bootinfo.mmap[j].addr > e.addr) { bootinfo.mmap[j + 1] = bootinfo.mmap[j]; j--; }
        bootinfo.mmap[j + 1] = e;
    }
    uint64_t rs[192], re[192];
    int n = 0;
    for (int i = 0; i < bootinfo.mmap_count && n < 192; i++) {
        const boot_mmap_t *e = &bootinfo.mmap[i];
        if (e->type != 1) continue;
        uint64_t s = e->addr, en = e->addr + e->len;
        if (en <= lowest || s >= top) continue;
        if (s < lowest) s = lowest;
        if (en > top) en = top;
        if (en > s) { rs[n] = s; re[n] = en; n++; }
    }
    for (int i = 1; i < n; i++) {
        uint64_t s = rs[i], e = re[i];
        int j = i - 1;
        while (j >= 0 && rs[j] > s) { rs[j + 1] = rs[j]; re[j + 1] = re[j]; j--; }
        rs[j + 1] = s; re[j + 1] = e;
    }
    int merged = 0;
    for (int i = 0; i < n; i++) {
        if (merged && rs[i] <= re[merged - 1]) {
            if (re[i] > re[merged - 1]) re[merged - 1] = re[i];
        } else { rs[merged] = rs[i]; re[merged] = re[i]; merged++; }
    }
    heap_start = lowest; heap_end = top; heap_total = 0;
    heap_first = heap_rover = heap_low_rover = NULL;
    block_t *last = NULL;
    for (int i = 0; i < merged; i++) {
        uint64_t s = rs[i], en = re[i];
        for (int j = 0; j < bootinfo.mmap_count && s < en; j++) {
            const boot_mmap_t *e = &bootinfo.mmap[j];
            if (e->type == 1) continue;
            uint64_t es = e->addr, ee = e->addr + e->len;
            if (ee <= s || es >= en) continue;
            if (es > s) heap_emit_region(&last, s, MIN(en, es), mod_start, mod_end);
            if (ee > s) s = ee;
        }
        if (s < en) heap_emit_region(&last, s, en, mod_start, mod_end);
    }
    rovers_reset();
    if (!heap_first) heap_start = heap_end = lowest;
}

static void heap_reinsert_source(uintptr_t start, uintptr_t end, uintptr_t lowest, uint64_t top) {
    if (start >= end || !mm_is_ram(start, end - start)) return;
    uint64_t s = MAX((uint64_t)start, (uint64_t)lowest), en = MIN((uint64_t)end, top);
    s = (s + 15) & ~15ull; en &= ~15ull;
    if (en <= s || en - s < HDR + 64) return;
    block_t *b = (block_t *)(uintptr_t)s;
    block_t *prev = NULL, *next = heap_first;
    while (next && (uintptr_t)next < s) { prev = next; next = next->next; }
    /* The range was excluded during construction; overlap means something is
     * already using it, so leave it out rather than corrupting either block. */
    if ((prev && (uintptr_t)prev + prev->size > s) || (next && (uintptr_t)next < en)) return;
    b->size = en - s; b->magic = MAGIC_FREE; b->prev = prev; b->next = next;
    if (prev) prev->next = b; else heap_first = b;
    if (next) next->prev = b;
    heap_total += b->size;
    if (prev && (uintptr_t)prev + prev->size == s) {
        prev->size += b->size; prev->next = next; if (next) next->prev = prev; b = prev;
    }
    next = b->next;
    if (next && (uintptr_t)b + b->size == (uintptr_t)next) {
        b->size += next->size; b->next = next->next; if (b->next) b->next->prev = b;
    }
    rovers_reset();
}

void mm_init(void) {
    /* 4..16 MiB is reserved for Win32 process images; the kernel itself is loaded at 16 MiB */
    uintptr_t lowest = ((uintptr_t)kernel_end + 0xFFF) & ~(uintptr_t)0xFFF;
    if (lowest < 16 * 1024 * 1024) lowest = 16 * 1024 * 1024;
    uint64_t top = 64 * 1024 * 1024;
    uint64_t ramtop = 0;
    if (bootinfo.have_mem) phys_total = (uint64_t)(bootinfo.mem_upper + 1024) * 1024;
    if (bootinfo.mmap_count) {
        uint64_t best = 0, ramsz = 0;
        for (int i = 0; i < bootinfo.mmap_count; i++) {
            const boot_mmap_t *e = &bootinfo.mmap[i];
            if (e->type == 1 && e->addr >= 0x100000) {
                uint64_t end = e->addr + e->len;
                ramsz += e->len;
                if (end > ramtop) ramtop = end;
                if (e->addr < 0xF0000000ull) {
                    uint64_t e2 = end > 0xF0000000ull ? 0xF0000000ull : end;
                    if (e2 - e->addr > best) { best = e2 - e->addr; top = e2; }
                }
            }
        }
        if (ramsz) phys_total = ramsz;
        if (top > phys_total) phys_total = top;
    } else if (bootinfo.have_mem) { top = (bootinfo.mem_upper + 1024) * 1024; ramtop = top; }

    /* initrd module: copy it above the reserved window */
    uintptr_t kernel_top = lowest;
    uintptr_t mod_start = 0, mod_end = 0;
    if (bootinfo.module_count) {
        uint64_t s = bootinfo.modules[0].start, e = bootinfo.modules[0].end;
        if (e > s && (sizeof(uintptr_t) >= 8 || e <= 0xFFFFFFFFull)) {
            mod_start = (uintptr_t)s; mod_end = (uintptr_t)e;
            /* A low module must stay above the heap's initial reserved window.
             * A high x64 module is read after the high-RAM map is installed and
             * must not push the entire heap above 4 GiB. */
            if (mod_end > lowest) {
#ifdef __x86_64__
                if (mod_end <= 0x100000000ull) lowest = (mod_end + 0xFFF) & ~(uintptr_t)0xFFF;
#else
                lowest = (mod_end + 0xFFF) & ~(uintptr_t)0xFFF;
#endif
            }
        } else if (e > s) {
            klog("initrd: module at %llx is above this edition's address map, ignored", (unsigned long long)s);
        }
    }
#ifdef __x86_64__
    if (mod_end > 0x100000000ull && mod_end > ramtop) {
        klog("initrd: high module ends beyond the firmware memory map, ignored");
        mod_start = mod_end = 0;
    }
#endif
    uint64_t memcap = 0;
    if (bootinfo.cmdline) {
        const char *cmd = bootinfo.cmdline;
        if (strstr(cmd, "verbose")) boot_verbose = true;
        if (strstr(cmd, "safe")) boot_safe_mode = true;
        if (strstr(cmd, "lapic")) boot_force_lapic = true;
        if (strstr(cmd, "nosmp")) boot_nosmp = true;
        extern bool boot_setup_mode; extern uint32_t boot_root_serial;
        if (strstr(cmd, "setup")) boot_setup_mode = true;
        const char *r = strstr(cmd, "root=");
        if (r) boot_root_serial = strtoul(r + 5, NULL, 16);
        const char *m = strstr(cmd, "mem=");
        if (m) memcap = parse_memcap(m + 4);
    }
    /* Past 4 GiB the boot stub's identity map stops. Extend it with 1 GiB pages
     * over the real RAM (up to 384 GiB) so the heap can use the whole machine;
     * reserved holes inside that range are claimed below, never handed out. */
    bool high = false;
#ifdef __x86_64__
    uint64_t map_top = 0;
    if (ramtop > 0x100000000ull) {
        uint64_t hi = ramtop > MM_MAX_RAM ? MM_MAX_RAM : ramtop;
        hi &= ~0x1FFFFFull;
        if (hi > 0x100000000ull) {
            for (uint64_t g = 4; g <= ((hi - 1) >> 30); g++) {
                uint64_t *pd = &high_pd[(g - 4) * 512];
                for (unsigned j = 0; j < 512; j++) {
                    uint64_t pa = (g << 30) + ((uint64_t)j << 21);
                    /* RAM write-back; MMIO / reserved holes uncached so a real
                     * machine's high PCI BARs are never mapped cacheable. */
                    uint64_t fl = 0x83;
                    if (!mm_is_ram(pa, 0x200000)) fl |= 0x18;   /* PCD | PWT */
                    pd[j] = pa | fl;
                }
                boot_pdpt[g] = (uintptr_t)pd | 3;
            }
            flush_tlb();
            top = hi;
            map_top = hi;
            identity_limit = hi;
            high = true;
        }
    }
#endif
#ifdef __x86_64__
    if (mod_end > 0x100000000ull && mod_end > map_top) {
        klog("initrd: high module ends beyond the mapped RAM limit, ignored");
        mod_start = mod_end = 0;
    }
#endif
    if (!high) {
        /* Stay inside the one available region that holds the kernel and initrd:
         * a linear heap must not walk into EFI reserved holes. On a BIOS map this
         * selects the same range as before. */
        if (bootinfo.mmap_count) {
            for (int i = 0; i < bootinfo.mmap_count; i++) {
                const boot_mmap_t *e = &bootinfo.mmap[i];
                if (e->type != 1 || e->addr > lowest || lowest >= e->addr + e->len) continue;
                uint64_t end = e->addr + e->len;
                if (end > 0xF0000000ull) end = 0xF0000000ull;
                if (end > lowest) top = end;
                break;
            }
        }
        if (top > 0xF0000000ull) top = 0xF0000000ull;
    }
    if (memcap && memcap < top) top = memcap;
    if (top <= lowest) top = lowest + 16 * 1024 * 1024;
#ifndef __x86_64__
    /* x86: with plenty of memory, the top 64 MiB of the heap's range becomes an address
     * range for the DLLs of Win32 programs (each process maps its own pages there; the
     * kernel never touches those addresses) */
    if (top > lowest && top - lowest >= 320u * 1024 * 1024) {
        uint32_t area = (uint32_t)((top - 64u * 1024 * 1024) & ~0x3FFFFFull);
        w32_dll_area = area; w32_dll_area_size = 64u * 1024 * 1024;
        top = area;
    }
#endif
    paging_init();
    heap_init_regions(lowest, top, mod_start, mod_end);
    /* An initrd above the kernel (where GRUB normally puts it) is used in place on a
     * small machine: it moves to the top of the heap's range and becomes one allocated
     * block there, so unpacking needs no second copy. With high RAM there is room for
     * a copy, and the in-place move would land above the 4 GiB the module came from. */
    if (!high && mod_end > mod_start && mod_start >= kernel_top && top > mod_end &&
        (uint64_t)(mod_end - mod_start) + HDR + 15 < top) {
        uint32_t size = mod_end - mod_start;
        uintptr_t dst = (uintptr_t)((top - size - HDR - 15) & ~15ull);
        if (dst >= (uintptr_t)mod_start + 2 * HDR + 64) {
            initrd_data = heap_reserve(dst, size);
            if (initrd_data) {
                memmove(initrd_data, (void *)(uintptr_t)mod_start, size);
                initrd_size = initrd_full_size = size;
                heap_reinsert_source(mod_start, mod_end, lowest, top);
                (void)kernel_end;
                return;
            }
            klog("initrd: could not reserve its in-place relocation; copying instead");
            /* Fall through to the ordinary allocation, not to an empty root. */
        }
    }
    if (mod_end > mod_start) {
        initrd_size = mod_end - mod_start;
        initrd_full_size = initrd_size;
        initrd_data = kmalloc(initrd_size);
        if (initrd_data) {
            memcpy(initrd_data, (void *)(uintptr_t)mod_start, initrd_size);
            heap_reinsert_source(mod_start, mod_end, lowest, top);
        }
    }
    (void)kernel_end;
}
