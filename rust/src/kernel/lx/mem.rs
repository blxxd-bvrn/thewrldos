//! Memory for Linux processes (were src/linux/pmm.c, shm.c and uvm.c): physical pages,
//! shared objects, and user address spaces.
//!
//! Physical pages are 4 KiB cut from 2 MiB chunks of the kernel heap, which is
//! identity-mapped, so a page's address is both its physical and its kernel-visible
//! address. Freed pages go on a list and are reused; chunks are not given back.
//!
//! An address space is a 4-level page table whose slot 0 is the kernel's identity map, a
//! sorted list of mappings (VMAs), and demand paging: a page is allocated, zeroed or filled
//! from its file, on first touch.
//!
//! A shared object is a reference-counted array of physical pages. Mapping it MAP_SHARED
//! puts those same pages in the page tables (marked PTE_SHARED, so the address space never
//! frees them), and fork() keeps the mapping shared; each mapping, open descriptor and
//! /dev/shm name holds a reference, and the pages are freed with the last one.

use super::*;
use crate::swap::SwapCache;
use alloc::vec::Vec;
use core::ptr::{self, null_mut};

/* ---------------- physical pages ---------------- */

const CHUNK: usize = 2 << 20;
struct FreePg { next: *mut FreePg }
static mut FREE_LIST: *mut FreePg = null_mut();
static mut USED: u32 = 0;
static mut TOTAL: u32 = 0;
/* Heap blocks that back the page pool (2 MiB, or 256 KiB at the fallback). They are
 * recorded so the whole pool can be returned to the kernel once the last Linux
 * process has gone: closing a web browser should not leave its 100+ MB resident. */
struct PmmChunk { base: *mut u8, bytes: usize, refs: *mut u32, next: *mut PmmChunk }
static mut CHUNKS: *mut PmmChunk = null_mut();

unsafe fn add_pages(c: *mut u8, bytes: usize) {
    let mut o = 0;
    while o < bytes {
        let f = c.add(o) as *mut FreePg;
        (*f).next = FREE_LIST; FREE_LIST = f; TOTAL += 1;
        o += 4096;
    }
}
unsafe fn pmm_add_chunk(bytes: usize, low: bool) -> bool {
    let c = if low { kmalloc_aligned_low(bytes, 4096) } else { kmalloc_aligned(bytes, 4096) } as *mut u8;
    if c.is_null() { return false; }
    let npages = bytes / 4096;
    let refs = kzalloc(npages * core::mem::size_of::<u32>()) as *mut u32;
    if refs.is_null() { super::kfree_aligned(c as *mut c_void); return false; }
    let ci = kmalloc(core::mem::size_of::<PmmChunk>()) as *mut PmmChunk;
    if ci.is_null() { kfree(refs as *mut c_void); super::kfree_aligned(c as *mut c_void); return false; }
    (*ci).base = c; (*ci).bytes = bytes; (*ci).refs = refs; (*ci).next = CHUNKS; CHUNKS = ci;
    add_pages(c, bytes);
    true
}
/// A 4 KiB page from the pool without clearing it. Only use this when the
/// caller overwrites the whole page; pmm_alloc() is the safe default.
unsafe fn pmm_grow() -> bool {
    if !FREE_LIST.is_null() { return true; }
    pmm_add_chunk(CHUNK, true) || pmm_add_chunk(256 * 1024, true) ||
        pmm_add_chunk(CHUNK, false) || pmm_add_chunk(256 * 1024, false)
}
const RECLAIM_WATERMARK: u32 = 256;
/* One reclaim scan can walk RECLAIM_SCAN_WORK PTEs, so under the watermark it
 * must not run on every allocation: while the free pool sits below 256 pages
 * that would rescan the address spaces for each page handed out. Throttle
 * background reclaim to one attempt per interval; growing the pool still keeps
 * allocations going in between. */
const RECLAIM_INTERVAL_MS: u32 = 100;
static mut RECLAIM_TRIED: bool = false;
static mut RECLAIM_LAST_TICK: u32 = 0;
/// A 4 KiB page from the pool, reclaiming swapped-out/idle process pages when
/// the free pool runs low. Reclaim is guarded against recursion by RECLAIMING.
pub unsafe fn pmm_alloc_raw() -> *mut u8 {
    let pressure = FREE_LIST.is_null() || TOTAL.saturating_sub(USED) < RECLAIM_WATERMARK;
    if pressure && !RECLAIMING {
        let now = timer_ticks();
        let due = !RECLAIM_TRIED || now.wrapping_sub(RECLAIM_LAST_TICK) >= RECLAIM_INTERVAL_MS;
        if due {
            RECLAIM_TRIED = true;
            RECLAIM_LAST_TICK = now;
            let mut freed = mem_reclaim(32);
            if freed == 0 && FREE_LIST.is_null() {
                /* the first pass only cleared accessed bits; a second pass can now
                 * swap/drop the pages whose A bit is clear */
                freed = mem_reclaim(32);
            }
            let _ = freed;
        }
    }
    if FREE_LIST.is_null() {
        if !pmm_grow() {
            if !RECLAIMING { let _ = mem_reclaim(64); }
            if FREE_LIST.is_null() && !pmm_grow() { return null_mut(); }
        }
    }
    let p = FREE_LIST;
    FREE_LIST = (*p).next;
    USED += 1;
    p as *mut u8
}
/// One zeroed 4 KiB page (identity-mapped), or null. Data pages prefer low memory
/// but may fall back to high RAM (the kernel identity map covers it); page TABLES
/// must stay low, so they use pte_page() instead.
pub unsafe fn pmm_alloc() -> *mut u8 {
    let p = pmm_alloc_raw();
    if !p.is_null() { ptr::write_bytes(p, 0, 4096); }
    p
}
/// A zeroed 4 KiB page for a page TABLE: always below 4 GiB so every address
/// space (and any 32-bit reference) can reach it.
pub unsafe fn pte_page() -> *mut u8 {
    let p = kmalloc_aligned_low(4096, 4096) as *mut u8;
    if !p.is_null() { ptr::write_bytes(p, 0, 4096); }
    p
}
pub unsafe fn pmm_free(p: *mut u8) {
    if p.is_null() { return; }
    let f = p as *mut FreePg;
    (*f).next = FREE_LIST; FREE_LIST = f;
    USED = USED.wrapping_sub(1);
}

/* COW reference counts live beside each pool chunk: one u32 per 4 KiB page.
 * 0 means a single owner (or a stale COW flag after the other sharers left),
 * 2..n means n processes map the page. */
unsafe fn page_ref_cell(p: *mut u8) -> *mut u32 {
    let a = p as usize;
    let mut c = CHUNKS;
    while !c.is_null() {
        let base = (*c).base as usize;
        if a >= base && a < base.wrapping_add((*c).bytes) {
            return (*c).refs.add((a - base) >> 12);
        }
        c = (*c).next;
    }
    null_mut()
}
/// Record one more owner of a private page. False when the page is not from
/// the pool (the caller then falls back to copying it).
unsafe fn page_ref_inc(p: *mut u8) -> bool {
    let r = page_ref_cell(p);
    if r.is_null() { return false; }
    *r = if *r == 0 { 2 } else { *r + 1 };
    true
}
/// Drop one owner's reference. True when it was the last reference and the
/// caller should return the page to the pool.
unsafe fn page_ref_drop(p: *mut u8) -> bool {
    let r = page_ref_cell(p);
    if r.is_null() { return true; }
    let n = *r;
    if n <= 1 { *r = 0; true }
    else if n == 2 { *r = 0; false }              /* one owner remains */
    else { *r = n - 1; false }
}
unsafe fn page_ref_shared(p: *mut u8) -> bool {
    let r = page_ref_cell(p);
    !r.is_null() && *r >= 2
}
pub fn pmm_used_pages() -> u32 { unsafe { USED } }
/// Hand every pooled chunk back to the kernel heap when no pooled page is in use.
/// Called when a Linux process exits; it is a no-op while any other process lives.
pub unsafe fn pmm_trim() {
    if USED != 0 || FREE_LIST.is_null() { return; }
    FREE_LIST = null_mut(); TOTAL = 0;
    let mut c = CHUNKS; CHUNKS = null_mut();
    while !c.is_null() {
        let n = (*c).next;
        super::kfree_aligned((*c).base as *mut c_void);
        kfree((*c).refs as *mut c_void);
        kfree(c as *mut c_void);
        c = n;
    }
}
extern "C" {
    fn mm_phys_total() -> u64;
    fn mm_used() -> u64;
    fn vfs_node_ref(n: *mut Vnode);
    fn vfs_node_unref(n: *mut Vnode);
    /* Optional raw disk swap (src/kernel/swapdisk.c); present() is 0 if absent. */
    fn swapdisk_present() -> c_int;
    fn swapdisk_total_pages() -> u64;
    fn swapdisk_read_page(idx: u64, buf: *mut c_void) -> c_int;
    fn swapdisk_write_page(idx: u64, buf: *const c_void) -> c_int;
    fn swapdisk_name() -> *const c_char;
}
/// The computer's memory as Linux programs see it (sysinfo, /proc/meminfo): its real size, and
/// what the kernel heap and the programs' pages leave free. (It said 256 MB whatever the
/// machine had, so WebKit sized its caches for a small computer.)
pub fn sys_mem() -> (u64, u64) {
    let total = unsafe { mm_phys_total() }.max(64 << 20);
    let used = unsafe { mm_used() } as u64 + pmm_used_pages() as u64 * 4096;
    (total, total.saturating_sub(used))
}

/* ---------------- shared objects ---------------- */

static mut NAMED: *mut ShmObj = null_mut();          /* /dev/shm/<name> objects */

pub unsafe fn shm_new(name: Option<&[u8]>) -> *mut ShmObj {
    let o = znew::<ShmObj>();
    if o.is_null() { return null_mut(); }
    (*o).refs = 1;
    if let Some(n) = name { setstr(&mut (*o).name, n); }
    o
}
pub unsafe fn shm_ref(o: *mut ShmObj) { if !o.is_null() { (*o).refs += 1; } }
pub unsafe fn shm_unref(o: *mut ShmObj) {
    if o.is_null() { return; }
    (*o).refs -= 1;
    if (*o).refs > 0 { return; }
    for i in 0..(*o).npages as usize { let pg = *(*o).pages.add(i); if !pg.is_null() { pmm_free(pg); } }
    kfree((*o).pages as *mut c_void);
    zfree(o);
}
/// Resize to `size` bytes; pages past the end are kept until the object goes, because
/// another process may still have them mapped.
pub unsafe fn shm_resize(o: *mut ShmObj, size: u64) -> i64 {
    let ob = &mut *o;
    if size > (1u64 << 36) { return -EFBIG; }
    if ob.seals & SHM_SEAL_SHRINK != 0 && size < ob.size { return -EPERM; }
    if ob.seals & SHM_SEAL_GROW != 0 && size > ob.size { return -EPERM; }
    let need = palign(size) / PAGE;
    if need > ob.npages {
        let np = krealloc(ob.pages as *mut c_void, 8 * need as usize) as *mut *mut u8;
        if np.is_null() { return -ENOMEM; }
        ptr::write_bytes(np.add(ob.npages as usize), 0, (need - ob.npages) as usize);
        ob.pages = np; ob.npages = need;
    }
    if size < ob.size {                                  /* bytes past the new end read as zero later */
        let first = palign(size) / PAGE;
        if size & (PAGE - 1) != 0 {
            let pg = *ob.pages.add((size / PAGE) as usize);
            if !pg.is_null() { ptr::write_bytes(pg.add((size & (PAGE - 1)) as usize), 0, (PAGE - (size & (PAGE - 1))) as usize); }
        }
        let mut i = first;
        while i < ob.npages && i < palign(ob.size) / PAGE {
            let pg = *ob.pages.add(i as usize);
            if !pg.is_null() { ptr::write_bytes(pg, 0, PAGE as usize); }
            i += 1;
        }
    }
    ob.size = size;
    0
}
pub unsafe fn shm_page(o: *mut ShmObj, idx: u64, create: bool) -> *mut u8 {
    if idx >= (*o).npages { return null_mut(); }
    let slot = (*o).pages.add(idx as usize);
    if (*slot).is_null() && create { *slot = pmm_alloc(); }    /* zeroed */
    *slot
}
/// Read or write through the descriptor (read, write, pread, pwrite).
pub unsafe fn shm_rw(o: *mut ShmObj, buf: *mut u8, mut n: u64, off: u64, write: bool) -> i64 {
    if write {
        if (*o).seals & SHM_SEAL_WRITE != 0 { return -EPERM; }
        if off.wrapping_add(n) > (*o).size { let r = shm_resize(o, off.wrapping_add(n)); if r != 0 { return r; } }
    } else {
        if off >= (*o).size { return 0; }
        n = n.min((*o).size - off);
    }
    let mut done = 0u64;
    while done < n {
        let at = off + done;
        let k = (n - done).min(PAGE - (at & (PAGE - 1)));
        let pg = shm_page(o, at / PAGE, write);
        let po = (at & (PAGE - 1)) as usize;
        if write {
            if pg.is_null() { return if done != 0 { done as i64 } else { -ENOMEM }; }
            ptr::copy(buf.add(done as usize), pg.add(po), k as usize);
        } else if !pg.is_null() { ptr::copy(pg.add(po), buf.add(done as usize), k as usize); }
        else { ptr::write_bytes(buf.add(done as usize), 0, k as usize); }
        done += k;
    }
    done as i64
}
/// /dev/shm/<name>, with a reference.
pub unsafe fn shm_lookup(name: &[u8]) -> *mut ShmObj {
    let mut o = NAMED;
    while !o.is_null() { if cstr(&(*o).name) == cstr(name) { shm_ref(o); return o; } o = (*o).next; }
    null_mut()
}
pub unsafe fn shm_create_named(name: &[u8]) -> *mut ShmObj {
    let o = shm_new(Some(name));
    if o.is_null() { return null_mut(); }
    (*o).is_named = true;
    (*o).next = NAMED; NAMED = o;                        /* the name holds the first reference */
    shm_ref(o);                                          /* and the caller one more */
    o
}
pub unsafe fn shm_unlink_name(name: &[u8]) -> i64 {
    let mut pp: *mut *mut ShmObj = ptr::addr_of_mut!(NAMED);
    while !(*pp).is_null() {
        let o = *pp;
        if cstr(&(*o).name) != cstr(name) { pp = ptr::addr_of_mut!((*o).next); continue; }
        *pp = (*o).next; (*o).is_named = false;
        shm_unref(o);
        return 0;
    }
    -ENOENT
}

/* ---------------- address spaces ---------------- */

const PTE_P: u64 = 0x001;
const PTE_W: u64 = 0x002;
const PTE_U: u64 = 0x004;
const PTE_A: u64 = 0x020;                            /* accessed: reclaim gives pages a second chance */
const PTE_D: u64 = 0x040;                            /* dirty: clean file-backed private pages are dropped, not swapped */
const PTE_NX: u64 = 1 << 63;
const PTE_SHARED: u64 = 1 << 9;                      /* software bit: a shared object's page, not ours to free */
const PTE_SWAP: u64 = 1 << 10;                       /* non-present: low bits hold a swap slot (bits 12.. are the slot) */
const PTE_DISK: u64 = 1 << 11;                       /* swap entry lives on the raw disk swap, not compressed RAM */
const PTE_COW: u64 = 1 << 57;                        /* software bit: fork-shared private page, copy on write */
pub const ADDR_MASK: u64 = 0x000F_FFFF_FFFF_F000;
#[inline] fn addr(e: u64) -> u64 { e & ADDR_MASK }

/* ---------------- compressed/disk swap ---------------- */

const SWAP_PAGE: usize = 4096;
static mut SWAP_CACHE: SwapCache = SwapCache::new();
static mut SWAP_DISK_NEXT: u64 = 0;
static mut SWAP_DISK_FREE: Vec<u32> = Vec::new();
static mut SWAP_DISK_OUT: u64 = 0;
static mut ALL_VMS: *mut Uvm = null_mut();
static mut RECLAIMING: bool = false;
const RECLAIM_SCAN_WORK: usize = 200_000;

#[inline] fn pte_swap_slot(e: u64) -> u32 { (addr(e) >> 12) as u32 }

/// Hand a page to swap storage: raw disk if present (and a slot is free),
/// otherwise the compressed RAM cache. Returns `(slot, is_disk)`.
unsafe fn swap_out(page: *mut u8) -> Option<(u32, bool)> {
    if page.is_null() { return None; }
    if swapdisk_present() != 0 && SWAP_DISK_NEXT < u32::MAX as u64 {
        let total = swapdisk_total_pages();
        let mut disk_slot: Option<u32> = None;
        if let Some(s) = SWAP_DISK_FREE.pop() {
            disk_slot = Some(s);
        } else if SWAP_DISK_NEXT < total {
            disk_slot = Some(SWAP_DISK_NEXT as u32);
            SWAP_DISK_NEXT += 1;
        }
        if let Some(slot) = disk_slot {
            if swapdisk_write_page(slot as u64, page as *const c_void) != 0 {
                SWAP_DISK_OUT = SWAP_DISK_OUT.saturating_add(1);
                return Some((slot, true));
            }
            /* write failed: give the slot back and fall back to compressed swap */
            SWAP_DISK_FREE.push(slot);
        }
    }
    let slice = core::slice::from_raw_parts(page, SWAP_PAGE);
    SWAP_CACHE.store(slice).map(|s| (s, false))
}

/// Read a swap entry back into a fresh physical page and install it in `pte`.
/// On failure the swap entry is left intact so the caller can retry/fault.
unsafe fn swap_in(vm: *mut Uvm, va: u64, pte: *mut u64, vma: *mut Vma) -> bool {
    let entry = *pte;
    if entry & PTE_P != 0 || entry & PTE_SWAP == 0 { return false; }
    let disk = entry & PTE_DISK != 0;
    let slot = pte_swap_slot(entry);
    let pg = pmm_alloc_raw();
    if pg.is_null() { return false; }
    let ok = if disk {
        if swapdisk_present() == 0 || swapdisk_read_page(slot as u64, pg as *mut c_void) == 0 {
            false
        } else {
            /* the disk slot is no longer referenced once the PTE becomes present */
            SWAP_DISK_FREE.push(slot);
            true
        }
    } else {
        let out = core::slice::from_raw_parts_mut(pg, SWAP_PAGE);
        let ok = SWAP_CACHE.load(slot, out);
        if ok { SWAP_CACHE.free(slot); }
        ok
    };
    if !ok {
        pmm_free(pg);
        return false;
    }
    let mut flags = pte_flags((*vma).prot);
    if !(*vma).fdata.is_null() && (*vma).shm.is_null() && (*vma).flags & VMF_SHARED == 0 {
        flags |= PTE_D;                               /* file-backed private pages swapped out were dirty */
    }
    *pte = pg as u64 | flags;
    (*vm).pages += 1;
    invlpg(va);
    true
}

/// Release the storage held by a non-present swap PTE.
unsafe fn swap_free_entry(entry: u64) {
    if entry & PTE_P != 0 || entry & PTE_SWAP == 0 { return; }
    let slot = pte_swap_slot(entry);
    if entry & PTE_DISK != 0 {
        SWAP_DISK_FREE.push(slot);
    } else {
        SWAP_CACHE.free(slot);
    }
}

/// Compressed swap bytes: `(total_bytes, used_bytes)`.
pub fn swap_compressed_stats() -> (u64, u64) {
    unsafe {
        let (total, used) = SWAP_CACHE.stats();
        (total as u64, used as u64)
    }
}

/// Raw disk swap if present: `(name, total_bytes, used_bytes)`.
pub fn swap_disk_info() -> Option<(&'static [u8], u64, u64)> {
    unsafe {
        if swapdisk_present() == 0 { return None; }
        let total = swapdisk_total_pages().saturating_mul(SWAP_PAGE as u64);
        if total == 0 { return None; }
        let allocated = SWAP_DISK_NEXT.saturating_sub(SWAP_DISK_FREE.len() as u64);
        let used = allocated.saturating_mul(SWAP_PAGE as u64).min(total);
        let name = swapdisk_name();
        let nm: &'static [u8] = if name.is_null() { b"/dev/swap" } else { cbytes(name as *const u8) };
        let nm = if nm.is_empty() { b"/dev/swap" as &'static [u8] } else { nm };
        Some((nm, total, used))
    }
}

/// Swap accounting: `(total_bytes, free_bytes, used_bytes, pages_out)`.
/// Includes compressed RAM swap and optional disk swap.
pub fn swap_stats() -> (u64, u64, u64, u64) {
    let (ctotal, cused) = swap_compressed_stats();
    let (mut total, mut used, mut free) = (ctotal, cused, ctotal.saturating_sub(cused));
    let mut pages_out = unsafe { SWAP_CACHE.pages_out };
    if let Some((_, dt, du)) = swap_disk_info() {
        total = total.saturating_add(dt);
        used = used.saturating_add(du);
        free = free.saturating_add(dt.saturating_sub(du));
        pages_out = pages_out.saturating_add(unsafe { SWAP_DISK_OUT });
    }
    (total, free, used, pages_out)
}

/// Bytes currently held in swap (compressed + disk).
pub fn swap_used_bytes() -> u64 { swap_stats().2 }

pub unsafe fn uvm_new() -> *mut Uvm {
    let vm = znew::<Uvm>();
    if vm.is_null() { return null_mut(); }
    (*vm).pml4 = pte_page() as *mut u64;
    if (*vm).pml4.is_null() { zfree(vm); return null_mut(); }
    *(*vm).pml4 = boot_pml4[0];                      /* the kernel's 0..512 GiB (identity map of the low 4 GiB) */
    (*vm).next = ALL_VMS;
    ALL_VMS = vm;
    vm
}
pub unsafe fn uvm_cr3(vm: *mut Uvm) -> usize { (*vm).pml4 as usize }

/// The PTE for va, creating the tables on the way if asked.
pub unsafe fn pte_of(vm: *mut Uvm, va: u64, create: bool) -> *mut u64 {
    let mut t = (*vm).pml4;
    for shift in [39u32, 30, 21] {
        let e = t.add(((va >> shift) & 511) as usize);
        if *e & PTE_P == 0 {
            if !create { return null_mut(); }
            let nt = pte_page();
            if nt.is_null() { return null_mut(); }
            *e = nt as u64 | PTE_P | PTE_W | PTE_U;
        }
        t = addr(*e) as *mut u64;
    }
    t.add(((va >> 12) & 511) as usize)
}
/// The PTE of a resident page.
pub unsafe fn pte_lookup(vm: *mut Uvm, va: u64) -> *mut u64 {
    let e = pte_of(vm, va, false);
    if !e.is_null() && *e & PTE_P != 0 { e } else { null_mut() }
}

/// fork(): share every resident private page with the child read-only and copy it on
/// the first write in either process (COW). Mapping and sharing a page costs no
/// physical page; page tables and VMAs are still copied. Mappings of a shared object
/// or a shared file keep pointing at their shared pages.
pub unsafe fn uvm_clone(src: *mut Uvm) -> *mut Uvm {
    let dst = uvm_new();
    if dst.is_null() { return null_mut(); }
    let mut v = (*src).vmas;
    while !v.is_null() {
        let n = kmalloc(core::mem::size_of::<Vma>()) as *mut Vma;
        if n.is_null() { uvm_free(dst); return null_mut(); }
        ptr::copy_nonoverlapping(v, n, 1); (*n).next = null_mut();
        if !(*n).shm.is_null() { shm_ref((*n).shm); }
        if !(*n).fnode.is_null() { vfs_node_ref((*n).fnode); }
        let mut pp: *mut *mut Vma = ptr::addr_of_mut!((*dst).vmas);
        while !(*pp).is_null() { pp = ptr::addr_of_mut!((**pp).next); }
        *pp = n;
        v = (*v).next;
    }
    (*dst).brk_start = (*src).brk_start;
    (*dst).brk = (*src).brk;
    (*dst).stack_floor = (*src).stack_floor;
    let mut v = (*dst).vmas;
    while !v.is_null() {
        let mut va = (*v).start;
        while va < (*v).end {
            let sp = pte_of(src, va, false);
            if sp.is_null() { va = (va | 0x1F_FFFF) + PAGE; continue; }   /* no page table: skip its 2 MiB */
            if *sp & PTE_P == 0 {
                if *sp & PTE_SWAP != 0 {
                    /* bring the source page back first: swap slots have single ownership */
                    let sv = uvm_find(src, va);
                    if sv.is_null() || !swap_in(src, va, sp, sv) { uvm_free(dst); return null_mut(); }
                } else { va += PAGE; continue; }
            }
            if *sp & PTE_P == 0 { va += PAGE; continue; }
            if *sp & PTE_SHARED != 0 {                                   /* MAP_SHARED: the same page */
                let dp = pte_of(dst, va, true);
                if dp.is_null() { uvm_free(dst); return null_mut(); }
                *dp = *sp;
                va += PAGE;
                continue;
            }
            let dp = pte_of(dst, va, true);
            if dp.is_null() { uvm_free(dst); return null_mut(); }
            let cur = *sp;
            let pg = addr(cur) as *mut u8;
            if page_ref_inc(pg) {
                /* Both PTE entries become read-only COW references to the same page.
                 * Keeping the A/D and NX bits also keeps a clean file-backed page clean
                 * until a write fault marks the private copy dirty. */
                let shared = (cur & !PTE_W) | PTE_COW;
                *sp = shared;
                *dp = shared;
                invlpg(va);                                  /* parent must not keep a stale writable TLB entry */
                (*dst).pages += 1;
                va += PAGE;
                continue;
            }
            /* Defensive fallback for a page not from the pool: keep the old copy path. */
            let npg = pmm_alloc_raw();
            if npg.is_null() { uvm_free(dst); return null_mut(); }
            if *sp & PTE_P == 0 {
                if *sp & PTE_SWAP != 0 {
                    let sv = uvm_find(src, va);
                    if sv.is_null() || !swap_in(src, va, sp, sv) {
                        pmm_free(npg); uvm_free(dst); return null_mut();
                    }
                } else if !uvm_fault(src, va, false) {
                    pmm_free(npg); uvm_free(dst); return null_mut();
                }
            }
            let cur = *sp;
            if cur & PTE_P == 0 { pmm_free(npg); uvm_free(dst); return null_mut(); }
            ptr::copy_nonoverlapping(addr(cur) as *const u8, npg, PAGE as usize);
            *dp = npg as u64 | (cur & !ADDR_MASK & !PTE_COW);
            (*dst).pages += 1;
            /* Do not schedule mid-clone: dst is already on ALL_VMS and another task's
             * reclaim could mutate it while it is only partly populated. */
            va += PAGE;
        }
        v = (*v).next;
    }
    dst
}
fn pte_flags(prot: c_int) -> u64 {
    let mut f = PTE_P | PTE_U | PTE_A;
    if prot & VM_WRITE != 0 { f |= PTE_W; }
    if prot & VM_EXEC == 0 { f |= PTE_NX; }
    f
}
unsafe fn free_range_pages(vm: *mut Uvm, start: u64, end: u64) {
    let mut va = start;
    while va < end {
        let pte = pte_of(vm, va, false);
        if pte.is_null() { va = (va | 0x1F_FFFF).wrapping_add(PAGE); continue; }   /* no page table: skip its 2 MiB */
        let e = *pte;
        if e & PTE_P != 0 {
            if e & PTE_SHARED == 0 {
                let pg = addr(e) as *mut u8;
                if page_ref_drop(pg) { pmm_free(pg); }
                (*vm).pages = (*vm).pages.wrapping_sub(1);
            }
            *pte = 0;
            invlpg(va);
        } else if e & PTE_SWAP != 0 {
            swap_free_entry(e);
            *pte = 0;
            invlpg(va);
        }
        va += PAGE;
    }
}
unsafe fn free_tables(t: *mut u64, level: i32) {
    for i in 0..512 {
        let e = *t.add(i);
        if e & PTE_P == 0 {
            if level == 1 && e & PTE_SWAP != 0 { swap_free_entry(e); }
            continue;
        }
        if level > 1 { free_tables(addr(e) as *mut u64, level - 1); }
        else if e & PTE_SHARED == 0 {
            let pg = addr(e) as *mut u8;
            if page_ref_drop(pg) { pmm_free(pg); }
        }
    }
    /* Page tables come from pte_page() (kmalloc_aligned_low), not the page pool. */
    super::kfree_aligned(t as *mut c_void);
}
pub unsafe fn uvm_free(vm: *mut Uvm) {
    if vm.is_null() { return; }
    /* unlink from the all-address-spaces list used by page reclaim */
    let mut pp: *mut *mut Uvm = ptr::addr_of_mut!(ALL_VMS);
    while !(*pp).is_null() {
        if *pp == vm { *pp = (*vm).next; (*vm).next = null_mut(); break; }
        pp = ptr::addr_of_mut!((**pp).next);
    }
    for i in 1..256 { let e = *(*vm).pml4.add(i); if e & PTE_P != 0 { free_tables(addr(e) as *mut u64, 3); } }
    super::kfree_aligned((*vm).pml4 as *mut c_void);
    while !(*vm).vmas.is_null() {
        let v = (*vm).vmas;
        let n = (*v).next;
        let node = (*v).fnode;
        if !(*v).shm.is_null() { let o = (*v).shm; shm_unref(o); if !node.is_null() { super::locks::filemap_unmapped(node, o); } }
        if !node.is_null() { vfs_node_unref(node); }
        zfree(v);
        (*vm).vmas = n;
    }
    zfree(vm);
}
pub unsafe fn uvm_find(vm: *mut Uvm, a: u64) -> *mut Vma {
    let mut v = (*vm).vmas;
    while !v.is_null() && (*v).start <= a { if a < (*v).end { return v; } v = (*v).next; }
    null_mut()
}
unsafe fn insert_vma(vm: *mut Uvm, n: *mut Vma) {
    let mut pp: *mut *mut Vma = ptr::addr_of_mut!((*vm).vmas);
    while !(*pp).is_null() && (**pp).start < (*n).start { pp = ptr::addr_of_mut!((**pp).next); }
    (*n).next = *pp; *pp = n;
}
/// Split v at a (strictly inside it); v keeps the lower part.
unsafe fn split_vma(v: *mut Vma, a: u64) {
    let n = kmalloc(core::mem::size_of::<Vma>()) as *mut Vma;
    ptr::copy_nonoverlapping(v, n, 1);
    (*n).start = a;
    if !(*n).fdata.is_null() || !(*n).shm.is_null() { (*n).foff = (*n).foff.wrapping_add(a - (*v).start); }
    if !(*n).shm.is_null() { shm_ref((*n).shm); }
    if !(*n).fnode.is_null() { vfs_node_ref((*n).fnode); }
    (*v).end = a;
    (*v).next = n;
}
/// The highest free range of `len` bytes ending at or below `below` (0: none). One pass over
/// the regions, which are kept sorted and apart: the candidates are the ends of the gaps between
/// them. (It used to rescan every region for each candidate, which made each mmap in a large
/// program like WebKit cost millions of steps.)
pub unsafe fn uvm_find_free(vm: *mut Uvm, len: u64, below: u64) -> u64 {
    if below < USER_LO.wrapping_add(len) { return 0; }
    let mut best = 0u64;
    let mut gap_lo = USER_LO;                             /* start of the gap before v */
    let mut v = (*vm).vmas;
    loop {
        let gap_hi = if v.is_null() { below } else { (*v).start.min(below) };
        if gap_hi >= gap_lo.saturating_add(len) { best = gap_hi - len; }
        if v.is_null() || (*v).start >= below { break; }
        gap_lo = gap_lo.max((*v).end);
        v = (*v).next;
    }
    best
}
pub unsafe fn uvm_unmap(vm: *mut Uvm, start: u64, len: u64) -> i64 {
    let end = palign(start.wrapping_add(len));
    let start = start & !(PAGE - 1);
    if end <= start { return 0; }
    let mut v = (*vm).vmas;
    while !v.is_null() {
        if !((*v).end <= start || (*v).start >= end) {
            if (*v).start < start { split_vma(v, start); v = (*v).next; continue; }   /* the next iteration sees the upper part */
            if (*v).end > end { split_vma(v, end); }
        }
        v = (*v).next;
    }
    let mut pp: *mut *mut Vma = ptr::addr_of_mut!((*vm).vmas);
    while !(*pp).is_null() {
        let v = *pp;
        if (*v).start >= start && (*v).end <= end {
            *pp = (*v).next;
            free_range_pages(vm, (*v).start, (*v).end);
            let node = (*v).fnode;
            if !(*v).shm.is_null() { let o = (*v).shm; shm_unref(o); if !node.is_null() { super::locks::filemap_unmapped(node, o); } }
            if !node.is_null() { vfs_node_unref(node); }
            zfree(v);
        } else { pp = ptr::addr_of_mut!((*v).next); }
    }
    0
}
/// Map a shared object; the mapping holds a reference to it.
pub unsafe fn uvm_map_shm(vm: *mut Uvm, hint: u64, len: u64, prot: c_int, shared: bool, fixed: bool, o: *mut ShmObj, off: u64) -> i64 {
    let r = uvm_map(vm, hint, len, prot, if shared { VMF_SHARED } else { VMF_PRIVATE }, fixed, ptr::null(), 0, off, null_mut());
    if r < 0 { return r; }
    let v = uvm_find(vm, r as u64);
    if !v.is_null() { (*v).shm = o; shm_ref(o); }
    r
}
/// Map [start, start+len): fixed placement replaces what was there.
pub unsafe fn uvm_map(vm: *mut Uvm, hint: u64, len: u64, prot: c_int, flags: c_int, fixed: bool,
                      fdata: *const u8, fsize: u64, foff: u64, fnode: *mut Vnode) -> i64 {
    let len = palign(len);
    if len == 0 { return -EINVAL; }
    let start;
    if fixed {
        if hint & (PAGE - 1) != 0 || hint < USER_LO || hint.wrapping_add(len) > USER_HI || hint.wrapping_add(len) < hint { return -EINVAL; }
        uvm_unmap(vm, hint, len);
        start = hint;
    } else {
        let mut s = 0;
        let hint = hint & !(PAGE - 1);
        if hint >= USER_LO && hint.wrapping_add(len) <= USER_HI {
            let mut free_ = true;
            let mut v = (*vm).vmas;
            while !v.is_null() { if (*v).start < hint.wrapping_add(len) && (*v).end > hint { free_ = false; break; } v = (*v).next; }
            if free_ { s = hint; }
        }
        if s == 0 { s = uvm_find_free(vm, len, MMAP_TOP); }
        if s == 0 { return -ENOMEM; }
        start = s;
    }
    let n = znew::<Vma>();
    if n.is_null() { return -ENOMEM; }
    (*n).start = start; (*n).end = start.wrapping_add(len); (*n).prot = prot; (*n).flags = flags;
    (*n).fdata = fdata; (*n).fsize = fsize; (*n).foff = foff; (*n).fnode = fnode;
    insert_vma(vm, n);
    if !fnode.is_null() { vfs_node_ref(fnode); }
    start as i64
}
pub unsafe fn uvm_protect(vm: *mut Uvm, start: u64, len: u64, prot: c_int) -> i64 {
    let end = palign(start.wrapping_add(len));
    if start & (PAGE - 1) != 0 { return -EINVAL; }
    /* every page must be mapped */
    let mut a = start;
    while a < end { let v = uvm_find(vm, a); if v.is_null() { return -ENOMEM; } a = (*v).end; }
    let mut v = (*vm).vmas;
    while !v.is_null() {
        if !((*v).end <= start || (*v).start >= end) {
            if (*v).start < start { split_vma(v, start); v = (*v).next; continue; }
            if (*v).end > end { split_vma(v, end); }
            (*v).prot = prot;
            let file_private = !(*v).fdata.is_null() && (*v).shm.is_null() && (*v).flags & VMF_SHARED == 0;
            let mut va = (*v).start;
            while va < (*v).end {
                let pte = pte_of(vm, va, false);
                if pte.is_null() { va = (va | 0x1F_FFFF).wrapping_add(PAGE); continue; }
                if *pte & PTE_P != 0 {
                    let old = *pte;
                    let dirty = old & PTE_D != 0;
                    let mut f = pte_flags(prot);
                    if dirty { f |= PTE_D; }
                    f |= old & (PTE_SHARED | PTE_COW);
                    /* a COW page stays read-only until a write fault splits or claims it */
                    if old & PTE_COW != 0 { f &= !PTE_W; }
                    /* a clean file-backed private page stays read-only until written,
                     * so the first write fault marks it dirty */
                    if file_private && !dirty { f &= !PTE_W; }
                    *pte = addr(old) | f;
                    invlpg(va);
                }
                /* non-present swap entries keep their slot/flags until swapped in */
                va += PAGE;
            }
        }
        v = (*v).next;
    }
    0
}
/// Grow the main stack down to cover a fault at `a` when it is just below the current
/// stack mapping. The fault must stay within STACK_GROW_STEP of the current bottom,
/// remain above the reserved low guard page (`stack_floor`), and not overlap any
/// existing mapping. Returns the (possibly extended) stack VMA, or null.
unsafe fn grow_stack(vm: *mut Uvm, a: u64) -> *mut Vma {
    let floor = (*vm).stack_floor;
    if floor == 0 { return null_mut(); }
    let va = a & !(PAGE - 1);
    let lowest = floor.saturating_add(PAGE);          /* the guard page itself is never mapped */
    if va < lowest { return null_mut(); }
    let mut prev: *mut Vma = null_mut();
    let mut v = (*vm).vmas;
    while !v.is_null() && (*v).start <= va {
        prev = v;
        v = (*v).next;
    }
    if v.is_null() || (*v).flags & VMF_STACK == 0 { return null_mut(); }
    if (*v).start.saturating_sub(va) > STACK_GROW_STEP { return null_mut(); }
    if !prev.is_null() && (*prev).end > va { return null_mut(); }
    (*v).start = va;
    v
}
/// Demand paging; false = segmentation fault.
pub unsafe fn uvm_fault(vm: *mut Uvm, a: u64, write: bool) -> bool {
    if !(USER_LO..USER_HI).contains(&a) { return false; }
    let mut v = uvm_find(vm, a);
    if v.is_null() { v = grow_stack(vm, a); }
    if v.is_null() || (*v).prot == 0 { return false; }
    if write && (*v).prot & VM_WRITE == 0 { return false; }
    let va = a & !(PAGE - 1);
    let pte = pte_of(vm, va, true);
    if pte.is_null() { return false; }
    if *pte & PTE_P != 0 {
        /* another thread got there first, or a write fault on a clean/write-protected page */
        if write && *pte & PTE_W == 0 {
            let old = *pte;
            if old & PTE_COW != 0 {
                let pg = addr(old) as *mut u8;
                if !page_ref_shared(pg) {
                    /* the other sharers are gone: claim the page in place */
                    let mut f = pte_flags((*v).prot);
                    f |= PTE_D | (old & PTE_SHARED);
                    *pte = pg as u64 | f;
                    invlpg(va);
                    return true;
                }
                let npg = pmm_alloc_raw();
                if npg.is_null() { return false; }
                /* A shared COW page is never reclaimed, so it is still here; stay
                 * defensive in case another path changed the PTE while allocating. */
                if *pte & PTE_P == 0 || addr(*pte) != pg as u64 { pmm_free(npg); return uvm_fault(vm, a, write); }
                ptr::copy_nonoverlapping(pg, npg, PAGE as usize);
                let mut f = pte_flags((*v).prot);
                f |= PTE_D | (old & PTE_SHARED);
                *pte = npg as u64 | f;
                invlpg(va);
                page_ref_drop(pg);
                return true;
            }
            let mut f = pte_flags((*v).prot);
            f |= PTE_D | (old & PTE_SHARED);
            *pte = addr(old) | f;
            invlpg(va);
            return true;
        }
        return !write || *pte & PTE_W != 0;
    }
    if *pte & PTE_SWAP != 0 {
        if !swap_in(vm, va, pte, v) { return false; }
        if write { *pte |= PTE_D; }
        return true;
    }
    if !(*v).shm.is_null() {
        let idx = ((*v).foff.wrapping_add(va - (*v).start)) / PAGE;
        if idx.wrapping_mul(PAGE) >= palign((*(*v).shm).size) { return false; }   /* past the object's end (SIGBUS on Linux) */
        let sp = shm_page((*v).shm, idx, true);
        if sp.is_null() { lxlog!("linux: out of memory for a shared page"); return false; }
        if (*v).flags & VMF_SHARED != 0 {
            let mut f = pte_flags((*v).prot) | PTE_SHARED;
            if write { f |= PTE_D; }
            *pte = sp as u64 | f;
            return true;
        }
        let pg = pmm_alloc_raw();                                  /* MAP_PRIVATE of a shared object: a full copy */
        if pg.is_null() { return false; }
        ptr::copy_nonoverlapping(sp, pg, PAGE as usize);
        let mut f = pte_flags((*v).prot);
        if write { f |= PTE_D; }
        *pte = pg as u64 | f;
        (*vm).pages += 1;
        return true;
    }
    let file_backed = !(*v).fdata.is_null();
    let file_private = file_backed && (*v).flags & VMF_SHARED == 0;
    let pg = if file_backed { pmm_alloc_raw() } else { pmm_alloc() };
    if pg.is_null() { lxlog!("linux: out of memory for a page at {:x}", va); return false; }
    if file_backed {
        let off = (*v).foff.wrapping_add(va - (*v).start);
        if off < (*v).fsize {
            let n = PAGE.min((*v).fsize - off) as usize;
            ptr::copy_nonoverlapping((*v).fdata.add(off as usize), pg, n);
            if n < PAGE as usize { ptr::write_bytes(pg.add(n), 0, PAGE as usize - n); }
        } else {
            ptr::write_bytes(pg, 0, PAGE as usize);
        }
    }
    let mut f = pte_flags((*v).prot);
    if file_private {
        if write {
            f |= PTE_D;
        } else {
            f &= !PTE_W;                                           /* map clean; the first write faults to mark it dirty */
        }
    } else if write {
        f |= PTE_D;
    }
    *pte = pg as u64 | f;
    (*vm).pages += 1;
    true
}
/// MADV_DONTNEED: drop private resident (and swapped) pages of [start, end) so anon pages
/// read as zero and file/private-shm pages reload their backing contents on the next touch.
/// Shared pages (PTE_SHARED) are left alone.
pub unsafe fn uvm_dontneed(vm: *mut Uvm, start: u64, end: u64) {
    let mut v = (*vm).vmas;
    while !v.is_null() {
        if (*v).flags & VMF_LOCK != 0 { v = (*v).next; continue; }
        if (*v).start < end && (*v).end > start && (*v).fdata.is_null() {
            let mut va = (*v).start.max(start) & !(PAGE - 1);
            let stop = (*v).end.min(end);
            while va < stop {
                let pte = pte_of(vm, va, false);
                if pte.is_null() { va = (va | 0x1F_FFFF).wrapping_add(PAGE); continue; }   /* no page table: its 2 MiB */
                let e = *pte;
                if e & PTE_P != 0 {
                    if e & PTE_SHARED == 0 {
                        let pg = addr(e) as *mut u8;
                        if page_ref_drop(pg) { pmm_free(pg); }
                        *pte = 0;
                        (*vm).pages = (*vm).pages.saturating_sub(1);
                        invlpg(va);
                    }
                } else if e & PTE_SWAP != 0 {
                    swap_free_entry(e);
                    *pte = 0;
                    invlpg(va);
                }
                va += PAGE;
            }
        }
        v = (*v).next;
    }
}
/// Write 4 bytes into another process's memory (it need not be the current one).
pub unsafe fn uvm_poke32(vm: *mut Uvm, va: u64, val: u32) -> bool {
    if va & (PAGE - 1) > PAGE - 4 { return false; }
    let mut e = pte_of(vm, va & !(PAGE - 1), false);
    if e.is_null() || *e & PTE_P == 0 || *e & PTE_W == 0 {
        if !uvm_fault(vm, va, true) { return false; }
        e = pte_of(vm, va & !(PAGE - 1), false);
    }
    if e.is_null() || *e & PTE_P == 0 { return false; }
    ptr::write_volatile((addr(*e) + (va & (PAGE - 1))) as *mut u32, val);
    true
}
/// Fault in [a, a+len) ahead of a copy: pages may be missing or swapped out, and a clean
/// file-backed private page must see a write fault before with_vm copies into it.
pub unsafe fn uvm_touch(vm: *mut Uvm, a: u64, len: u64, write: bool) -> bool {
    if len == 0 { return true; }
    if a < USER_LO || a.wrapping_add(len) > USER_HI || a.wrapping_add(len) < a { return false; }
    let mut va = a & !(PAGE - 1);
    let end = palign(a.wrapping_add(len));
    while va < end {
        let pte = pte_of(vm, va, false);
        let need = if pte.is_null() {
            true
        } else {
            let e = *pte;
            e & PTE_P == 0 || (write && e & PTE_W == 0)
        };
        if need && !uvm_fault(vm, va, write) { return false; }
        va += PAGE;
    }
    true
}

/* ---------------- page reclaim ---------------- */

unsafe fn page_is_zero(p: *const u8) -> bool {
    let mut i = 0usize;
    while i < SWAP_PAGE {
        if ptr::read_unaligned(p.add(i) as *const u64) != 0 { return false; }
        i += 8;
    }
    true
}

/// Try to reclaim one private PTE: clock (clear A) on first look, drop clean
/// file-backed pages or all-zero anonymous pages, else swap it out.
unsafe fn reclaim_pte(vm: *mut Uvm, v: *mut Vma, pte: *mut u64, va: u64, force: bool) -> bool {
    let e = *pte;
    if e & PTE_P == 0 || e & PTE_SHARED != 0 { return false; }
    if !force && e & PTE_A != 0 {
        *pte = e & !PTE_A;
        invlpg(va);
        return false;
    }
    /* A shared COW page belongs to another process too; swapping or dropping it
     * here would invalidate that process's reference. A sole-owner COW page
     * (the other sharers already left) can be reclaimed normally. */
    if e & PTE_COW != 0 && page_ref_shared(addr(e) as *mut u8) { return false; }
    /* File-backed pages keep their raw Vma.fdata backing pointer; do not drop them
     * here (an unlinked/replaced file could leave that pointer stale on refault). Anon
     * pages are still dropped when zero and everything else can be swapped out. */
    let pg = addr(e) as *mut u8;
    /* Only anonymous pages can be dropped when all zero: a file-backed private
     * page reloads the file on the next fault, not zeros. */
    if (*v).fdata.is_null() && page_is_zero(pg) {
        pmm_free(pg);
        *pte = 0;
        invlpg(va);
        (*vm).pages = (*vm).pages.saturating_sub(1);
        return true;
    }
    if let Some((slot, disk)) = swap_out(pg) {
        let mut entry = ((slot as u64) << 12) | PTE_SWAP;
        if disk { entry |= PTE_DISK; }
        *pte = entry;
        invlpg(va);
        pmm_free(pg);
        (*vm).pages = (*vm).pages.saturating_sub(1);
        return true;
    }
    false
}

unsafe fn reclaim_vma(vm: *mut Uvm, v: *mut Vma, start: u64, end: u64, target: usize,
                      work: &mut usize, force: bool) -> usize {
    if (*v).prot == 0 || (*v).flags & VMF_LOCK != 0 || !(*v).shm.is_null() { return 0; }
    let mut freed = 0usize;
    let mut va = start.max((*v).start) & !(PAGE - 1);
    let stop = end.min((*v).end);
    while va < stop && freed < target && *work < RECLAIM_SCAN_WORK {
        *work += 1;
        let pte = pte_of(vm, va, false);
        if pte.is_null() { va = (va | 0x1F_FFFF).wrapping_add(PAGE); continue; }
        if reclaim_pte(vm, v, pte, va, force) { freed += 1; }
        va += PAGE;
    }
    freed
}

/// Reclaim up to `target_pages` resident process pages into compressed/disk swap
/// (or drop clean/zero pages). Returns the number of pages freed.
pub unsafe fn mem_reclaim(target_pages: usize) -> usize {
    if RECLAIMING || target_pages == 0 { return 0; }
    RECLAIMING = true;
    let mut freed = 0usize;
    let mut work = 0usize;
    let mut vm = ALL_VMS;
    while !vm.is_null() && freed < target_pages && work < RECLAIM_SCAN_WORK {
        let mut v = (*vm).vmas;
        while !v.is_null() && freed < target_pages && work < RECLAIM_SCAN_WORK {
            let need = target_pages - freed;
            freed += reclaim_vma(vm, v, (*v).start, (*v).end, need, &mut work, false);
            v = (*v).next;
        }
        vm = (*vm).next;
    }
    RECLAIMING = false;
    freed
}

/// MADV_PAGEOUT: reclaim pages in one address space's [start, end) now,
/// ignoring the accessed bit (the caller explicitly asked for them out).
pub unsafe fn uvm_reclaim_range(vm: *mut Uvm, start: u64, end: u64) -> usize {
    if RECLAIMING || vm.is_null() || end <= start { return 0; }
    RECLAIMING = true;
    let mut freed = 0usize;
    let mut work = 0usize;
    let mut v = (*vm).vmas;
    while !v.is_null() && work < RECLAIM_SCAN_WORK {
        if (*v).start < end && (*v).end > start {
            freed += reclaim_vma(vm, v, start.max((*v).start), end.min((*v).end),
                                 usize::MAX, &mut work, true);
        }
        v = (*v).next;
    }
    RECLAIMING = false;
    freed
}
/// Covered by mappings that allow it.
pub unsafe fn uvm_check(vm: *mut Uvm, mut a: u64, len: u64, write: bool) -> bool {
    if len == 0 { return true; }
    if a < USER_LO || a.wrapping_add(len) > USER_HI || a.wrapping_add(len) < a { return false; }
    let end = a + len;
    while a < end {
        let v = uvm_find(vm, a);
        if v.is_null() || (*v).prot & VM_READ == 0 || (write && (*v).prot & VM_WRITE == 0) { return false; }
        a = (*v).end;
    }
    true
}

/* ---------------- copying to and from the current process ---------------- */

/// The current process's address space.
pub unsafe fn cur_vm() -> *mut Uvm { (*(*lx_current()).proc_).vm }
#[inline] unsafe fn get_cr3() -> usize { let v: usize; core::arch::asm!("mov {}, cr3", out(reg) v, options(nostack)); v }
#[inline] unsafe fn irq_save() -> usize { let f: usize; core::arch::asm!("pushf; pop {}; cli", out(reg) f, options(nostack)); f }
#[inline] unsafe fn irq_restore(f: usize) { core::arch::asm!("push {}; popf", in(reg) f, options(nostack)); }
/// Copy with the process's page tables loaded: the caller may be a kernel task
/// (the compositor copying window pixels), whose own address space does not map
/// the user virtual address. Restores the caller's tables afterwards.
unsafe fn with_vm<F: FnOnce()>(vm: *mut Uvm, f: F) {
    let flags = irq_save();
    let old = get_cr3();
    let want = (*vm).pml4 as usize;
    if old != want { set_cr3(want); }
    f();
    if old != want { set_cr3(old); }
    irq_restore(flags);
}
/// Copy in from user memory. Each page is faulted in immediately before it is
/// copied, so a reclaim triggered while faulting a later page cannot swap out
/// a page we are about to touch under with_vm.
pub unsafe fn uin<T>(vm: *mut Uvm, dst: *mut T, src: u64, n: u64) -> bool {
    if !uvm_check(vm, src, n, false) { return false; }
    let mut done = 0u64;
    while done < n {
        let at = src.wrapping_add(done);
        let k = (n - done).min(PAGE - (at & (PAGE - 1)));
        if !uvm_touch(vm, at, k, false) { return false; }
        with_vm(vm, || ptr::copy(at as *const u8, (dst as *mut u8).add(done as usize), k as usize));
        done += k;
    }
    true
}
pub unsafe fn uout<T>(vm: *mut Uvm, dst: u64, src: *const T, n: u64) -> bool {
    if !uvm_check(vm, dst, n, true) { return false; }
    let mut done = 0u64;
    while done < n {
        let at = dst.wrapping_add(done);
        let k = (n - done).min(PAGE - (at & (PAGE - 1)));
        if !uvm_touch(vm, at, k, true) { return false; }
        with_vm(vm, || ptr::copy((src as *const u8).add(done as usize), at as *mut u8, k as usize));
        done += k;
    }
    true
}
/// A value from user memory.
pub unsafe fn uget<T: Copy>(vm: *mut Uvm, src: u64) -> Option<T> {
    let mut v = core::mem::MaybeUninit::<T>::zeroed();
    if uin(vm, v.as_mut_ptr(), src, core::mem::size_of::<T>() as u64) { Some(v.assume_init()) } else { None }
}
pub unsafe fn uput<T: Copy>(vm: *mut Uvm, dst: u64, v: &T) -> bool { uout(vm, dst, v, core::mem::size_of::<T>() as u64) }
