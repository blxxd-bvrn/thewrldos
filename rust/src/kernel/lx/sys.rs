//! The Linux system call dispatcher (was src/linux/syscall.c, x86-64 numbers): memory,
//! time, identity, thread-local storage, futexes, signals, exit. File calls are in fs.rs,
//! pipes and sockets in ipc.rs. Unknown calls return -ENOSYS and are logged once.

use super::*;
use super::mem::*;
use super::sig::*;
use super::fs::{lx_fd_get, lx_fd_alloc, lx_file_put, epoch_of, O_NONBLOCK};
use super::proc_::*;
use core::ptr::{self, null_mut};

/* ---------------- time ---------------- */
/* One time base for everything: the 1 ms timer tick, refined by the TSC counted from the last
 * tick (src/kernel/drivers.c stores it as tick_tsc). So the clock never steps backwards, a
 * deadline in whole ticks is never reached before the clock shows it, and the real-time clock
 * moves with the monotonic one. */
extern "C" { static tick_tsc: u64; fn vfs_node_ref(n: *mut Vnode); }
/* Keep in step with TIMER_HZ in src/include/kernel.h: timer_ticks() advances by this many
 * milliseconds per interrupt, while the TSC gives sub-tick precision. */
const TICK_MS: u64 = 4;
static mut TSC_PER_MS: u64 = 0;
static mut LAST_NS: u64 = 0;
/// Nanoseconds since boot.
pub(super) unsafe fn mono_ns() -> u64 {
    if TSC_PER_MS == 0 {
        let a = rdtsc();
        let t0 = timer_ticks();
        task_sleep(5);
        TSC_PER_MS = ((rdtsc() - a) / timer_ticks().wrapping_sub(t0).max(1) as u64).max(1);
    }
    let (t, base, now) = loop {
        let t = timer_ticks();
        let base = ptr::read_volatile(ptr::addr_of!(tick_tsc));
        let now = rdtsc();
        if timer_ticks() == t { break (t, base, now); }
    };
    let sub = if base == 0 {
        0
    } else {
        let mut delta = now.wrapping_sub(base);
        if delta > TSC_PER_MS.saturating_mul(TICK_MS) { delta = TSC_PER_MS.saturating_mul(TICK_MS); }
        (delta.saturating_mul(1_000_000) / TSC_PER_MS).min(TICK_MS * 1_000_000 - 1)
    };
    let ns = (t as u64 * 1_000_000 + sub).max(LAST_NS);
    LAST_NS = ns;
    ns
}
static mut BOOT_EPOCH_NS: u64 = 0;
static mut BOOT_MONO_NS: u64 = 0;
/// Nanoseconds since 1970 (UTC): the RTC read once, then the monotonic clock.
pub(super) unsafe fn real_ns() -> u64 {
    if BOOT_EPOCH_NS == 0 {
        let mut t = RtcTime::default();
        rtc_read(&mut t);                                       /* the RTC keeps UTC */
        BOOT_MONO_NS = mono_ns();
        BOOT_EPOCH_NS = (epoch_of([t.year, t.month, t.day, t.hour, t.minute, t.second]) as u64).wrapping_mul(1_000_000_000).max(1);
    }
    BOOT_EPOCH_NS.wrapping_add(mono_ns().wrapping_sub(BOOT_MONO_NS))
}
unsafe fn epoch_ms() -> i64 { (real_ns() / 1_000_000) as i64 }
/// The tick (timer_ticks) at which the monotonic clock has certainly reached `ns`.
pub(super) fn tick_at(ns: u64) -> u32 { (ns.div_ceil(1_000_000).div_ceil(TICK_MS) * TICK_MS) as u32 }
fn ns_ts(ns: u64) -> [i64; 2] { [(ns / 1_000_000_000) as i64, (ns % 1_000_000_000) as i64] }
fn ts_ns(ts: [i64; 2]) -> u64 { if ts[0] < 0 || ts[1] < 0 { 0 } else { (ts[0] as u64).saturating_mul(1_000_000_000).saturating_add(ts[1] as u64) } }
unsafe fn sys_clock_gettime(vm: *mut Uvm, clk: u64, ut: u64) -> i64 {
    let ts = match clk {
        0 | 5 | 8 | 11 => ns_ts(real_ns()),                                             /* REALTIME, _COARSE, _ALARM, TAI */
        1 | 4 | 6 | 7 | 9 => ns_ts(mono_ns()),                                        /* MONOTONIC, RAW, COARSE, BOOTTIME */
        2 | 3 => ns_ts((*task_current()).cpu_ms as u64 * 1_000_000),                   /* process / thread CPU time */
        _ => return -EINVAL,
    };
    if uput(vm, ut, &ts) { 0 } else { -EFAULT }
}
unsafe fn sleep_ns(ns: u64) -> i64 {
    if ns == 0 {
        if interrupted() { return -EINTR; }
        task_yield();
        return 0;
    }
    let end = tick_at(mono_ns().saturating_add(ns.min(0x7FFF_FFFF * 1_000_000)));
    while end.wrapping_sub(timer_ticks()) as i32 > 0 {
        if interrupted() { return -EINTR; }
        let left = end.wrapping_sub(timer_ticks());
        wait_event(left);
    }
    0
}

/* ---------------- futex ---------------- */
struct FWait { p: *mut LxProc, addr: u64, _t: *mut Task, woken: bool, bitset: u32, next: *mut FWait }
static mut FWAITERS: *mut FWait = null_mut();
pub unsafe fn lx_futex_wake(p: *mut LxProc, a: u64, mut n: i32) {
    let mut woke = 0;
    let mut w = FWAITERS;
    while !w.is_null() && n > 0 {
        if (*w).p == p && (*w).addr == a && !(*w).woken { (*w).woken = true; n -= 1; woke += 1; }
        w = (*w).next;
    }
    if woke > 0 { wake_events(); }
}
unsafe fn sys_futex(p: *mut LxProc, uaddr: u64, op: c_int, val: u32, utime: u64, uaddr2: u64, val3: u32) -> i64 {
    let cmd = op & 0x7F;
    let vm = (*p).vm;
    if !uvm_check(vm, uaddr, 4, false) { return -EFAULT; }
    match cmd {
        0 | 9 => {                                               /* FUTEX_WAIT, FUTEX_WAIT_BITSET */
            if ptr::read_volatile(uaddr as *const u32) != val { return -EAGAIN; }
            let mut deadline = 0u32;
            let mut timed = false;
            if utime != 0 {
                let Some(ts) = uget::<[i64; 2]>(vm, utime) else { return -EFAULT };
                let t = ts_ns(ts);
                let now = mono_ns();
                let rel = if cmd == 9 {                          /* absolute, on the monotonic or (FUTEX_CLOCK_REALTIME) the real-time clock */
                    let base = if op & 256 != 0 { real_ns() } else { now };
                    t.saturating_sub(base)
                } else { t };
                deadline = tick_at(now.saturating_add(rel.min(0x7FFF_FFFF * 1_000_000)));
                timed = true;
            }
            let w = kmalloc(core::mem::size_of::<FWait>()) as *mut FWait;
            ptr::write(w, FWait { p, addr: uaddr, _t: task_current(), woken: false, bitset: if cmd == 9 { val3 } else { 0xFFFF_FFFF }, next: FWAITERS });
            FWAITERS = w;
            let mut r = 0;
            while !(*w).woken {
                if (*p).exiting { break; }
                if interrupted() { r = -EINTR; break; }
                if timed {
                    let left = deadline.wrapping_sub(timer_ticks()) as i32;
                    if left <= 0 { r = -ETIMEDOUT; break; }
                    wait_event(left as u32);
                } else { wait_event(0); }
            }
            let mut pp: *mut *mut FWait = ptr::addr_of_mut!(FWAITERS);
            while !(*pp).is_null() { if *pp == w { *pp = (*w).next; break; } pp = ptr::addr_of_mut!((**pp).next); }
            kfree(w as *mut c_void);
            r
        }
        1 | 10 => {                                              /* FUTEX_WAKE, FUTEX_WAKE_BITSET */
            let mut n = 0;
            let mut w = FWAITERS;
            while !w.is_null() && n < val as i32 {
                if (*w).p == p && (*w).addr == uaddr && !(*w).woken && (cmd == 1 || (*w).bitset & val3 != 0) { (*w).woken = true; n += 1; }
                w = (*w).next;
            }
            if n > 0 { wake_events(); }
            n as i64
        }
        3 | 4 => {                                               /* FUTEX_REQUEUE, FUTEX_CMP_REQUEUE */
            if cmd == 4 && ptr::read_volatile(uaddr as *const u32) != val3 { return -EAGAIN; }
            let (mut n, mut moved) = (0i32, 0i32);
            let mut w = FWAITERS;
            while !w.is_null() {
                if (*w).p == p && (*w).addr == uaddr && !(*w).woken {
                    if n < val as i32 { (*w).woken = true; n += 1; }
                    else if moved < utime as i32 { (*w).addr = uaddr2; moved += 1; }
                }
                w = (*w).next;
            }
            if n > 0 || moved > 0 { wake_events(); }
            n as i64
        }
        _ => -ENOSYS,
    }
}

/* ---------------- memory ---------------- */
const MAP_SHARED: u64 = 1;
const MAP_FIXED: u64 = 0x10;
const MAP_ANON: u64 = 0x20;
const MAP_FIXED_NOREPLACE: u64 = 0x100000;
fn prot_of(p: u64) -> c_int {
    (if p & 1 != 0 { VM_READ } else { 0 }) | (if p & 2 != 0 { VM_WRITE | VM_READ } else { 0 }) | (if p & 4 != 0 { VM_EXEC | VM_READ } else { 0 })
}
unsafe fn sys_mmap(p: *mut LxProc, a: u64, len: u64, prot: u64, flags: u64, fd: i64, off: u64) -> i64 {
    if len == 0 || off & (PAGE - 1) != 0 { return -EINVAL; }
    if len > (1u64 << 46) { return -ENOMEM; }
    let fixed = flags & (MAP_FIXED | MAP_FIXED_NOREPLACE) != 0;
    let vm = (*p).vm;
    if flags & MAP_FIXED_NOREPLACE != 0 && !uvm_find(vm, a).is_null() { return -EEXIST; }
    let (mut data, mut size, mut node): (*const u8, u64, *mut Vnode) = (ptr::null(), 0, null_mut());
    let mut anon = flags & MAP_ANON != 0;
    if !anon {
        let f = lx_fd_get(p, fd);
        if f.is_null() { return -EBADF; }
        if (*f).ty == FD_SHM {                                   /* memfd or /dev/shm */
            return uvm_map_shm(vm, a, len, prot_of(prot), flags & MAP_SHARED != 0, fixed, (*f).obj as *mut ShmObj, off);
        }
        if (*f).ty == FD_WINDOW {                                /* a window's pixels */
            let o = super::win::lxwin_buffer((*f).obj);
            if o.is_null() { return -ENODEV; }
            return uvm_map_shm(vm, a, len, prot_of(prot), true, fixed, o, off);
        }
        if (*f).ty == FD_ZERO { anon = true; }                   /* like anonymous */
        else if (*f).ty != FD_FILE { return -ENODEV; }
        else {
            if flags & MAP_SHARED != 0 && !(*f).node.is_null() {           /* every process mapping the file shares its pages */
                if prot & 2 != 0 && (*f).oflags & 3 == 0 { return -EACCES; }
                let node = (*f).node;
                let o = super::locks::filemap_get(node, off.saturating_add(palign(len)));
                if o.is_null() { return -ENOMEM; }
                let r = uvm_map_shm(vm, a, len, prot_of(prot), true, fixed, o, off);
                if r >= 0 { let v = uvm_find(vm, r as u64); if !v.is_null() { (*v).fnode = node; vfs_node_ref(node); } }
                else { super::locks::filemap_unmapped(node, o); }
                return r;
            }
            data = (*(*f).node).data(); size = (*(*f).node).size() as u64; node = (*f).node;
        }
    }
    if anon && flags & MAP_SHARED != 0 {                         /* shared anonymous: shared with children after fork */
        let o = shm_new(None);
        if o.is_null() { return -ENOMEM; }
        let rr = shm_resize(o, palign(len));
        let r = if rr != 0 { rr } else { uvm_map_shm(vm, a, len, prot_of(prot), true, fixed, o, 0) };
        shm_unref(o);                                            /* the mapping holds it now */
        return r;
    }
    uvm_map(vm, a, len, prot_of(prot), if flags & MAP_SHARED != 0 { VMF_SHARED } else { VMF_PRIVATE }, fixed, data, size, off, node)
}
unsafe fn sys_mincore(vm: *mut Uvm, addr: u64, len: u64, vec: u64) -> i64 {
    if addr & (PAGE - 1) != 0 { return -EINVAL; }
    if len == 0 { return 0; }
    if addr < USER_LO || addr >= USER_HI || addr.wrapping_add(len) > USER_HI || addr.wrapping_add(len) < addr { return -ENOMEM; }
    let npages = palign(len) / PAGE;
    let mut p = addr;
    let mut i = 0u64;
    while i < npages {
        let v = uvm_find(vm, p);
        if v.is_null() { return -ENOMEM; }
        let res: u8 = if !pte_lookup(vm, p).is_null() { 1 } else { 0 };
        if !uput(vm, vec.wrapping_add(i), &res) { return -EFAULT; }
        p += PAGE;
        i += 1;
    }
    0
}
unsafe fn sys_mlock(vm: *mut Uvm, addr: u64, len: u64, flags: u64) -> i64 {
    if flags & !1 != 0 { return -EINVAL; }                  /* only MLOCK_ONFAULT (accepted as a plain lock) */
    if addr & (PAGE - 1) != 0 { return -EINVAL; }
    if len == 0 { return 0; }
    let end = match addr.checked_add(len).and_then(|x| x.checked_add(PAGE - 1)) {
        Some(v) => v & !(PAGE - 1),
        None => return -EINVAL,
    };
    if end <= addr || addr < USER_LO || end > USER_HI { return -ENOMEM; }
    let mut x = addr;
    while x < end {
        let v = uvm_find(vm, x);
        if v.is_null() { return -ENOMEM; }
        x = (*v).end;
    }
    let mut v = (*vm).vmas;
    while !v.is_null() {
        if (*v).start < end && (*v).end > addr {
            let s = (*v).start.max(addr);
            let e = (*v).end.min(end);
            let was_locked = (*v).flags & VMF_LOCK != 0;
            (*v).flags |= VMF_LOCK;
            if (*v).prot != 0 && !uvm_touch(vm, s, e - s, false) {
                if !was_locked { (*v).flags &= !VMF_LOCK; }
                return -ENOMEM;
            }
        }
        v = (*v).next;
    }
    0
}
unsafe fn sys_munlock(vm: *mut Uvm, addr: u64, len: u64) -> i64 {
    if addr & (PAGE - 1) != 0 { return -EINVAL; }
    if len == 0 { return 0; }
    let end = match addr.checked_add(len).and_then(|x| x.checked_add(PAGE - 1)) {
        Some(v) => v & !(PAGE - 1),
        None => return 0,
    };
    if end <= addr { return 0; }
    let mut v = (*vm).vmas;
    while !v.is_null() {
        if (*v).start < end && (*v).end > addr { (*v).flags &= !VMF_LOCK; }
        v = (*v).next;
    }
    0
}
unsafe fn sys_brk(p: *mut LxProc, want: u64) -> i64 {
    let vm = (*p).vm;
    if want < (*vm).brk_start { return (*vm).brk as i64; }
    let old_end = palign((*vm).brk);
    let new_end = palign(want);
    if new_end > old_end {
        let mut v = (*vm).vmas;
        while !v.is_null() { if (*v).start < new_end && (*v).end > old_end { return (*vm).brk as i64; } v = (*v).next; }   /* would run into a mapping */
        if uvm_map(vm, old_end, new_end - old_end, VM_READ | VM_WRITE, VMF_HEAP, true, ptr::null(), 0, 0, null_mut()) < 0 { return (*vm).brk as i64; }
    } else if new_end < old_end { uvm_unmap(vm, new_end, old_end - new_end); }
    (*vm).brk = want;
    want as i64
}
unsafe fn sys_mremap(p: *mut LxProc, old: u64, olen: u64, nlen: u64, flags: u64, naddr: u64) -> i64 {
    let (olen, nlen) = (palign(olen), palign(nlen));
    let vm = (*p).vm;
    let v = uvm_find(vm, old);
    if v.is_null() || old & (PAGE - 1) != 0 { return -EFAULT; }
    if nlen <= olen { if nlen < olen { uvm_unmap(vm, old + nlen, olen - nlen); } return old as i64; }
    /* grow in place if the space after it is free */
    let mut free_after = flags & 2 == 0;
    let mut w = (*vm).vmas;
    while !w.is_null() && free_after { if (*w).start < old.wrapping_add(nlen) && (*w).end > old.wrapping_add(olen) { free_after = false; } w = (*w).next; }
    if free_after && (*v).end == old.wrapping_add(olen) && (*v).fdata.is_null() { (*v).end = old + nlen; return old as i64; }
    if flags & 1 == 0 { return -ENOMEM; }                       /* MREMAP_MAYMOVE */
    let dst = uvm_map(vm, if flags & 2 != 0 { naddr } else { 0 }, nlen, (*v).prot | VM_WRITE, (*v).flags, flags & 2 != 0, ptr::null(), 0, 0, null_mut());
    if dst < 0 { return dst; }
    ptr::copy(old as *const u8, dst as *mut u8, olen as usize);   /* both are mapped in the current address space */
    let prot = (*v).prot;
    uvm_unmap(vm, old, olen);
    if prot & VM_WRITE == 0 { uvm_protect(vm, dst as u64, nlen, prot); }
    dst
}

/* ---------------- misc ---------------- */
unsafe fn sys_uname(vm: *mut Uvm, u: u64) -> i64 {
    let mut b = [0u8; 390];
    for (at, s) in [(0usize, &b"Linux"[..]), (65, b"wrld"), (130, b"6.6.0-wrld"), (195, b"#1 SMP THE WRLD OS"), (260, b"x86_64"), (325, b"(none)")] {
        b[at..at + s.len()].copy_from_slice(s);
    }
    if uout(vm, u, b.as_ptr(), 390) { 0 } else { -EFAULT }
}
static mut WARNED: [u8; 512] = [0; 512];
static mut RND_S: u64 = 0xD1B5_4A32_D192_ED03;

/// read/write/readv/writev on the Linux-layer descriptors whose I/O lives in ipc.rs.
/// file_read/file_write in fs.rs do not know these types, so they are dispatched here.
unsafe fn sys_special_fd_io(p: *mut LxProc, nr: i64, a0: u64, a1: u64, a2: u64) -> Option<i64> {
    if !matches!(nr, 0 | 1 | 17 | 18 | 19 | 20) { return None; }
    let f = lx_fd_get(p, a0 as i64);
    if f.is_null() || !matches!((*f).ty, FD_SIGNALFD | FD_INOTIFY) { return None; }
    if nr == 17 || nr == 18 { return Some(-ESPIPE); }
    let nb = (*f).oflags & O_NONBLOCK != 0;
    let vm = (*p).vm;
    if nr == 19 || nr == 20 {
        let mut total = 0i64;
        let mut i = 0u64;
        while i < a2 && i < 1024 {
            let Some(v) = uget::<[u64; 2]>(vm, a1.wrapping_add(i * 16)) else { return Some(-EFAULT); };
            i += 1;
            if v[1] == 0 { continue; }
            if !uvm_check(vm, v[0], v[1], nr == 19) { return Some(-EFAULT); }
            let k = if nr == 19 {
                super::ipc::lx_ipc_read(f, v[0] as *mut u8, v[1], nb)
            } else {
                super::ipc::lx_ipc_write(f, v[0] as *const u8, v[1], nb)
            };
            if k < 0 { return Some(if total != 0 { total } else { k }); }
            total += k;
            if (k as u64) < v[1] { break; }
        }
        return Some(total);
    }
    if !uvm_check(vm, a1, a2, nr == 0) { return Some(-EFAULT); }
    Some(if nr == 0 {
        super::ipc::lx_ipc_read(f, a1 as *mut u8, a2, nb)
    } else {
        super::ipc::lx_ipc_write(f, a1 as *const u8, a2, nb)
    })
}

/* clone3: struct clone_args (8-byte fields, 88 bytes in the current layout). */
unsafe fn sys_clone3(r: *mut Regs, uargs: u64, size: u64) -> i64 {
    if size < 64 { return -EINVAL; }
    if size > 4096 { return -E2BIG; }
    let th = lx_current();
    if th.is_null() { return -EINVAL; }
    let vm = (*(*th).proc_).vm;
    let mut raw = [0u8; 88];
    let n = size.min(88) as usize;
    if !uin(vm, raw.as_mut_ptr(), uargs, n as u64) { return -EFAULT; }
    if size > 88 {
        let extra = size - 88;
        let mut off = 0u64;
        let mut tmp = [0u8; 128];
        while off < extra {
            let chunk = (extra - off).min(128);
            if !uin(vm, tmp.as_mut_ptr(), uargs.wrapping_add(88 + off), chunk) { return -EFAULT; }
            for &b in &tmp[..chunk as usize] { if b != 0 { return -E2BIG; } }
            off += chunk;
        }
    }
    let g = |o: usize| u64::from_le_bytes([raw[o], raw[o + 1], raw[o + 2], raw[o + 3], raw[o + 4], raw[o + 5], raw[o + 6], raw[o + 7]]);
    let flags = g(0);
    let pidfd = g(8);
    let child_tid = g(16);
    let parent_tid = g(24);
    let exit_signal = g(32);
    let stack = g(40);
    let stack_size = g(48);
    let tls = g(56);
    let set_tid = g(64);
    let set_tid_size = g(72);
    let cgroup = g(80);
    const CLONE_PIDFD: u64 = 0x1000;
    const CLONE_VM: u64 = 0x100;
    const CLONE_SIGHAND: u64 = 0x800;
    const CLONE_THREAD: u64 = 0x10000;
    const CLONE_PARENT_SETTID: u64 = 0x100000;
    const CLONE_CHILD_CLEARTID: u64 = 0x200000;
    const CLONE_CHILD_SETTID: u64 = 0x1000000;
    const SUPPORTED: u64 = 0x100 | 0x200 | 0x400 | 0x800 | 0x4000 | 0x8000 | 0x10000 | 0x40000 |
        0x80000 | 0x100000 | 0x200000 | 0x400000 | 0x800000 | 0x1000000;
    const UNSUPPORTED: u64 = CLONE_PIDFD | 0x20000 | 0x2000000 | 0x4000000 | 0x8000000 |
        0x10000000 | 0x20000000 | 0x40000000 | 0x80000000 | 0x1_0000_0000 | 0x2_0000_0000;
    if flags & !(SUPPORTED | UNSUPPORTED) != 0 { return -EINVAL; }
    if flags & UNSUPPORTED != 0 { return -ENOSYS; }
    /* glibc's pthread_create fills pidfd with &pd->tid even without CLONE_PIDFD;
     * the kernel only uses the field when CLONE_PIDFD is set (which we handle
     * above as ENOSYS so glibc falls back to clone). Ignore it otherwise. */
    let _ = pidfd;
    if set_tid_size != 0 {
        if set_tid == 0 { return -EINVAL; }
        return -ENOSYS;
    }
    if set_tid != 0 { return -EINVAL; }
    if cgroup != 0 { return -ENOSYS; }
    if exit_signal > LX_NSIG as u64 { return -EINVAL; }
    if flags & CLONE_THREAD != 0 && exit_signal != 0 { return -EINVAL; }
    if flags & CLONE_SIGHAND != 0 && flags & CLONE_VM == 0 { return -EINVAL; }
    if flags & (CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID) != 0 && child_tid == 0 { return -EINVAL; }
    if flags & CLONE_PARENT_SETTID != 0 && parent_tid == 0 { return -EINVAL; }
    let stack_top = if stack_size != 0 {
        if stack_size & 0xf != 0 { return -EINVAL; }
        match stack.checked_add(stack_size) { Some(v) => v, None => return -EINVAL }
    } else { stack };
    if stack_top != 0 && (stack_top < USER_LO || stack_top > USER_HI) { return -EINVAL; }
    lx_clone(r, flags, stack_top, parent_tid, child_tid, tls)
}

pub unsafe fn lx_syscall(r: *mut Regs) -> i64 {
    let t = lx_current();
    if t.is_null() { return -ENOSYS; }
    let p = (*t).proc_;
    let nr = (*r).eax as i32 as i64;
    let (a0, a1, a2, a3, a4, a5) = ((*r).edi, (*r).esi, (*r).edx, (*r).r10, (*r).r8, (*r).r9);
    let mut handled = false;
    if let Some(res) = sys_special_fd_io(p, nr, a0, a1, a2) { return res; }
    let fr = super::fs::lx_sys_file(t, nr, r, &mut handled);
    if handled { return fr; }
    let ir = super::ipc::lx_sys_ipc(t, nr, r, &mut handled);
    if handled { return ir; }
    let vm = (*p).vm;
    match nr {
        9 => sys_mmap(p, a0, a1, a2, a3, a4 as i64, a5),
        10 => uvm_protect(vm, a0, a1, prot_of(a2)),
        11 => { if a0 & (PAGE - 1) != 0 { return -EINVAL; } uvm_unmap(vm, a0, a1) }
        12 => sys_brk(p, a0),
        25 => sys_mremap(p, a0, a1, a2, a3, a4),
        27 => sys_mincore(vm, a0, a1, a2),
        28 => {                                                  /* madvise */
            let start = a0 & !(PAGE - 1);
            let end = palign(a0.wrapping_add(a1));
            match a2 as i32 {
                4 | 8 => uvm_dontneed(vm, start, end),          /* MADV_DONTNEED / MADV_FREE */
                3 => { if uvm_check(vm, a0, a1, false) { let _ = uvm_touch(vm, a0, a1, false); } }   /* MADV_WILLNEED */
                21 => { let _ = uvm_reclaim_range(vm, start, end); }                                     /* MADV_PAGEOUT */
                _ => {}
            }
            0
        }
        26 => { super::locks::msync((*p).vm, a0, a1); 0 }       /* msync */
        149 => sys_mlock(vm, a0, a1, 0),                    /* mlock */
        150 => sys_munlock(vm, a0, a1),                     /* munlock */
        325 => sys_mlock(vm, a0, a1, a2),                   /* mlock2 */
        151 | 152 => 0,                                     /* mlockall, munlockall */
        13 => {                                                  /* rt_sigaction */
            if a0 < 1 || a0 > LX_NSIG as u64 || a0 == 9 || a0 == 19 { return -EINVAL; }
            if a3 != 0 && a3 != 8 { return -EINVAL; }
            let slot = ptr::addr_of_mut!((*p).acts[(a0 - 1) as usize]);
            if a2 != 0 && !uput(vm, a2, &*slot) { return -EFAULT; }
            if a1 != 0 {
                let Some(mut na) = uget::<SigAction>(vm, a1) else { return -EFAULT };
                if na.handler == 0 || na.handler == 1 { na.flags = 0; na.restorer = 0; na.mask = 0; }
                *slot = na;
            }
            0
        }
        14 => {                                                  /* rt_sigprocmask */
            if a3 != 0 && a3 != 8 { return -EINVAL; }
            let old = (*t).sigmask;
            if a1 != 0 {
                let Some(mut set) = uget::<u64>(vm, a1) else { return -EFAULT };
                set &= !((1u64 << 8) | (1u64 << 18));            /* SIGKILL, SIGSTOP */
                match a0 { 0 => (*t).sigmask |= set, 1 => (*t).sigmask &= !set, 2 => (*t).sigmask = set, _ => return -EINVAL }
            }
            if a2 != 0 && !uput(vm, a2, &old) { return -EFAULT; }
            0
        }
        131 => {                                                 /* sigaltstack */
            #[repr(C)] #[derive(Clone, Copy, Default)] struct UStack { sp: u64, flags: i32, pad: u32, size: u64 }
            let old = UStack { sp: (*t).alt_sp, flags: if (*t).alt_size != 0 { 0 } else { 2 }, pad: 0, size: (*t).alt_size as u64 };
            if a1 != 0 && !uput(vm, a1, &old) { return -EFAULT; }
            if a0 != 0 {
                let Some(ns) = uget::<UStack>(vm, a0) else { return -EFAULT };
                if ns.flags & 2 != 0 { (*t).alt_sp = 0; (*t).alt_size = 0; (*t).alt_flags = 2; }
                else {
                    if ns.flags & !(1 | 0x8000_0000u32 as i32) != 0 { return -EINVAL; }
                    if ns.sp == 0 || ns.size < 2048 { return -ENOMEM; }
                    (*t).alt_sp = ns.sp; (*t).alt_size = ns.size as u32; (*t).alt_flags = 0;
                }
            }
            0
        }
        127 => lx_signal_pending(t, a0, a1),
        128 => lx_signal_sigtimedwait(p, a0, a1, a2, a3),
        130 => lx_signal_sigsuspend(a0, a1),
        15 => lx_rt_sigreturn(r),
        16 => {                                                  /* ioctl */
            let f = lx_fd_get(p, a0 as i64); if f.is_null() { return -EBADF; }
            if (*f).ty == FD_WINDOW { return super::win::lxwin_ioctl((*f).obj, a1, a2, vm); }
            if (*f).ty == FD_DSP { return super::dsp::dsp_ioctl((*f).obj, a1 as u32 as u64, a2, vm); }   /* the request is an unsigned int */
            if (*f).ty != FD_CONSOLE { return -ENOTTY; }
            match a1 {
                0x5401 => {                                      /* TCGETS: struct termios (kernel layout, 36 bytes) */
                    /* ICRNL|IXON, OPOST|ONLCR, B38400|CS8|CREAD, ISIG|ICANON|IEXTEN. No ECHO: the console
                     * window edits and echoes the line itself, so a program's own line editor must
                     * not echo it a second time; they read lines as typed. */
                    let mut tio = [0u8; 36];
                    tio[0..4].copy_from_slice(&0x500u32.to_le_bytes()); tio[4..8].copy_from_slice(&0x5u32.to_le_bytes());
                    tio[8..12].copy_from_slice(&0xBFu32.to_le_bytes()); tio[12..16].copy_from_slice(&0x8003u32.to_le_bytes());
                    if uout(vm, a2, tio.as_ptr(), 36) { 0 } else { -EFAULT }
                }
                0x5402 | 0x5403 | 0x5404 => 0,                   /* TCSETS* */
                0x5413 => { let ws: [u16; 4] = [25, 80, 640, 400]; if uput(vm, a2, &ws) { 0 } else { -EFAULT } }   /* TIOCGWINSZ */
                0x540F | 0x5429 => { let pg: i32 = (*p).pid; if uput(vm, a2, &pg) { 0 } else { -EFAULT } }       /* TIOCGPGRP, TIOCGSID */
                /* a shell taking the terminal, flushing it or setting its size: one console per program here */
                0x5410 | 0x540E | 0x5422 | 0x540B | 0x540A | 0x5409 | 0x5414 => 0,
                0x541B => { let avail: i32 = 0; if uput(vm, a2, &avail) { 0 } else { -EFAULT } }                 /* FIONREAD */
                _ => -ENOTTY,
            }
        }
        32 | 33 | 292 => {                                       /* dup, dup2, dup3 */
            let f = lx_fd_get(p, a0 as i64); if f.is_null() { return -EBADF; }
            if nr == 32 { let fd = lx_fd_alloc(p, f, 0); if fd >= 0 { (*f).refs += 1; } return fd; }
            if a1 >= LX_MAXFD as u64 { return -EBADF; }
            if a0 == a1 { return if nr == 292 { -EINVAL } else { a1 as i64 }; }
            if !(*p).fds[a1 as usize].is_null() { super::locks::on_close(p, (*p).fds[a1 as usize]); lx_file_put((*p).fds[a1 as usize]); }
            (*p).fds[a1 as usize] = f; (*f).refs += 1; (*p).fdflags[a1 as usize] = if nr == 292 && a2 & 0o2000000 != 0 { 1 } else { 0 };
            a1 as i64
        }
        73 => { let f = lx_fd_get(p, a0 as i64); if f.is_null() { -EBADF } else { super::locks::flock(f, a1) } }   /* flock */
        72 => {                                                  /* fcntl */
            let f = lx_fd_get(p, a0 as i64); if f.is_null() { return -EBADF; }
            match a1 {
                0 | 1030 => { let fd = lx_fd_alloc(p, f, a2 as i32 as i64); if fd >= 0 { (*f).refs += 1; (*p).fdflags[fd as usize] = (a1 == 1030) as c_int; } fd }
                1 => (*p).fdflags[a0 as usize] as i64,
                2 => { (*p).fdflags[a0 as usize] = (a2 & 1) as c_int; 0 }
                3 => (*f).oflags as i64,
                4 => { (*f).oflags = ((*f).oflags & !(0o2000 | 0o4000)) | (a2 as c_int & (0o2000 | 0o4000)); 0 }
                5 | 6 | 7 | 36 | 37 | 38 => super::locks::fcntl_lock(p, f, a1, a2),   /* record locks, and OFD locks */
                1033 => {                                        /* F_ADD_SEALS */
                    if (*f).ty != FD_SHM { return -EINVAL; }
                    let o = (*f).obj as *mut ShmObj;
                    if (*o).seals & SHM_SEAL_SEAL != 0 { return -EPERM; }
                    if a2 & !31 != 0 { return -EINVAL; }
                    (*o).seals |= a2 as u32;
                    0
                }
                1034 => if (*f).ty == FD_SHM { (*((*f).obj as *mut ShmObj)).seals as i64 } else { -EINVAL },   /* F_GET_SEALS */
                _ => -EINVAL,
            }
        }
        271 => {                                                 /* ppoll: poll with a timespec (GStreamer's clocks wait this way) */
            let tmo: i64 = if a2 == 0 { -1 } else {
                let Some(ts) = uget::<[i64; 2]>(vm, a2) else { return -EFAULT };
                if ts[0] < 0 || ts[1] < 0 { return -EINVAL; }
                ts[0].saturating_mul(1000).saturating_add((ts[1] + 999_999) / 1_000_000).min(i32::MAX as i64)
            };
            let (oax, odx) = ((*r).eax, (*r).edx);
            (*r).eax = 7; (*r).edx = tmo as i32 as u64;
            let res = lx_syscall(r);
            (*r).eax = oax; (*r).edx = odx;                      /* the caller's registers as they were */
            res
        }
        7 => {                                                   /* poll */
            let tmo = a2 as i32;                                 /* an int: -1 waits for ever */
            let deadline = timer_ticks().wrapping_add(if tmo > 0 { tmo as u32 } else { 0 });
            loop {
                let mut ready = 0i64;
                let mut i = 0u64;
                let mut wake_at: u32 = 0;                        /* 0: only an event or the safety timeout */
                while i < a1 && i < 1024 {
                    let Some(mut pf) = uget::<[i16; 4]>(vm, a0.wrapping_add(i * 8)) else { return -EFAULT };
                    let fd = (pf[0] as u16 as u32 | (pf[1] as u16 as u32) << 16) as i32;
                    let ev = pf[2];
                    let f = if fd < 0 { null_mut() } else { lx_fd_get(p, fd as i64) };
                    let mut rev: i16 = 0;
                    if fd >= 0 {
                        if f.is_null() { rev = 0x20; }                         /* POLLNVAL */
                        else if (FD_FILE..=FD_RANDOM).contains(&(*f).ty) { rev = ev & (1 | 4); }   /* files and devices never block */
                        else {
                            use super::ipc::lx_ipc_ready as rd;
                            if rd(f, 0x001) { rev |= 0x001; }
                            if rd(f, 0x004) { rev |= 0x004; }
                            if rd(f, 0x008) { rev |= 0x008; }
                            if rd(f, 0x010) { rev |= 0x010; }
                            rev &= ev | 0x018;
                            let tt = super::ipc::lx_ipc_timeout(f);
                            if tt != 0 && (wake_at == 0 || tt < wake_at) { wake_at = tt; }
                        }
                    }
                    pf[3] = rev;
                    if rev != 0 { ready += 1; }
                    if !uput(vm, a0 + i * 8, &pf) { return -EFAULT; }
                    i += 1;
                }
                if ready != 0 { return ready; }
                if tmo == 0 { return 0; }
                if tmo > 0 {
                    let left = deadline.wrapping_sub(timer_ticks()) as i32;
                    if left <= 0 { return 0; }
                    if wake_at == 0 || (left as u32) < wake_at { wake_at = left as u32; }
                }
                if (*p).exiting { return -EINTR; }
                wait_event(wake_at);
            }
        }
        24 => { task_yield(); 0 }                                /* sched_yield */
        34 => loop { if lx_block_interrupted(t) { return -EINTR; } wait_event(0); },   /* pause */
        35 | 230 => {                                            /* nanosleep, clock_nanosleep */
            let Some(ts) = uget::<[i64; 2]>(vm, if nr == 35 { a0 } else { a2 }) else { return -EFAULT };
            let mut ns = (ts[0] as u64).wrapping_mul(1_000_000_000).wrapping_add(ts[1] as u64);
            if nr == 230 && a1 & 1 != 0 { let now = if a0 == 0 { real_ns() } else { mono_ns() }; ns = if ns > now { ns - now } else { 0 }; }   /* TIMER_ABSTIME */
            sleep_ns(ns)
        }
        36 => {                                                  /* getitimer: only ITIMER_REAL is real here */
            if a0 != 0 { return -EINVAL; }
            let mut it = [0i64; 4];                              /* { it_interval, it_value } */
            let now = timer_ticks();
            if (*p).alarm_at != 0 && (*p).alarm_at.wrapping_sub(now) as i32 > 0 {
                let left = (*p).alarm_at.wrapping_sub(now);
                it[2] = (left / 1000) as i64; it[3] = ((left % 1000) * 1000) as i64;
            }
            if (*p).alarm_iv != 0 { it[0] = ((*p).alarm_iv / 1000) as i64; it[1] = (((*p).alarm_iv % 1000) * 1000) as i64; }
            if uput(vm, a1, &it) { 0 } else { -EFAULT }
        }
        37 => {                                                  /* alarm */
            let now = timer_ticks();
            let mut old = 0u32;
            if (*p).alarm_at != 0 && (*p).alarm_at.wrapping_sub(now) as i32 > 0 { old = ((*p).alarm_at.wrapping_sub(now) + 999) / 1000; }
            if a0 != 0 { (*p).alarm_at = now.wrapping_add(a0.wrapping_mul(1000).min(0x7FFF_FFFF) as u32); (*p).alarm_sig = 14; (*p).alarm_iv = 0; }
            else { (*p).alarm_at = 0; }
            old as i64
        }
        38 => {                                                  /* setitimer */
            if a0 != 0 { return -EINVAL; }                       /* ITIMER_REAL only */
            let Some(it) = uget::<[i64; 4]>(vm, a1) else { return -EFAULT };
            let now = timer_ticks();
            let mut left = 0u32;
            if (*p).alarm_at != 0 && (*p).alarm_at.wrapping_sub(now) as i32 > 0 { left = (*p).alarm_at.wrapping_sub(now); }
            if a2 != 0 {
                let mut old = [0i64; 4];
                old[2] = (left / 1000) as i64; old[3] = ((left % 1000) * 1000) as i64;
                if (*p).alarm_iv != 0 { old[0] = ((*p).alarm_iv / 1000) as i64; old[1] = (((*p).alarm_iv % 1000) * 1000) as i64; }
                if !uput(vm, a2, &old) { return -EFAULT; }
            }
            let iv = (it[0].max(0) as u64).wrapping_mul(1000).wrapping_add((it[1].max(0) / 1000) as u64);
            let mut ms = (it[2].max(0) as u64).wrapping_mul(1000).wrapping_add((it[3].max(0) / 1000) as u64);
            if ms == 0 && it[3] > 0 { ms = 1; }                  /* under a millisecond still fires */
            (*p).alarm_at = if ms != 0 { now.wrapping_add(ms.min(0x7FFF_FFFF) as u32) } else { 0 };
            (*p).alarm_iv = iv.min(0x7FFF_FFFF) as u32;
            (*p).alarm_sig = 14;
            0
        }
        228 => sys_clock_gettime(vm, a0, a1),
        229 => { let ts: [i64; 2] = [0, 1_000_000]; if a1 != 0 { if uput(vm, a1, &ts) { 0 } else { -EFAULT } } else { 0 } }
        96 => { let us = real_ns() / 1000; let tv: [i64; 2] = [(us / 1_000_000) as i64, (us % 1_000_000) as i64]; if a0 != 0 && !uput(vm, a0, &tv) { return -EFAULT; } 0 }
        201 => { let s = epoch_ms() / 1000; if a0 != 0 { uput(vm, a0, &s); } s }   /* time */
        39 => (*p).pid as i64,
        186 => (*t).tid as i64,
        110 => (*p).ppid as i64,                                 /* getppid */
        102 | 104 | 107 | 108 => 1000,                           /* getuid, getgid, geteuid, getegid */
        118 | 120 => { let id: u32 = 1000; for o in [a0, a1, a2] { if !uput(vm, o, &id) { return -EFAULT; } } 0 }   /* getres[ug]id */
        105 | 106 | 113 | 114 | 117 | 119 => 0,                  /* set*id */
        111 => (*p).pgid as i64,                                /* getpgrp */
        121 => lx_getpgid(p, a0 as c_int),                      /* getpgid */
        124 => lx_getsid(p, a0 as c_int),                       /* getsid */
        109 => lx_setpgid(p, a0 as c_int, a1 as c_int),         /* setpgid */
        112 => lx_setsid(p),                                    /* setsid */
        115 => 0,                                               /* getgroups: none */
        63 => sys_uname(vm, a0),
        95 => { let o = (*p).umask; (*p).umask = (a0 & 0o777) as u32; o as i64 }
        97 | 302 => {                                           /* getrlimit, prlimit64 */
            let (res, out, inp) = if nr == 97 { (a0, a1, 0) } else { (a1, a3, a2) };
            let pid = if nr == 97 { (*p).pid } else { a0 as c_int };
            if res > 15 { return -EINVAL; }
            if pid != 0 && pid != (*p).pid { return -EINVAL; }   /* only the caller's limits */
            if inp != 0 {
                let Some(nl) = uget::<[u64; 2]>(vm, inp) else { return -EFAULT };
                if nl[0] > nl[1] { return -EINVAL; }
                (*p).rlim[res as usize] = nl;
            }
            let lim = (*p).rlim[res as usize];
            if out != 0 && !uput(vm, out, &lim) { return -EFAULT; }
            0
        }
        160 => {                                                 /* setrlimit */
            if a0 > 15 { return -EINVAL; }
            let Some(nl) = uget::<[u64; 2]>(vm, a1) else { return -EFAULT };
            if nl[0] > nl[1] { return -EINVAL; }
            (*p).rlim[a0 as usize] = nl;
            0
        }
        99 => {                                                  /* sysinfo */
            let mut si = [0u8; 112];
            si[0..8].copy_from_slice(&((timer_ticks() / 1000) as i64).to_le_bytes());
            let (total, free) = super::mem::sys_mem();
            si[32..40].copy_from_slice(&total.to_le_bytes()); si[40..48].copy_from_slice(&free.to_le_bytes());
            let (swap_total, swap_free, _, _) = super::mem::swap_stats();
            si[64..72].copy_from_slice(&swap_total.to_le_bytes()); si[72..80].copy_from_slice(&swap_free.to_le_bytes());
            si[80..82].copy_from_slice(&(task_count() as u16).to_le_bytes());
            si[104..108].copy_from_slice(&1u32.to_le_bytes());
            if uout(vm, a0, si.as_ptr(), 112) { 0 } else { -EFAULT }
        }
        98 => { let ru = [0u8; 144]; if uout(vm, a1, ru.as_ptr(), 144) { 0 } else { -EFAULT } }   /* getrusage */
        100 => { let tm: [i64; 4] = [((*task_current()).cpu_ms / 10) as i64, 0, 0, 0]; if a0 != 0 { uput(vm, a0, &tm); } (timer_ticks() / 10) as i64 }   /* times */
        158 => {                                                 /* arch_prctl */
            if a0 == 0x1002 { if a1 >= USER_HI { return -EPERM; } (*t).fsbase = a1; arch_set_user_fs(a1); return 0; }   /* ARCH_SET_FS */
            if a0 == 0x1003 { return if uput(vm, a1, &(*t).fsbase) { 0 } else { -EFAULT }; }                         /* ARCH_GET_FS */
            -EINVAL
        }
        218 => { (*t).clear_child_tid = a0; (*t).tid as i64 }    /* set_tid_address */
        273 => { (*t).robust_list = a0; 0 }                      /* set_robust_list */
        274 => -ENOSYS,                                          /* get_robust_list */
        202 => sys_futex(p, a0, a1 as c_int, a2 as u32, a3, a4, a5 as u32),
        203 => { if a1 < 8 { return -EINVAL; } 0 }               /* sched_setaffinity: accepted; tasks run on the boot CPU */
        221 => if lx_fd_get(p, a0 as i64).is_null() { -EBADF } else { 0 },   /* fadvise64: a hint */
        204 => {                                                 /* sched_getaffinity: every online processor */
            let n = smp_cpu_count().max(1) as u32;
            let need: u64 = if n > 64 { 16 } else { 8 };
            if a1 < need { return -EINVAL; }
            let mut m = [0u8; 16];
            let mut i = 0u32;
            while i < n && i < 128 {
                m[(i / 8) as usize] |= 1u8 << (i % 8);
                i += 1;
            }
            if uout(vm, a2, m.as_ptr(), need) { need as i64 } else { -EFAULT }
        }
        143..=148 => 0,                                          /* sched_* params */
        318 => {                                                 /* getrandom */
            if !uvm_check(vm, a0, a1, true) { return -EFAULT; }
            let d = a0 as *mut u8;
            for i in 0..a1 { RND_S ^= rdtsc().wrapping_add(i); RND_S ^= RND_S << 13; RND_S ^= RND_S >> 7; RND_S ^= RND_S << 17; *d.add(i as usize) = (RND_S >> 24) as u8; }
            a1 as i64
        }
        157 => match a0 as c_int {                              /* prctl */
            1 => { if a1 > LX_NSIG as u64 { return -EINVAL; } (*p).pdeathsig = a1 as u32; 0 }   /* PR_SET_PDEATHSIG */
            2 => { let v = (*p).pdeathsig; if uput(vm, a1, &v) { 0 } else { -EFAULT } }
            3 => { let v: i32 = (*p).dumpable; if uput(vm, a1, &v) { 0 } else { -EFAULT } }
            4 => { (*p).dumpable = (a1 != 0) as c_int; 0 }
            13 => 0,
            14 => if a1 == 0 { 0 } else { -EINVAL },
            15 => {                                              /* PR_SET_NAME */
                let Some(mut nm) = uget::<[u8; 16]>(vm, a1) else { return -EFAULT };
                nm[15] = 0;
                setstr(&mut (*t).comm, &nm); 0
            }
            16 => { let mut nm = [0u8; 16]; setstr(&mut nm, &(*t).comm); if uput(vm, a1, &nm) { 0 } else { -EFAULT } }   /* PR_GET_NAME */
            21 => 0,                                             /* PR_GET_SECCOMP: none */
            22 => -EINVAL,                                       /* PR_SET_SECCOMP: not implemented */
            29 => 0,                                             /* PR_SET_TIMERSLACK (hint) */
            30 => 50000,                                         /* PR_GET_TIMERSLACK */
            38 => { if a1 != 1 || a2 != 0 || a3 != 0 || a4 != 0 { return -EINVAL; } (*p).no_new_privs = true; 0 }   /* PR_SET_NO_NEW_PRIVS */
            39 => (*p).no_new_privs as i64,
            40 => if uput(vm, a1, &(*t).clear_child_tid) { (*t).tid as i64 } else { -EFAULT },   /* PR_GET_TID_ADDRESS */
            _ => -EINVAL,                                        /* not implemented, honestly */
        },
        62 => lx_signal_kill(p, a0 as c_int, a1 as c_int),
        200 => lx_signal_tkill(a0 as c_int, a1 as c_int),
        234 => lx_signal_tgkill(a0 as c_int, a1 as c_int, a2 as c_int),
        56 => lx_clone(r, a0, a1, a2, a3, a4),
        435 => sys_clone3(r, a0, a1),
        57 | 58 => lx_fork(r),                                   /* fork, vfork (vfork does not suspend the parent) */
        59 => lx_execve(r, a0, a1, a2),
        61 => lx_wait4(p, a0 as c_int, a1, a2 as c_int, a3),
        247 => lx_waitid(p, a0 as c_int, a1 as c_int, a2, a3 as c_int),   /* waitid */
        60 => lx_thread_exit(a0 as c_int & 0xFF),
        231 => { lx_exit_group(p, a0 as c_int & 0xFF); 0 }
        334 | 425 | 426 | 427 => -ENOSYS,                        /* rseq, io_uring */
        _ => {
            if (0..512).contains(&nr) && WARNED[nr as usize] == 0 { WARNED[nr as usize] = 1; lxlog!("linux: pid {}: system call {} is not implemented", (*p).pid, nr); }
            -ENOSYS
        }
    }
}
