//! Linux processes (was src/linux/proc.c): ELF loading (position-independent executables
//! and the dynamic loader they name), the initial stack (argv, envp, auxv), threads as
//! kernel tasks, ring-3 faults, preemption, and teardown. The entry points the assembly
//! and the scheduler call are at the end.

use super::*;
use super::mem::*;
use super::sig::*;
use super::fs::{lx_file_put, lx_path};
use crate::lxpath::{self as lp, ElfError};
use alloc::vec::Vec;
use core::ptr::{self, null_mut};

#[allow(clashing_extern_declarations)]
extern "C" {
    fn vfs_resolve(path: *const c_char, cwd: *const c_char) -> *mut Vnode;
    fn vfs_path(n: *mut Vnode, buf: *mut c_char, cap: c_int);
}
pub unsafe fn resolve_w(w: &[u8]) -> *mut Vnode { let z = zstr(w); vfs_resolve(z.as_ptr() as *const c_char, ptr::null()) }
pub unsafe fn node_path(n: *mut Vnode) -> Vec<u8> { let mut b = [0u8; 512]; vfs_path(n, b.as_mut_ptr() as *mut c_char, 512); cstr(&b).to_vec() }
pub unsafe fn node_data<'a>(n: *mut Vnode) -> &'a [u8] {
    let d = (*n).data();
    if d.is_null() { &[] } else { core::slice::from_raw_parts(d, (*n).size() as usize) }
}
pub unsafe fn node_name<'a>(n: *mut Vnode) -> &'a [u8] { cstr((*n).name_bytes()) }
/// path_basename (the WRLD one: after the last \\ or /).
pub fn basename(p: &[u8]) -> &[u8] { let p = cstr(p); &p[crate::vfspath::basename_at(p)..] }

pub fn lx_is_elf_bytes(d: &[u8]) -> bool { lp::is_elf(d) }
#[no_mangle]
pub unsafe extern "C" fn lx_is_elf(d: *const u8, n: u32) -> CBool {
    if d.is_null() { return 0; }
    lp::is_elf(core::slice::from_raw_parts(d, n as usize)) as CBool
}

#[derive(Default)]
struct Loaded { base: u64, entry: u64, phdr: u64, phnum: u64, end: u64, interp: Vec<u8> }

unsafe fn load_elf(vm: *mut Uvm, n: *mut Vnode, dyn_base: u64, out: &mut Loaded, err: &mut [u8]) -> bool {
    let d = node_data(n);
    let name = B(node_name(n));
    let (eh, ph) = match lp::elf_headers(d) {
        Ok(x) => x,
        Err(ElfError::NotElf) => { bprintf(err, format_args!("{} is not an ELF program.", name)); return false; }
        Err(ElfError::NotX86_64) => { bprintf(err, format_args!("{} is not a 64-bit x86-64 Linux program.", name)); return false; }
        Err(ElfError::NotExecutable) => { bprintf(err, format_args!("{} is not an executable.", name)); return false; }
        Err(ElfError::BadHeaders) => { bprintf(err, format_args!("{}: bad program headers.", name)); return false; }
    };
    let (mut lo, mut hi) = (!0u64, 0u64);
    for p in &ph { if p.ty == lp::PT_LOAD { lo = lo.min(p.vaddr & !(PAGE - 1)); hi = hi.max(p.vaddr.wrapping_add(p.memsz)); } }
    if lo == !0 { bprintf(err, format_args!("{} has nothing to load.", name)); return false; }
    let base = if eh.ty == lp::ET_DYN { dyn_base.wrapping_sub(lo) } else { 0 };
    if eh.ty == lp::ET_EXEC && lo < USER_LO {
        bprintf(err, format_args!("{} is not position-independent (it was linked at 0x{:x}). Only PIE programs, the default on current Linux distributions, can run.", name, lo));
        return false;
    }
    *out = Loaded::default();
    for p in &ph {
        if p.ty == lp::PT_INTERP && p.filesz < 256 && p.offset.wrapping_add(p.filesz) <= d.len() as u64 {
            out.interp = cstr(&d[p.offset as usize..(p.offset + p.filesz) as usize]).to_vec();
        }
        if p.ty == lp::PT_PHDR { out.phdr = base.wrapping_add(p.vaddr); }
        if p.ty != lp::PT_LOAD || p.memsz == 0 { continue; }
        if p.offset.wrapping_add(p.filesz) > d.len() as u64 { bprintf(err, format_args!("{} is truncated.", name)); return false; }
        let va = base.wrapping_add(p.vaddr);
        let start = va & !(PAGE - 1);
        let end = palign(va.wrapping_add(p.memsz));
        let prot = (if p.flags & 4 != 0 { VM_READ } else { 0 }) | (if p.flags & 2 != 0 { VM_WRITE } else { 0 }) | (if p.flags & 1 != 0 { VM_EXEC } else { 0 });
        /* bytes past filesz come out as zeros (.bss), because the file data ends there */
        let r = uvm_map(vm, start, end.wrapping_sub(start), prot, VMF_PRIVATE, true, d.as_ptr(), p.offset + p.filesz, p.offset.wrapping_sub(va - start), n);
        if r < 0 { bprintf(err, format_args!("Could not map {}.", name)); return false; }
    }
    if out.phdr == 0 { out.phdr = base.wrapping_add(lo).wrapping_add(eh.phoff); }   /* the headers are inside the first segment */
    out.base = base; out.entry = base.wrapping_add(eh.entry); out.phnum = eh.phnum as u64; out.end = base.wrapping_add(hi);
    true
}

/// Write into a process that is not running yet, through the identity map.
unsafe fn poke(vm: *mut Uvm, mut va: u64, src: &[u8]) -> bool {
    let mut s = 0usize;
    let mut len = src.len() as u64;
    while len != 0 {
        if !uvm_fault(vm, va, true) { return false; }
        let pte = pte_lookup(vm, va);
        if pte.is_null() { return false; }
        let pg = (*pte & ADDR_MASK) as *mut u8;
        let o = va & (PAGE - 1);
        let k = len.min(PAGE - o);
        ptr::copy_nonoverlapping(src.as_ptr().add(s), pg.add(o as usize), k as usize);
        va += k; s += k as usize; len -= k;
    }
    true
}

unsafe fn proc_new() -> *mut LxProc {
    let p = znew::<LxProc>();
    if p.is_null() { return null_mut(); }
    (*p).vm = uvm_new();
    if (*p).vm.is_null() { zfree(p); return null_mut(); }
    setstr(&mut (*p).cwd, b"/");
    (*p).umask = 0o22;
    (*p).dumpable = 1;
    for i in 0..16 { (*p).rlim[i] = [!0, !0]; }
    (*p).rlim[3] = [STACK_SIZE, STACK_SIZE];
    (*p).rlim[7] = [LX_MAXFD as u64, LX_MAXFD as u64];
    p
}

unsafe extern "C" fn lx_thread_start(arg: *mut c_void) {
    let th = arg as *mut LxThread;
    (*th).slice_start = timer_ticks();
    arch_set_user_fs((*th).fsbase);
    enter_user(ptr::addr_of_mut!((*th).start_regs));
}
unsafe fn thread_new(p: *mut LxProc, name: &[u8], regs: &Regs, fsbase: u64) -> *mut Task {
    let th = znew::<LxThread>();
    if th.is_null() { return null_mut(); }
    (*th).proc_ = p;
    (*th).in_sys = -1;
    setstr(&mut (*th).comm, name);
    (*th).start_regs = *regs;
    (*th).fsbase = fsbase;
    let zn = zstr(name);
    /* Do not let a timer preempt between task_create (which publishes the task as READY)
     * and filling in its Linux thread, CR3 and console fields. */
    task_preempt_disable();
    let t = task_create(zn.as_ptr() as *const c_char, lx_thread_start, th as *mut c_void, 64 * 1024);
    if t.is_null() { task_preempt_enable(); zfree(th); return null_mut(); }
    (*t).lx = th as *mut c_void; (*t).kind = 4;
    (*t).cr3 = uvm_cr3((*p).vm);
    (*t).console = (*p).con as *mut c_void;
    (*th).tid = (*t).pid;
    (*p).threads += 1;
    task_preempt_enable();
    t
}

/* clone() flags */
const CLONE_VM: u64 = 0x100;
const CLONE_VFORK: u64 = 0x4000;
const CLONE_THREAD: u64 = 0x10000;
const CLONE_SETTLS: u64 = 0x80000;
const CLONE_PARENT_SETTID: u64 = 0x100000;
const CLONE_CHILD_CLEARTID: u64 = 0x200000;
const CLONE_CHILD_SETTID: u64 = 0x1000000;

/// clone() for threads: same address space, files and signal handlers.
pub unsafe fn lx_clone(r: *mut Regs, flags: u64, stack: u64, ptid: u64, ctid: u64, tls: u64) -> i64 {
    let self_ = task_current();
    let th = lx_of(self_);
    let p = (*th).proc_;
    if flags & CLONE_THREAD == 0 {
        /* A new process. fork() is clone(SIGCHLD) and gets a copy of the memory;
         * posix_spawn() and vfork() are clone(CLONE_VM | CLONE_VFORK), where the child runs
         * in its parent's memory (on a stack of its own) and only prepares and calls execve,
         * while the parent waits. Nothing is copied, which matters for a big program. */
        return lx_fork_ex(r, stack, flags & CLONE_SETTLS != 0, tls, flags, ptid, ctid);
    }
    if flags & CLONE_VM == 0 { return -EINVAL; }                /* a thread shares the memory */
    let mut nr = *r;
    nr.eax = 0;                                                 /* the child sees 0 */
    if stack != 0 { nr.esp = stack; }
    let sname = cstr(&(*self_).name);
    let mut name = [0u8; 48];
    bprintf(&mut name, format_args!("{}:thread", B(sname)));
    if sname.windows(7).any(|w| w == b":thread") { setstr(&mut name, sname); }
    let t = thread_new(p, &name, &nr, if flags & CLONE_SETTLS != 0 { tls } else { (*th).fsbase });
    if t.is_null() { return -ENOMEM; }
    let ct = lx_of(t);
    setstr(&mut (*ct).comm, cstr(&(*th).comm));
    (*ct).sigmask = (*th).sigmask;
    if flags & CLONE_CHILD_CLEARTID != 0 { (*ct).clear_child_tid = ctid; }
    if flags & CLONE_PARENT_SETTID != 0 && uvm_check((*p).vm, ptid, 4, true) { ptr::write_volatile(ptid as *mut i32, (*ct).tid); }
    if flags & CLONE_CHILD_SETTID != 0 && uvm_check((*p).vm, ctid, 4, true) { ptr::write_volatile(ctid as *mut i32, (*ct).tid); }
    (*ct).tid as i64
}

/// Load a program and its loader into `vm`, then build the Linux start-up stack. Used both
/// by the shell (a new process) and by execve (an old one).
unsafe fn build_image(p: *mut LxProc, n: *mut Vnode, vm: *mut Uvm, argv: &[Vec<u8>], envp: Option<&[Vec<u8>]>,
                      out: &mut Regs, err: &mut [u8]) -> bool {
    let mut exe = Loaded::default();
    if !load_elf(vm, n, EXE_BASE, &mut exe, err) { return false; }
    let mut entry = exe.entry;
    let mut interp_base = 0;
    if !exe.interp.is_empty() {
        let ip = lx_path(p, -100, &exe.interp);
        let in_n = resolve_w(&ip.1);
        if in_n.is_null() || (*in_n).is_dir() {
            bprintf(err, format_args!("{} needs {} (the Linux dynamic loader), which is not installed.", B(node_name(n)), B(&exe.interp)));
            return false;
        }
        let mut inl = Loaded::default();
        if !load_elf(vm, in_n, INTERP_BASE, &mut inl, err) { return false; }
        entry = inl.entry; interp_base = inl.base;
    }
    /* program break just past the executable */
    (*vm).brk_start = palign(exe.end).wrapping_add(16 * PAGE);
    (*vm).brk = (*vm).brk_start;
    /* Linux path of the program */
    {
        let wp = node_path(n);
        let lin = lp::wrld_to_linux(&wp, 256);
        setstr(&mut (*p).exe, &lin);
    }
    /* stack: start with a small window and grow down on demand to RLIMIT_STACK,
     * leaving an unmapped guard page at the low boundary. */
    let stack_max = (*p).rlim[3][0].min(STACK_LIMIT_MAX).max(2 * PAGE);
    let stack_guard = STACK_TOP - stack_max;
    let stack_init = STACK_INITIAL.min(stack_max - PAGE).max(PAGE);
    (*vm).stack_floor = stack_guard;
    if uvm_map(vm, STACK_TOP - stack_init, stack_init, VM_READ | VM_WRITE, VMF_STACK, true, ptr::null(), 0, 0, null_mut()) < 0 {
        bprintf(err, format_args!("Could not map the stack.")); return false;
    }
    const DEFENV: [&[u8]; 8] = [b"PATH=/usr/local/bin:/usr/bin:/bin", b"HOME=/home/user", b"USER=user", b"LOGNAME=user",
                                b"SHELL=/bin/sh", b"TERM=dumb", b"LANG=C.UTF-8", b"PWD=/"];
    let defenv: Vec<Vec<u8>>;
    let env: &[Vec<u8>] = match envp { Some(e) => e, None => { defenv = DEFENV.iter().map(|s| s.to_vec()).collect(); &defenv } };
    let (argc, envc) = (argv.len(), env.len());
    let mut sp = STACK_TOP;
    let mut argp: Vec<u64> = Vec::new();
    if argp.try_reserve_exact(argc + envc + 2).is_err() { bprintf(err, format_args!("Not enough memory for the program's arguments.")); return false; }
    argp.resize(argc + envc, 0);
    let push_str = |sp: &mut u64, s: &[u8]| -> u64 { let s = cstr(s); let l = s.len() as u64 + 1; *sp -= l; let mut v = s.to_vec(); v.push(0); poke(vm, *sp, &v); *sp };
    let exe_path = cstr(&(*p).exe).to_vec();
    let execfn = push_str(&mut sp, &exe_path);
    for i in 0..envc { argp[argc + i] = push_str(&mut sp, &env[i]); }
    for i in (0..argc).rev() { argp[i] = push_str(&mut sp, &argv[i]); }
    let platform = push_str(&mut sp, b"x86_64");
    let mut rnd = [0u8; 16];
    for (i, b) in rnd.iter_mut().enumerate() { *b = ((rdtsc() >> (i % 8 * 3)) as u8) ^ ((i * 73) as u8); }
    sp -= 16; poke(vm, sp, &rnd); let random = sp;
    sp &= !15;
    let (_, _, _, cd) = cpuid1();
    let aux: [u64; 38] = [3, exe.phdr, 4, lp::PHDR_SIZE, 5, exe.phnum, 6, PAGE, 7, interp_base, 8, 0, 9, exe.entry,
                          11, 1000, 12, 1000, 13, 1000, 14, 1000, 15, platform, 16, cd as u64, 17, 100, 23, 0, 25, random,
                          26, 0, 31, execfn, 51, 4096];
    let aux_full: Vec<u64> = aux.iter().copied().chain([0u64, 0u64]).collect();
    let words = 1 + argc + 1 + envc + 1 + aux_full.len();
    if words & 1 != 0 { sp -= 8; }                              /* rsp % 16 == 0 at argc */
    sp -= words as u64 * 8;
    let mut blk: Vec<u64> = Vec::new();
    if blk.try_reserve_exact(words).is_err() { bprintf(err, format_args!("Not enough memory for the program's stack.")); return false; }
    blk.push(argc as u64);
    blk.extend_from_slice(&argp[..argc]);
    blk.push(0);
    blk.extend_from_slice(&argp[argc..argc + envc]);
    blk.push(0);
    blk.extend_from_slice(&aux_full);
    let bytes = core::slice::from_raw_parts(blk.as_ptr() as *const u8, words * 8);
    if !poke(vm, sp, bytes) { bprintf(err, format_args!("Not enough memory for the program's stack.")); return false; }
    *out = Regs::default();
    out.eip = entry; out.esp = sp; out.cs = 0x2B; out.ss = 0x23; out.eflags = 0x202;
    true
}

const LX_MAXARG: usize = 256;

/// Start a Linux program from the shell or the desktop.
#[no_mangle]
pub unsafe extern "C" fn lx_spawn(wrld_path: *const c_char, argc: c_int, argv: *mut *mut c_char, envp: *mut *mut c_char,
                                  in_con: *mut Console, con: *mut Console, err: *mut c_char, ecap: c_int) -> c_int {
    let errb = core::slice::from_raw_parts_mut(err as *mut u8, ecap.max(0) as usize);
    let wpath = cbytes(wrld_path as *const u8).to_vec();
    let mut n = resolve_w(&wpath);
    if n.is_null() || (*n).is_dir() { bprintf(errb, format_args!("File not found: {}", B(&wpath))); return -1; }
    let mut args: Vec<Vec<u8>> = (0..argc.max(0) as usize).map(|i| cbytes(*argv.add(i) as *const u8).to_vec()).collect();
    let envs: Option<Vec<Vec<u8>>> = if envp.is_null() { None } else {
        let mut v = Vec::new(); let mut i = 0;
        while !(*envp.add(i)).is_null() { v.push(cbytes(*envp.add(i) as *const u8).to_vec()); i += 1; }
        Some(v)
    };
    /* a script: start its interpreter with the script's path (up to 4 levels, as Linux allows) */
    for _depth in 0..4 {
        let Some((interp, arg)) = lp::shebang(node_data(n)) else { break };
        if node_data(n).starts_with(b"\x7FELF") { break; }
        let script = lp::wrld_to_linux(&node_path(n), 512);
        let mut na: Vec<Vec<u8>> = Vec::new();
        na.push(interp.clone());
        if !arg.is_empty() { na.push(arg.clone()); }
        na.push(script);
        for a in args.iter().skip(1) { if na.len() >= LX_MAXARG + 6 { break; } na.push(a.clone()); }
        if interp.first() != Some(&b'/') {
            bprintf(errb, format_args!("{} names its interpreter without a full path ({}).", B(basename(&wpath)), B(&interp))); return -1;
        }
        let ip = lx_path(null_mut(), -100, &interp);
        let inn = resolve_w(&ip.1);
        if inn.is_null() || (*inn).is_dir() { bprintf(errb, format_args!("{} needs {}, which is not installed.", B(basename(&wpath)), B(&interp))); return -1; }
        n = inn; args = na;
    }
    let p = proc_new();
    if p.is_null() { bprintf(errb, format_args!("Not enough memory to start the program.")); return -1; }
    (*p).con = con;
    let mut r = Regs::default();
    let fail = |p: *mut LxProc| {
        for i in 0..LX_MAXFD { if !(*p).fds[i].is_null() { lx_file_put((*p).fds[i]); (*p).fds[i] = null_mut(); } }
        uvm_free((*p).vm); zfree(p);
        -1
    };
    if !build_image(p, n, (*p).vm, &args, envs.as_deref(), &mut r, errb) { return fail(p); }
    /* stdin/stdout/stderr: the console */
    let cf = znew::<LxFile>();
    if cf.is_null() { bprintf(errb, format_args!("Not enough memory to start the program.")); return fail(p); }
    (*cf).ty = FD_CONSOLE; (*cf).con = con; (*cf).oflags = 2; setstr(&mut (*cf).path, b"/dev/tty");
    for i in 1..3 { (*p).fds[i] = cf; (*cf).refs += 1; }
    let mut ci = cf;
    if !in_con.is_null() && in_con != con { ci = znew::<LxFile>(); (*ci).ty = FD_CONSOLE; (*ci).con = in_con; setstr(&mut (*ci).path, b"/dev/tty"); }
    (*p).fds[0] = ci; (*ci).refs += 1;
    let t = thread_new(p, basename(&wpath), &r, 0);
    if t.is_null() { bprintf(errb, format_args!("Not enough memory to start the program.")); return fail(p); }
    (*p).pid = (*t).pid;
    (*p).pgid = (*p).pid;
    (*p).sid = (*p).pid;
    lxlog!("linux: started {} as pid {} (entry {:x})", B(&(*p).exe), (*p).pid, r.eip);
    (*p).pid
}

/* a program started from the desktop has no console window: what it writes goes to the
 * boot log a line at a time, and it reads end-of-file */
static mut LOGCON_BUF: [u8; 256] = [0; 256];
static mut LOGCON_LEN: usize = 0;
unsafe extern "C" fn logcon_write(_c: *mut Console, s: *const c_char, n: c_int) {
    for i in 0..n.max(0) as usize {
        let ch = *s.add(i) as u8;
        if ch == b'\n' || LOGCON_LEN == LOGCON_BUF.len() - 1 {
            if LOGCON_LEN != 0 { let l = LOGCON_LEN; lxlog!("linux: {}", B(&LOGCON_BUF[..l])); }
            LOGCON_LEN = 0;
            if ch == b'\n' { continue; }
        }
        if ch != b'\r' { LOGCON_BUF[LOGCON_LEN] = ch; LOGCON_LEN += 1; }
    }
}
unsafe extern "C" fn logcon_readline(_c: *mut Console, buf: *mut c_char, cap: c_int) -> c_int { if cap != 0 { *buf = 0; } 0 }
unsafe extern "C" fn logcon_getkey(_c: *mut Console) -> c_int { -1 }
unsafe extern "C" fn logcon_none(_c: *mut Console) {}
unsafe extern "C" fn logcon_title(_c: *mut Console, _t: *const c_char) {}
unsafe extern "C" fn logcon_color(_c: *mut Console, _f: c_int, _b: c_int) {}
unsafe extern "C" fn logcon_alive(_c: *mut Console) -> CBool { 1 }
static mut LOG_CONSOLE: Console = Console {
    write: Some(logcon_write), readline: Some(logcon_readline), getkey: Some(logcon_getkey), clear: Some(logcon_none),
    set_title: Some(logcon_title), set_color: Some(logcon_color), alive: Some(logcon_alive), imp: null_mut(),
};
/// Start a Linux program in the background (for the desktop: no console).
#[no_mangle]
pub unsafe extern "C" fn lx_launch(wrld_path: *const c_char, argc: c_int, argv: *mut *mut c_char, envp: *mut *mut c_char, err: *mut c_char, ecap: c_int) -> c_int {
    let c = ptr::addr_of_mut!(LOG_CONSOLE);
    lx_spawn(wrld_path, argc, argv, envp, c, c, err, ecap)
}

/* fork(): a second process with a copy of this address space, the same open files and the
 * same thread state. The child returns 0 from the same call. */
pub unsafe fn lx_fork(r: *mut Regs) -> i64 { lx_fork_ex(r, 0, false, 0, 0, 0, 0) }
unsafe fn vfork_child_running(cpid: c_int) -> bool {
    let mut o = task_list();
    while !o.is_null() {
        let l = lx_of(o);
        if !l.is_null() && (*(*l).proc_).pid == cpid { return (*(*l).proc_).vm_borrowed; }
        o = (*o).next;
    }
    false
}
pub unsafe fn lx_fork_ex(r: *mut Regs, stack: u64, set_tls: bool, tls: u64, flags: u64, ptid: u64, ctid: u64) -> i64 {
    let self_ = task_current();
    let th = lx_of(self_);
    let p = (*th).proc_;
    let c = znew::<LxProc>();
    if c.is_null() { return -ENOMEM; }
    let vfork = flags & (CLONE_VM | CLONE_VFORK) == (CLONE_VM | CLONE_VFORK);
    if vfork { (*c).vm = (*p).vm; (*c).vm_borrowed = true; } else { (*c).vm = uvm_clone((*p).vm); }
    if (*c).vm.is_null() { zfree(c); return -ENOMEM; }
    (*c).con = (*p).con; (*c).umask = (*p).umask; (*c).ppid = (*p).pid;
    (*c).pgid = (*p).pgid; (*c).sid = (*p).sid;                  /* child inherits group and session */
    (*c).acts = (*p).acts;                                       /* fork inherits the dispositions */
    (*c).rlim = (*p).rlim;
    (*c).no_new_privs = (*p).no_new_privs; (*c).dumpable = (*p).dumpable; (*c).pdeathsig = (*p).pdeathsig;
    (*c).cwd = (*p).cwd;
    (*c).exe = (*p).exe;
    for i in 0..LX_MAXFD {
        (*c).fds[i] = (*p).fds[i];
        (*c).fdflags[i] = (*p).fdflags[i];
        if !(*c).fds[i].is_null() { (*(*c).fds[i]).refs += 1; }
    }
    let mut nr = *r;
    nr.eax = 0;                                                 /* the child sees 0 */
    if stack != 0 { nr.esp = stack; }
    let mut name = [0u8; 48];
    bprintf(&mut name, format_args!("{}:fork", B(&(*self_).name)));
    let t = thread_new(c, &name, &nr, if set_tls { tls } else { (*th).fsbase });
    if t.is_null() {
        for i in 0..LX_MAXFD { if !(*c).fds[i].is_null() { lx_file_put((*c).fds[i]); } }
        if !(*c).vm_borrowed { uvm_free((*c).vm); }
        zfree(c);
        return -ENOMEM;
    }
    let ct = lx_of(t);
    setstr(&mut (*ct).comm, cstr(&(*th).comm));
    (*ct).sigmask = (*th).sigmask;
    (*c).pid = (*t).pid;
    /* the child's tid in the parent's memory (CLONE_PARENT_SETTID) and in the child's copy */
    if flags & CLONE_PARENT_SETTID != 0 && uvm_check((*p).vm, ptid, 4, true) { ptr::write_volatile(ptid as *mut i32, (*ct).tid); }
    if flags & CLONE_CHILD_CLEARTID != 0 { (*ct).clear_child_tid = ctid; }
    if flags & CLONE_CHILD_SETTID != 0 && ctid != 0 { uvm_poke32((*c).vm, ctid, (*ct).tid as u32); }
    let cpid = (*c).pid;
    lxlog!("linux: pid {} {} pid {}", (*p).pid, if vfork { "vforked" } else { "forked" }, cpid);
    /* vfork: the parent goes on once the child has its own memory (execve) or has ended */
    while vfork && vfork_child_running(cpid) { super::wait_event(0); }
    cpid as i64
}

/// A string from user memory: Ok(bytes) or Err(-EFAULT / -ENAMETOOLONG).
pub unsafe fn user_str(vm: *mut Uvm, src: u64, cap: usize) -> Result<Vec<u8>, i64> {
    let mut v = Vec::new();
    for i in 0..cap as u64 {
        if !uvm_check(vm, src.wrapping_add(i), 1, false) { return Err(-EFAULT); }
        let c = ptr::read_volatile((src + i) as *const u8);
        if c == 0 { return Ok(v); }
        v.push(c);
    }
    Err(-ENAMETOOLONG)
}
unsafe fn copy_vec(vm: *mut Uvm, uvec: u64) -> Result<Vec<Vec<u8>>, i64> {
    let mut out = Vec::new();
    if uvec == 0 { return Ok(out); }
    for i in 0..LX_MAXARG as u64 {
        if !uvm_check(vm, uvec + i * 8, 8, false) { return Err(-EFAULT); }
        let sp = ptr::read_unaligned((uvec + i * 8) as *const u64);
        if sp == 0 { return Ok(out); }
        out.push(user_str(vm, sp, 512)?);
    }
    Err(-E2BIG)
}

/// execve(): replace this process's image. Everything that belongs to the old program is
/// dropped, and the call returns into the new entry point.
pub unsafe fn lx_execve(r: *mut Regs, upath: u64, uargv: u64, uenvp: u64) -> i64 {
    let self_ = task_current();
    let th = lx_of(self_);
    let p = (*th).proc_;
    let mut path = match user_str((*p).vm, upath, 512) { Ok(v) => v, Err(e) => return e };
    if path.is_empty() { return -ENOENT; }
    let mut argv = match copy_vec((*p).vm, uargv) { Ok(v) => v, Err(e) => return e };
    let envp = match copy_vec((*p).vm, uenvp) { Ok(v) => v, Err(e) => return e };
    if argv.is_empty() { argv.push(path.clone()); }
    /* the Linux path of the program; /proc/self/exe is the program this process runs */
    let (mut kind, mut wrld) = lx_path(p, -100, &path);
    if kind == lp::kind::PROC_SELF_EXE {
        path = cstr(&(*p).exe).to_vec();
        (kind, wrld) = lx_path(p, -100, &path);
    }
    let mut n = if kind == lp::kind::FILE { resolve_w(&wrld) } else { null_mut() };
    if n.is_null() || (*n).is_dir() { return -ENOENT; }
    /* "#!interpreter [arg]": run the interpreter with the script's path in front of the arguments */
    for _depth in 0..4 {
        let Some((interp, arg)) = lp::shebang(node_data(n)) else { break };
        let extra = if arg.is_empty() { 1 } else { 2 };
        if argv.len() + extra > LX_MAXARG { return -E2BIG; }
        let mut na = Vec::new();
        na.push(interp.clone());
        if !arg.is_empty() { na.push(arg); }
        na.push(path.clone());                                  /* the script, as the caller named it */
        na.extend(argv.drain(1..));
        argv = na;
        let (k2, w2) = lx_path(p, -100, &interp);
        n = if k2 == lp::kind::FILE { resolve_w(&w2) } else { null_mut() };
        if n.is_null() || (*n).is_dir() { return -ENOENT; }
        path = lp::cut(interp, 512);
    }
    let nv = uvm_new();
    if nv.is_null() { return -ENOMEM; }
    let mut nr = Regs::default();
    let mut err = [0u8; 128];
    if !build_image(p, n, nv, &argv, if envp.is_empty() { None } else { Some(&envp) }, &mut nr, &mut err) {
        lxlog!("linux: execve {}: {}", B(&path), B(&err));
        uvm_free(nv);
        return -ENOEXEC;
    }
    /* every other thread of this process ends here. Mark them as having left through
     * exit_group, so reaping one does not take the process down. */
    let mut o = task_list();
    while !o.is_null() {
        let nx = (*o).next;
        let l = lx_of(o);
        if o != self_ && !l.is_null() && (*l).proc_ == p { (*l).exited = true; task_kill((*o).pid); }
        o = nx;
    }
    /* close-on-exec descriptors */
    for i in 0..LX_MAXFD {
        if !(*p).fds[i].is_null() && (*p).fdflags[i] != 0 { super::locks::on_close(p, (*p).fds[i]); lx_file_put((*p).fds[i]); (*p).fds[i] = null_mut(); (*p).fdflags[i] = 0; }
    }
    /* switch address spaces before releasing the old one */
    let old = (*p).vm;
    (*p).vm = nv;
    (*self_).cr3 = uvm_cr3(nv);
    set_cr3((*nv).pml4 as usize);
    if (*p).vm_borrowed { (*p).vm_borrowed = false; }          /* a vfork child gives its parent's memory back */
    else { uvm_free(old); }
    /* thread state that belonged to the old image */
    (*th).clear_child_tid = 0; (*th).robust_list = 0; (*th).sigmask = 0; (*th).fsbase = 0;
    arch_set_user_fs(0);
    lx_sig_reset(p);
    (*p).exiting = false; (*p).exit_code = 0; (*p).term_sig = 0;
    (*p).execed = true;
    let exe = (*p).exe;
    setstr(&mut (*self_).name, basename(&exe));
    setstr(&mut (*th).comm, basename(&exe));
    *r = nr;
    super::wake_events();
    0
}

/* ---------------- process groups and sessions ---------------- */
/// getpgid(): the process group of pid (0: the caller).
pub unsafe fn lx_getpgid(p: *mut LxProc, pid: c_int) -> i64 {
    if pid < 0 { return -EINVAL; }
    let q = if pid == 0 || pid == (*p).pid { p } else {
        let q = lx_proc_by_pid(pid);
        if q.is_null() { return -ESRCH; }
        q
    };
    (*q).pgid as i64
}
/// getsid(): the session of pid (0: the caller).
pub unsafe fn lx_getsid(p: *mut LxProc, pid: c_int) -> i64 {
    if pid < 0 { return -EINVAL; }
    let q = if pid == 0 || pid == (*p).pid { p } else {
        let q = lx_proc_by_pid(pid);
        if q.is_null() { return -ESRCH; }
        q
    };
    if (*q).sid != (*p).sid { return -EPERM; }
    (*q).sid as i64
}
/// setpgid(): move a process (the caller or one of its children before execve) into a
/// process group of the same session.
pub unsafe fn lx_setpgid(p: *mut LxProc, pid: c_int, pgid: c_int) -> i64 {
    if pid < 0 || pgid < 0 { return -EINVAL; }
    let target = if pid == 0 || pid == (*p).pid { p } else {
        let q = lx_proc_by_pid(pid);
        if q.is_null() { return -ESRCH; }
        if (*q).ppid != (*p).pid { return -EPERM; }
        if (*q).execed { return -EACCES; }
        q
    };
    let pgid = if pgid == 0 { (*target).pid } else { pgid };
    if (*target).sid != (*p).sid { return -EPERM; }
    if (*target).pid == (*target).sid { return -EPERM; }          /* a session leader cannot change group */
    if pgid != (*target).pid {
        let mut found = false;
        let mut t = task_list();
        while !t.is_null() {
            let l = lx_of(t);
            if !l.is_null() && !(*l).proc_.is_null() {
                let q = (*l).proc_;
                if (*q).pgid == pgid && (*q).sid == (*p).sid { found = true; break; }
            }
            t = (*t).next;
        }
        if !found { return -EPERM; }                             /* no such group in this session */
    }
    (*target).pgid = pgid;
    0
}
/// setsid(): new session and process group, led by the caller.
pub unsafe fn lx_setsid(p: *mut LxProc) -> i64 {
    if (*p).pid == (*p).pgid { return -EPERM; }                   /* already a group leader */
    (*p).sid = (*p).pid;
    (*p).pgid = (*p).pid;
    (*p).sid as i64
}

/* ---------------- wait4(), waitid() ---------------- */
struct Zombie { pid: c_int, ppid: c_int, pgid: c_int, status: c_int, next: *mut Zombie }
static mut ZOMBIES: *mut Zombie = null_mut();
pub const JOB_STOP: c_int = 1;
pub const JOB_CONT: c_int = 2;
struct JobEvent { pid: c_int, ppid: c_int, pgid: c_int, kind: c_int, status: c_int, next: *mut JobEvent }
static mut JOB_EVENTS: *mut JobEvent = null_mut();

/// Remember a stop or continue for the parent's wait4()/waitid().
pub unsafe fn lx_job_event(p: *mut LxProc, kind: c_int, status: c_int) {
    if p.is_null() || (*p).ppid <= 0 { return; }
    let e = kmalloc(core::mem::size_of::<JobEvent>()) as *mut JobEvent;
    if e.is_null() { return; }
    (*e).pid = (*p).pid; (*e).ppid = (*p).ppid; (*e).pgid = (*p).pgid;
    (*e).kind = kind; (*e).status = status;
    (*e).next = JOB_EVENTS; JOB_EVENTS = e;
}
unsafe fn drop_job_events(pid: c_int) {
    let mut jp: *mut *mut JobEvent = ptr::addr_of_mut!(JOB_EVENTS);
    while !(*jp).is_null() {
        let e = *jp;
        if (*e).pid == pid {
            *jp = (*e).next;
            kfree(e as *mut c_void);
        } else {
            jp = ptr::addr_of_mut!((*e).next);
        }
    }
}
unsafe fn record_zombie(p: *mut LxProc) {
    drop_job_events((*p).pid);
    if (*p).ppid <= 0 { return; }
    let z = kmalloc(core::mem::size_of::<Zombie>()) as *mut Zombie;
    if z.is_null() { return; }
    (*z).pid = (*p).pid; (*z).ppid = (*p).ppid; (*z).pgid = (*p).pgid;
    (*z).status = if (*p).term_sig != 0 { (*p).term_sig & 0x7F } else { ((*p).exit_code & 0xFF) << 8 };
    (*z).next = ZOMBIES; ZOMBIES = z;
}
unsafe fn child_exists(p: *mut LxProc, pid: c_int) -> bool {
    let mut t = task_list();
    while !t.is_null() {
        let l = lx_of(t);
        if !l.is_null() && (*l).proc_ != p && (*(*l).proc_).ppid == (*p).pid && (pid <= 0 || (*(*l).proc_).pid == pid) { return true; }
        t = (*t).next;
    }
    false
}
fn wait_id_matches(idtype: c_int, id: c_int, pid: c_int, pgid: c_int) -> bool {
    match idtype { 0 => true, 1 => pid == id, 2 => pgid == id, _ => false }
}
unsafe fn wait_child_id_exists(p: *mut LxProc, idtype: c_int, id: c_int) -> bool {
    let mut t = task_list();
    while !t.is_null() {
        let l = lx_of(t);
        if !l.is_null() && !(*l).proc_.is_null() {
            let q = (*l).proc_;
            if q != p && (*q).ppid == (*p).pid && wait_id_matches(idtype, id, (*q).pid, (*q).pgid) { return true; }
        }
        t = (*t).next;
    }
    let mut z = ptr::read_volatile(ptr::addr_of!(ZOMBIES));
    while !z.is_null() {
        if (*z).ppid == (*p).pid && wait_id_matches(idtype, id, (*z).pid, (*z).pgid) { return true; }
        z = (*z).next;
    }
    false
}
unsafe fn wait_siginfo(p: *mut LxProc, uinfo: u64, pid: c_int, code: c_int, status: c_int) -> bool {
    if uinfo == 0 { return true; }
    let mut si = [0u8; 128];
    si[0..4].copy_from_slice(&SIGCHLD.to_le_bytes());
    si[8..12].copy_from_slice(&code.to_le_bytes());
    si[16..20].copy_from_slice(&pid.to_le_bytes());
    si[20..24].copy_from_slice(&1000u32.to_le_bytes());
    si[24..28].copy_from_slice(&status.to_le_bytes());
    super::sig::uwrite((*p).vm, uinfo, si.as_ptr(), 128)
}
pub unsafe fn lx_wait4(p: *mut LxProc, pid: c_int, ustatus: u64, options: c_int, urusage: u64) -> i64 {
    const WNOHANG: c_int = 1;
    const WUNTRACED: c_int = 2;
    const WCONTINUED: c_int = 8;
    let nohang = options & WNOHANG != 0;
    loop {
        let mut pp: *mut *mut Zombie = ptr::addr_of_mut!(ZOMBIES);
        let mut z: *mut Zombie = null_mut();
        while !(*pp).is_null() {
            if (**pp).ppid == (*p).pid && (pid <= 0 || (**pp).pid == pid) { z = *pp; break; }
            pp = ptr::addr_of_mut!((**pp).next);
        }
        if !z.is_null() {
            *pp = (*z).next;
            let (status, reaped) = ((*z).status, (*z).pid);
            kfree(z as *mut c_void);
            if ustatus != 0 && !uput((*p).vm, ustatus, &status) { return -EFAULT; }
            if urusage != 0 { let ru = [0u8; 144]; if !uout((*p).vm, urusage, ru.as_ptr(), 144) { return -EFAULT; } }
            return reaped as i64;
        }
        if options & (WUNTRACED | WCONTINUED) != 0 {
            let mut jp: *mut *mut JobEvent = ptr::addr_of_mut!(JOB_EVENTS);
            while !(*jp).is_null() {
                let e = *jp;
                let want = ((*e).kind == JOB_STOP && options & WUNTRACED != 0) ||
                           ((*e).kind == JOB_CONT && options & WCONTINUED != 0);
                if want && (*e).ppid == (*p).pid && (pid <= 0 || (*e).pid == pid) {
                    *jp = (*e).next;
                    let (status, reaped) = ((*e).status, (*e).pid);
                    kfree(e as *mut c_void);
                    if ustatus != 0 && !uput((*p).vm, ustatus, &status) { return -EFAULT; }
                    if urusage != 0 { let ru = [0u8; 144]; if !uout((*p).vm, urusage, ru.as_ptr(), 144) { return -EFAULT; } }
                    return reaped as i64;
                }
                jp = ptr::addr_of_mut!((*e).next);
            }
        }
        if !child_exists(p, pid) { return -ECHILD; }
        if nohang { return 0; }
        if interrupted() { return -EINTR; }
        super::wait_event(0);
    }
}
/// waitid(): wait for a child to exit, stop or continue, leaving a siginfo_t.
pub unsafe fn lx_waitid(p: *mut LxProc, idtype: c_int, mut id: c_int, uinfo: u64, options: c_int) -> i64 {
    const P_ALL: c_int = 0;
    const P_PGID: c_int = 2;
    const WNOHANG: c_int = 1;
    const WSTOPPED: c_int = 2;
    const WEXITED: c_int = 4;
    const WCONTINUED: c_int = 8;
    const WNOWAIT: c_int = 0x0100_0000;
    const CLD_EXITED: c_int = 1;
    const CLD_KILLED: c_int = 2;
    const CLD_STOPPED: c_int = 5;
    const CLD_CONTINUED: c_int = 6;
    if options & !(WNOHANG | WSTOPPED | WEXITED | WCONTINUED | WNOWAIT) != 0 { return -EINVAL; }
    if options & (WEXITED | WSTOPPED | WCONTINUED) == 0 { return -EINVAL; }
    if !(P_ALL..=P_PGID).contains(&idtype) { return -EINVAL; }
    if idtype == P_PGID && id == 0 { id = (*p).pgid; }
    if idtype != P_ALL && id < 0 { return -EINVAL; }
    let nohang = options & WNOHANG != 0;
    let nowait = options & WNOWAIT != 0;
    loop {
        if options & WEXITED != 0 {
            let mut zp: *mut *mut Zombie = ptr::addr_of_mut!(ZOMBIES);
            while !(*zp).is_null() {
                let z = *zp;
                if (*z).ppid == (*p).pid && wait_id_matches(idtype, id, (*z).pid, (*z).pgid) {
                    let st = (*z).status;
                    let (code, si_status) = if st & 0x7F == 0 { (CLD_EXITED, (st >> 8) & 0xFF) } else { (CLD_KILLED, st & 0x7F) };
                    if !wait_siginfo(p, uinfo, (*z).pid, code, si_status) { return -EFAULT; }
                    if !nowait { *zp = (*z).next; kfree(z as *mut c_void); }
                    return 0;
                }
                zp = ptr::addr_of_mut!((*z).next);
            }
        }
        if options & (WSTOPPED | WCONTINUED) != 0 {
            let mut jp: *mut *mut JobEvent = ptr::addr_of_mut!(JOB_EVENTS);
            while !(*jp).is_null() {
                let e = *jp;
                let want = ((*e).kind == JOB_STOP && options & WSTOPPED != 0) ||
                           ((*e).kind == JOB_CONT && options & WCONTINUED != 0);
                if want && (*e).ppid == (*p).pid && wait_id_matches(idtype, id, (*e).pid, (*e).pgid) {
                    let (code, si_status) = if (*e).kind == JOB_STOP { (CLD_STOPPED, ((*e).status >> 8) & 0xFF) } else { (CLD_CONTINUED, SIGCONT) };
                    if !wait_siginfo(p, uinfo, (*e).pid, code, si_status) { return -EFAULT; }
                    if !nowait { *jp = (*e).next; kfree(e as *mut c_void); }
                    return 0;
                }
                jp = ptr::addr_of_mut!((*e).next);
            }
        }
        if !wait_child_id_exists(p, idtype, id) { return -ECHILD; }
        if nohang { return 0; }
        if interrupted() { return -EINTR; }
        super::wait_event(0);
    }
}

unsafe fn proc_free(p: *mut LxProc) {
    let status = if (*p).term_sig != 0 { (*p).term_sig & 0x7F } else { ((*p).exit_code & 0xFF) << 8 };
    /* children that asked for a signal when their parent dies (PR_SET_PDEATHSIG) */
    let mut o = task_list();
    while !o.is_null() {
        let nx = (*o).next;
        let l = lx_of(o);
        if !l.is_null() && (*l).proc_ != p && (*(*l).proc_).ppid == (*p).pid {
            let c = (*l).proc_;
            (*c).ppid = 1;
            if (*c).pdeathsig != 0 { let sig = (*c).pdeathsig as c_int; (*c).pdeathsig = 0; lx_signal_kill(c, (*c).pid, sig); }
            if (*c).vm_borrowed && (*c).vm == (*p).vm { (*l).exited = true; task_kill((*o).pid); }   /* a vfork child cannot outlive its memory */
        }
        o = nx;
    }
    for i in 0..LX_MAXFD { if !(*p).fds[i].is_null() { lx_file_put((*p).fds[i]); (*p).fds[i] = null_mut(); } }
    super::locks::on_exit((*p).pid);
    record_zombie(p);
    lx_signal_child_exit(p, (*p).pid, status);
    if !(*p).vm_borrowed { uvm_free((*p).vm); }
    (*p).vm_borrowed = false;
    lxlog!("linux: pid {} ended ({})", (*p).pid, (*p).exit_code);
    zfree(p);
    /* Return the page pool to the kernel heap when this was the last Linux process. */
    super::mem::pmm_trim();
}

/// A process dying by a signal whose default action is to stop, with nothing written to standard
/// error (abort(), a panic, an assertion in a library): say where it was and what its stack points
/// back to. The frames are return addresses into the libraries, which is enough to name the one
/// that decided to die.
pub unsafe fn lx_abort_where(p: *mut LxProc, r: *mut Regs, sig: c_int) {
    let rip = (*r).eip;
    lxlog!("linux: pid {}: signal {} at {:x}, rsp {:x}", (*p).pid, sig, rip, (*r).esp);
    let v = uvm_find((*p).vm, rip);
    if !v.is_null() && !(*v).fnode.is_null() {
        lxlog!("linux: pid {}:   in {} + {:x}", (*p).pid, B(node_name((*v).fnode)),
              rip.wrapping_sub((*v).start).wrapping_add((*v).foff));
    }
    let sp = (*r).esp;
    if !uvm_check((*p).vm, sp, 96, false) { return; }
    let mut words = [0u64; 12];
    for i in 0..12 { words[i] = *(sp as *const u64).add(i); }
    lxlog!("linux: pid {}:   stack {:x} {:x} {:x} {:x} {:x} {:x} {:x} {:x}", (*p).pid,
           words[0], words[1], words[2], words[3], words[4], words[5], words[6], words[7]);
    for i in 0..12 {
        let a = words[i];
        let v = uvm_find((*p).vm, a);
        if v.is_null() || (*v).fnode.is_null() || (*v).prot & 4 == 0 { continue; }   /* executable code only */
        lxlog!("linux: pid {}:   frame {} in {} + {:x}", (*p).pid, i, B(node_name((*v).fnode)),
              a.wrapping_sub((*v).start).wrapping_add((*v).foff));
    }
}

/* ---------------- scheduler hooks (task.c) ---------------- */
#[no_mangle]
pub unsafe extern "C" fn lx_task_switched(t: *mut Task) { arch_set_user_fs((*lx_of(t)).fsbase); }
#[no_mangle]
pub unsafe extern "C" fn lx_task_reaped(t: *mut Task) {
    let th = lx_of(t);
    let p = (*th).proc_;
    let killed = !(*th).exited;
    (*t).lx = null_mut();
    zfree(th);
    if killed && !(*p).exiting {                         /* killed from outside (Ctrl+C): the whole process goes */
        (*p).exiting = true; (*p).exit_code = 130;
        let mut o = task_list();
        while !o.is_null() { let nx = (*o).next; let l = lx_of(o); if !l.is_null() && (*l).proc_ == p { task_kill((*o).pid); } o = nx; }
    }
    (*p).threads -= 1;
    if (*p).threads == 0 { proc_free(p); }
}

pub unsafe fn lx_thread_exit(code: c_int) -> ! {
    let t = task_current();
    let th = lx_of(t);
    let ctid = (*th).clear_child_tid;
    if ctid != 0 && uvm_check((*(*th).proc_).vm, ctid, 4, true) {
        ptr::write_volatile(ctid as *mut u32, 0);
        super::sys::lx_futex_wake((*th).proc_, ctid, 1);
    }
    (*th).exited = true;
    /* run on the kernel's own address space from here: the process may be freed */
    set_cr3(paging_kernel_root());
    (*t).cr3 = paging_kernel_root();
    super::wake_events();
    task_exit(code)
}
pub unsafe fn lx_exit_group(p: *mut LxProc, code: c_int) {
    (*p).exiting = true; (*p).exit_code = code;
    let self_ = task_current();
    let mut t = task_list();
    while !t.is_null() {
        let nx = (*t).next;
        let l = lx_of(t);
        if t != self_ && !l.is_null() && (*l).proc_ == p { task_kill((*t).pid); }
        t = nx;
    }
    let sl = lx_of(self_);
    if !sl.is_null() && (*sl).proc_ == p { lx_thread_exit(code); }
    super::wake_events();
}

/// Before every return to ring 3.
#[no_mangle]
pub unsafe extern "C" fn lx_return_check(r: *mut Regs) {
    let t = task_current();
    let th = lx_of(t);
    if th.is_null() { return; }
    let p = (*th).proc_;
    /* a stopped process blocks here before it can enter ring 3 again; SIGCONT or SIGKILL
     * gets it out of the loop */
    loop {
        if (*p).exiting { lx_thread_exit((*p).exit_code); }
        if (*p).stopped {
            let all = (*p).sig_pending | (*th).sig_pending;
            if all & sig_bit(SIGKILL) == 0 {
                if all & sig_bit(SIGCONT) != 0 {
                    lx_process_continue(p);
                } else {
                    wait_event(0);
                    continue;
                }
            }
        }
        if (*th).sig_frame { (*th).sig_frame = false; }  /* a fault already built the frame */
        else { lx_signal_deliver(r); }
        if (*p).exiting { lx_thread_exit((*p).exit_code); }
        if !(*p).stopped { break; }
        let all = (*p).sig_pending | (*th).sig_pending;
        if all & (sig_bit(SIGKILL) | sig_bit(SIGCONT)) != 0 { continue; }
        wait_event(0);
    }
    (*th).sys_eintr = false;                             /* one restart opportunity per call */
    (*r).eflags = ((*r).eflags & 0x0CD5) | 0x202;        /* user flags only, interrupts on */
    (*r).cs = 0x2B; (*r).ss = 0x23;
    let now = timer_ticks();
    if now.wrapping_sub((*th).slice_start) >= 10 { task_yield(); (*th).slice_start = timer_ticks(); }
}

/// For the watchdog: the Linux system call a task is stuck in, if any.
#[no_mangle]
pub unsafe extern "C" fn lx_task_syscall(t: *mut Task, out: *mut c_char, cap: c_int) -> CBool {
    let th = lx_of(t);
    if th.is_null() || (*th).in_sys < 0 { return 0; }
    let o = core::slice::from_raw_parts_mut(out as *mut u8, cap.max(0) as usize);
    bprintf(o, format_args!("Linux system call {}({:x}, {:x}, {:x})", (*th).in_sys, (*th).in_args[0], (*th).in_args[1], (*th).in_args[2]));
    1
}
/// What a poll waits on, in a few words ("fd 5 eventfd, fd 9 socket"), kept for lxthreads.
unsafe fn poll_note(th: *mut LxThread, fds: u64, n: u64) {
    let p = (*th).proc_;
    let o = &mut (*th).in_note;
    let mut at = 0usize;
    for i in 0..n.min(3) {
        let Some(pf) = uget::<[i32; 2]>((*p).vm, fds.wrapping_add(i * 8)) else { break };
        let f = if pf[0] < 0 { core::ptr::null_mut() } else { super::fs::lx_fd_get(p, pf[0] as i64) };
        let kind = if f.is_null() { "?" } else { match (*f).ty { FD_PIPE => "pipe", FD_SOCKET => "sock", FD_EVENTFD => "evfd", FD_TIMERFD => "tmfd", FD_WINDOW => "win", FD_EPOLL => "epoll", FD_DSP => "dsp", _ => "file" } };
        let mut tmp = [0u8; 16];
        bprintf(&mut tmp, format_args!("{}{}:{}", if i > 0 { " " } else { "" }, pf[0], kind));
        let s = &tmp[..tmp.iter().position(|&c| c == 0).unwrap_or(tmp.len())];
        if at + s.len() + 1 >= o.len() { break; }
        o[at..at + s.len()].copy_from_slice(s);
        at += s.len();
    }
    o[at] = 0;
}
/// For "lxthreads": a Linux thread's name, process and what it is doing (the system call it
/// waits in, with its arguments and for how long, or running its own code).
#[no_mangle]
pub unsafe extern "C" fn lx_task_info(t: *mut Task, out: *mut c_char, cap: c_int) -> CBool {
    let th = lx_of(t);
    if th.is_null() || cap <= 0 { return 0; }
    let o = core::slice::from_raw_parts_mut(out as *mut u8, cap as usize);
    let comm = &(*th).comm;
    let n = comm.iter().position(|&c| c == 0).unwrap_or(16);
    let name = core::str::from_utf8(&comm[..n]).unwrap_or("?");
    let pid = if (*th).proc_.is_null() { 0 } else { (*(*th).proc_).pid };
    if (*th).in_sys < 0 { bprintf(o, format_args!("{:<15} proc {:<4} running its own code", name, pid)); return 1; }
    let nr = (*th).in_sys;
    let sname = match nr {
        0 => "read", 1 => "write", 7 => "poll", 9 => "mmap", 16 => "ioctl", 23 => "select", 24 => "sched_yield",
        35 => "nanosleep", 43 => "accept", 44 => "sendto", 45 => "recvfrom", 46 => "sendmsg", 47 => "recvmsg",
        61 => "wait4", 202 => "futex", 230 => "clock_nanosleep", 232 => "epoll_wait", 270 => "pselect6",
        271 => "ppoll", 281 => "epoll_pwait", 288 => "accept4", 299 => "recvmmsg", 307 => "sendmmsg", 441 => "epoll_pwait2",
        _ => "",
    };
    let [a, b, c] = (*th).in_args;
    let ms = timer_ticks().wrapping_sub((*th).sys_since);
    if nr == 202 {
        let op = match b & 0x7f { 0 => "WAIT", 1 => "WAKE", 9 => "WAIT_BITSET", 10 => "WAKE_BITSET", 6 => "LOCK_PI", _ => "op" };
        bprintf(o, format_args!("{:<15} proc {:<4} futex {} {:x} val {} for {} ms", name, pid, op, a, c as i64, ms));
    } else if sname.is_empty() {
        bprintf(o, format_args!("{:<15} proc {:<4} syscall {}({:x}, {:x}, {:x}) for {} ms", name, pid, nr, a, b, c, ms));
    } else if (*th).in_note[0] != 0 {
        let note = &(*th).in_note;
        let ln = note.iter().position(|&c| c == 0).unwrap_or(note.len());
        bprintf(o, format_args!("{:<15} proc {:<4} {}([{}], {}, {}) for {} ms", name, pid, sname, core::str::from_utf8(&note[..ln]).unwrap_or("?"), b, c as i32, ms));
    } else {
        bprintf(o, format_args!("{:<15} proc {:<4} {}({:x}, {:x}, {:x}) for {} ms", name, pid, sname, a, b, c, ms));
    }
    1
}
/// "lxtrace on" in the Command Prompt: every system call to the log.
#[no_mangle]
pub static mut lx_strace: CBool = 0;

#[no_mangle]
pub unsafe extern "C" fn lx_syscall_c(r: *mut Regs) {
    let th = lx_current();
    let nr = (*r).eax;
    let (a0, a1, a2) = ((*r).edi, (*r).esi, (*r).edx);
    if !th.is_null() {
        (*th).in_sys = nr as i64; (*th).in_args = [a0, a1, a2]; (*th).sys_since = timer_ticks();
        (*th).in_note[0] = 0;
        if (nr == 7 || nr == 271) && !(*th).proc_.is_null() { poll_note(th, a0, a1); }
    }
    let v = super::sys::lx_syscall(r);
    if !th.is_null() { (*th).in_sys = -1; }
    if lx_strace != 0 && !th.is_null() && nr != 24 && nr != 228 {   /* not sched_yield / clock_gettime: too many */
        /* calls that take a path: show it */
        let pa = if [2u64, 4, 6, 21, 89, 87, 83, 80, 59].contains(&nr) { a0 }
                 else if [257u64, 262, 269, 263, 258, 267, 332, 439].contains(&nr) { a1 } else { 0 };
        let mut path: Vec<u8> = Vec::new();
        let p = (*th).proc_;
        if pa != 0 && !p.is_null() && uvm_check((*p).vm, pa, 1, false) {
            while path.len() < 95 && uvm_check((*p).vm, pa + path.len() as u64, 1, false) {
                let ch = *((pa + path.len() as u64) as *const u8);
                if ch == 0 { break; }
                path.push(ch);
            }
        }
        lxlog!("lx {}: {}({:x}, {:x}, {:x}) = {}{}{}", if p.is_null() { -1 } else { (*p).pid }, nr, a0, a1, a2, v,
               if path.is_empty() { "" } else { "  " }, B(&path));
    }
    if !th.is_null() { (*th).sys_nr = nr as u32; (*th).sys_eintr = nr != 15 && v == -EINTR; }
    (*r).eax = v as u64;
}

/// Exceptions: demand paging, a signal handler, or the end of a program that crashed.
#[no_mangle]
pub unsafe extern "C" fn lx_exception(r: *mut Regs, cr2: usize) -> CBool {
    let t = task_current();
    let th = lx_of(t);
    if th.is_null() { return 0; }
    let p = (*th).proc_;
    let cr2 = cr2 as u64;
    if (*r).int_no == 14 {
        let user_addr = (USER_LO..USER_HI).contains(&cr2);
        /* non-present faults, and present write faults (clean file-backed private
         * pages are mapped read-only until written); present read/exec faults
         * still fall through to SIGSEGV. */
        if user_addr && ((*r).err_code & 1 == 0 || (*r).err_code & 2 != 0) && uvm_fault((*p).vm, cr2, (*r).err_code & 2 != 0) { return 1; }
    }
    if (*r).cs & 3 == 0 { return 0; }                    /* a kernel bug: let the normal handler report it */
    const MAP: [(u64, c_int, &str); 8] = [(0, 8, "Floating point exception"), (6, 4, "Illegal instruction"), (13, 11, "Segmentation fault"),
        (14, 11, "Segmentation fault"), (16, 8, "Floating point exception"), (19, 8, "Floating point exception"),
        (17, 7, "Bus error"), (3, 5, "Trace/breakpoint trap")];
    let (mut sig, mut what) = (11, "Segmentation fault");
    for (vec, s, nm) in MAP { if vec == (*r).int_no { sig = s; what = nm; } }
    let mut code = 1;
    let mut a = cr2;
    if (*r).int_no == 14 { code = if (*r).err_code & 1 != 0 { 2 } else { 1 }; }   /* SEGV_ACCERR / SEGV_MAPERR */
    else if sig == 4 || sig == 8 { a = (*r).eip; }
    if lx_signal_fault(r, sig, code, a) { return 1; }    /* the program installed a handler */
    lxlog!("linux: pid {}: {} at {:x} (address {:x}, error {:x})", (*p).pid, what, (*r).eip, cr2, (*r).err_code);
    {   /* where: the file mapped there and the offset in it, and the instruction's bytes */
        let v = uvm_find((*p).vm, (*r).eip);
        if !v.is_null() && !(*v).fnode.is_null() {
            lxlog!("linux: pid {}:   in {} + {:x}", (*p).pid, B(node_name((*v).fnode)), (*r).eip.wrapping_sub((*v).start).wrapping_add((*v).foff));
        }
        lxlog!("linux: pid {}:   rax {:x} rbx {:x} rcx {:x} rdx {:x} rsi {:x} rdi {:x} rbp {:x} rsp {:x}", (*p).pid,
               (*r).eax, (*r).ebx, (*r).ecx, (*r).edx, (*r).esi, (*r).edi, (*r).ebp, (*r).esp);
        lxlog!("linux: pid {}:   r8 {:x} r9 {:x} r10 {:x} r11 {:x} r12 {:x} r13 {:x} r14 {:x} r15 {:x}", (*p).pid,
               (*r).r8, (*r).r9, (*r).r10, (*r).r11, (*r).r12, (*r).r13, (*r).r14, (*r).r15);
        if (*r).int_no == 14 {
            /* the mappings on either side of the faulting address */
            let (mut below, mut above): (*mut Vma, *mut Vma) = (null_mut(), null_mut());
            let mut v = (*(*p).vm).vmas;
            while !v.is_null() { if (*v).start <= cr2 { below = v; } else if above.is_null() { above = v; } v = (*v).next; }
            for (what, v) in [("below", below), ("above", above)] {
                if v.is_null() { continue; }
                let name = if (*v).fnode.is_null() { B(b"(anonymous)") } else { B(node_name((*v).fnode)) };
                lxlog!("linux: pid {}:   mapping {} {:x}-{:x} prot {} flags {:x} shm {} {}", (*p).pid, what, (*v).start, (*v).end, (*v).prot, (*v).flags, !(*v).shm.is_null(), name);
            }
        }
        if uvm_check((*p).vm, (*r).eip, 12, false) {
            let c = core::slice::from_raw_parts((*r).eip as *const u8, 12);
            lxlog!("linux: pid {}:   code {:02x} {:02x} {:02x} {:02x} {:02x} {:02x} {:02x} {:02x} {:02x} {:02x} {:02x} {:02x}", (*p).pid,
                   c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7], c[8], c[9], c[10], c[11]);
        }
    }
    if !(*p).con.is_null() {
        let mut m = [0u8; 128];
        bprintf(&mut m, format_args!("{}\n", what));
        let l = cstr(&m).len();
        if let Some(w) = (*(*p).con).write { w((*p).con, m.as_ptr() as *const c_char, l as c_int); }
    }
    (*p).term_sig = sig;
    lx_exit_group(p, 128 + sig);
    1
}
