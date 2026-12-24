//! The bridge to the C kernel: its heap as Rust's global allocator, `klog` as a log
//! macro, kernel panics for Rust panics, and the C entry points of the Rust modules.

use alloc::vec::Vec;
use core::alloc::{GlobalAlloc, Layout};
use core::ffi::{c_char, c_int, c_void};
use core::fmt::{self, Write};

use crate::{dmg, fat, net, netstack, pe};

#[macro_use]
mod w32;
mod fat32k;
mod ntfsk;
mod vfsk;
mod mediak;
mod volk;
mod shk;
mod imgk;
mod persistk;
mod pkgk;
mod w32misc;
mod w32k32;
mod w32shell;
mod winreg;
#[cfg(target_arch = "x86_64")]
pub mod lx;
#[cfg(target_arch = "x86")]
mod lx32;
use crate::netstack::{Netif, Stack, Tcb, St, DhcpState, DnsState, FwConfig, FwEvent, UdpFn};

extern "C" {
    fn kmalloc(n: usize) -> *mut c_void;
    fn kfree(p: *mut c_void);
    fn krealloc(p: *mut c_void, n: usize) -> *mut c_void;
    fn kmalloc_aligned(n: usize, align: usize) -> *mut c_void;
    fn kfree_aligned(p: *mut c_void);
    fn klog(fmt: *const c_char, ...);
    fn panic(fmt: *const c_char, ...) -> !;
    fn vfs_new_node(parent: *mut Vnode, name: *const c_char, dir: CBool) -> *mut Vnode;
    fn vfs_mount(root: *mut Vnode, label: *const c_char, kind: c_int) -> c_char;
    fn task_preempt_disable();
    fn task_preempt_enable();
    static rust_vnode_layout: [u32; 15];
    static rust_mdec_layout: [u32; 4];
    static rust_net_layout: [u32; 12];
    static rust_http_layout: [u32; 6];
    static rust_wp_layout: [u32; 6];
    static rust_pe_layout: [u32; 4];
    static rust_shader_layout: [u32; 24];
}

/// Keeps the timer-preemptive scheduler from switching tasks across a short kernel
/// critical section (such as a VFS tree mutation or walk). Nests safely; explicit
/// sleeps and yields still work. The C hooks are null-safe before task_init.
pub(crate) struct KernelPreemptGuard;
impl KernelPreemptGuard {
    pub fn new() -> Self { unsafe { task_preempt_disable(); } KernelPreemptGuard }
}
impl Drop for KernelPreemptGuard {
    fn drop(&mut self) { unsafe { task_preempt_enable(); } }
}

// ---------------------------------------------------------------- heap

/// kmalloc hands out 16-byte aligned blocks (src/kernel/mm.c); larger alignments go through
/// kmalloc_aligned, which keeps the raw pointer just below the block.
const KMALLOC_ALIGN: usize = 16;

struct KernelHeap;

unsafe impl GlobalAlloc for KernelHeap {
    unsafe fn alloc(&self, l: Layout) -> *mut u8 {
        let n = l.size().max(1);
        if l.align() <= KMALLOC_ALIGN { kmalloc(n) as *mut u8 } else { kmalloc_aligned(n, l.align()) as *mut u8 }
    }
    unsafe fn dealloc(&self, p: *mut u8, l: Layout) {
        if l.align() <= KMALLOC_ALIGN { kfree(p as *mut c_void) } else { kfree_aligned(p as *mut c_void) }
    }
    unsafe fn realloc(&self, p: *mut u8, l: Layout, new: usize) -> *mut u8 {
        if l.align() <= KMALLOC_ALIGN {
            return krealloc(p as *mut c_void, new.max(1)) as *mut u8;
        }
        let q = self.alloc(Layout::from_size_align_unchecked(new, l.align()));
        if !q.is_null() {
            core::ptr::copy_nonoverlapping(p, q, l.size().min(new));
            self.dealloc(p, l);
        }
        q
    }
}

#[global_allocator]
static HEAP: KernelHeap = KernelHeap;

// ---------------------------------------------------------------- log

/// Formats into a fixed buffer (no allocation, so it works when the heap is short);
/// longer messages are cut.
pub struct LineBuf { buf: [u8; 256], len: usize }

impl LineBuf {
    pub const fn new() -> Self { LineBuf { buf: [0; 256], len: 0 } }
    pub fn as_bytes(&self) -> &[u8] { &self.buf[..self.len] }
}

impl Write for LineBuf {
    fn write_str(&mut self, s: &str) -> fmt::Result {
        let room = self.buf.len() - 1 - self.len;                // keep one byte for the NUL
        let n = s.len().min(room);
        self.buf[self.len..self.len + n].copy_from_slice(&s.as_bytes()[..n]);
        self.len += n;
        Ok(())
    }
}

pub fn log_fmt(args: fmt::Arguments) {
    let mut b = LineBuf::new();
    let _ = b.write_fmt(args);
    let s = b.as_bytes();
    unsafe { klog(c"%.*s".as_ptr(), s.len() as c_int, s.as_ptr()) };
}

/// `klog!("x = {}", x)`: a line in the kernel log (the serial port), like C's klog().
#[macro_export]
macro_rules! klog {
    ($($arg:tt)*) => { $crate::kernel::log_fmt(format_args!($($arg)*)) };
}

#[panic_handler]
fn on_panic(info: &core::panic::PanicInfo) -> ! {
    let mut b = LineBuf::new();
    let _ = write!(b, "Rust: {}", info);
    let s = b.as_bytes();
    unsafe { panic(c"%.*s".as_ptr(), s.len() as c_int, s.as_ptr()) }
}

// ---------------------------------------------------------------- start-up

/// Called once by kmain after the heap is up: checks that allocation works and says so.
#[no_mangle]
pub extern "C" fn rust_init() {
    let mut v: Vec<u32> = Vec::new();
    for i in 0..1000u32 { v.push(i * 3); }
    let ok = v.iter().copied().sum::<u32>() == 3 * 999 * 1000 / 2;
    if unsafe { rust_net_layout } != net_layout() {
        unsafe { panic(c"Rust: the net_*_t structs in rust/src/kernel.rs do not match src/include/net.h".as_ptr()) }
    }
    if unsafe { rust_pe_layout } != pe_layout() {
        unsafe { panic(c"Rust: pe_hdr_t/pe_tls_t in rust/src/kernel.rs do not match src/win32/w32.h".as_ptr()) }
    }
    if !vnode_layout_ok() {
        unsafe { panic(c"Rust: vnode_t in rust/src/kernel.rs does not match src/include/fs.h".as_ptr()) }
    }
    if !pkgk::layout_ok() {
        unsafe { panic(c"Rust: pkg_t/pkg_entry_t/pkg_check_t in rust/src/kernel/pkgk.rs do not match src/include/pkg.h".as_ptr()) }
    }
    if unsafe { rust_shader_layout } != crate::dxbc::layout() {
        unsafe { panic(c"Rust: the shader structures in rust/src/dxbc.rs do not match src/win32/shader_priv.h".as_ptr()) }
    }
    #[cfg(target_arch = "x86_64")]
    if !lx::layout_ok() {
        unsafe { panic(c"Rust: task_t/regs_t/console_t/window_t in rust/src/kernel/lx do not match the C headers".as_ptr()) }
    }
    if !crate::html::layout_ok() {
        unsafe { panic(c"Rust: css_t/node_t/doc_t in rust/src/html.rs and css.rs do not match src/apps/browser.h".as_ptr()) }
    }
    if unsafe { rust_http_layout } != crate::http::layout() {
        unsafe { panic(c"Rust: http_response_t in rust/src/http.rs does not match src/include/net.h".as_ptr()) }
    }
    if unsafe { rust_wp_layout } != crate::wpdoc::layout() {
        unsafe { panic(c"Rust: cst_t/wpr_para_t in rust/src/wpdoc.rs do not match src/apps/wordpad.c".as_ptr()) }
    }
    if unsafe { rust_mdec_layout } != crate::pcm::layout() {
        unsafe { panic(c"Rust: mdec_info_t in rust/src/pcm.rs does not match src/include/mediadec.h".as_ptr()) }
    }
    {
        use core::mem::offset_of;
        let v = [offset_of!(Vnode, dir), offset_of!(Vnode, readonly), offset_of!(Vnode, data), offset_of!(Vnode, size)];
        if v != crate::adblock::node_head_offsets() {
            unsafe { panic(c"Rust: the vnode_t start in rust/src/adblock.rs does not match rust/src/kernel.rs".as_ptr()) }
        }
    }
    if !crate::dom::layout_ok() {
        unsafe { panic(c"Rust: ctrl_t/page_t in rust/src/dom.rs do not match src/apps/browser.h".as_ptr()) }
    }
    klog!("rust: wrldrs {} ready (heap {}; modules: inflate, fat, fat32, ntfs, vfs, dmg, net, netstack, pe, registry, win32 api, shell, images, html, persistence, fonts, packages, usb, shaders, linux, svg, dom, audio files, ad blocker, http, wordpad documents)", env!("CARGO_PKG_VERSION"), if ok { "ok" } else { "FAILED" });
}

// ---------------------------------------------------------------- inflate: crate::inflate::ffi

/// Slices for a C buffer; a null pointer is an empty buffer.
unsafe fn in_slice<'a>(p: *const u8, n: u32) -> &'a [u8] {
    if p.is_null() || n == 0 { &[] } else { core::slice::from_raw_parts(p, n as usize) }
}
#[allow(dead_code)]
unsafe fn out_slice<'a>(p: *mut u8, n: u32) -> &'a mut [u8] {
    if p.is_null() || n == 0 { &mut [] } else { core::slice::from_raw_parts_mut(p, n as usize) }
}

// ---------------------------------------------------------------- unwinding stubs

// The 32-bit edition links the prebuilt core/alloc of i586-unknown-linux-gnu, which were
// compiled for unwinding and so name these. With panic=abort nothing unwinds (the panic
// handler above never returns), so they are never called.
#[cfg(target_os = "linux")]
#[no_mangle]
pub extern "C" fn _Unwind_Resume() -> ! {
    unsafe { panic(c"Rust: _Unwind_Resume called".as_ptr()) }
}
#[cfg(target_os = "linux")]
#[no_mangle]
pub extern "C" fn rust_eh_personality() {}

// ---------------------------------------------------------------- the VFS (src/include/fs.h)

pub use crate::CBool;

/// rtc_time_t
#[repr(C)]
pub struct RtcTime { year: c_int, month: c_int, day: c_int, hour: c_int, minute: c_int, second: c_int, weekday: c_int }

/// vnode_t; rust_init() checks this against the C definition.
#[repr(C)]
pub struct Vnode {
    name: [c_char; 96],
    dir: CBool,
    readonly: CBool,
    data: *mut u8,
    size: u32,
    cap: u32,
    parent: *mut Vnode,
    child: *mut Vnode,
    next: *mut Vnode,
    mtime: RtcTime,
    drive: c_int,
    dirty: CBool,
    lazy: u32,
    lazy_loc: u64,
    open_refs: u32,
    deleted: CBool,
}
/// What the Linux layer (kernel/lx) reads of a node; the VFS (kernel/vfsk.rs) owns them.
#[allow(dead_code)]
impl Vnode {
    pub fn name_bytes(&self) -> &[u8] { unsafe { core::slice::from_raw_parts(self.name.as_ptr() as *const u8, 96) } }
    pub fn is_dir(&self) -> bool { self.dir != 0 }
    pub fn data(&self) -> *mut u8 { self.data }
    pub fn size(&self) -> u32 { self.size }
    pub fn parent(&self) -> *mut Vnode { self.parent }
    pub fn child(&self) -> *mut Vnode { self.child }
    pub fn next(&self) -> *mut Vnode { self.next }
    pub fn mtime6(&self) -> [c_int; 6] { let m = &self.mtime; [m.year, m.month, m.day, m.hour, m.minute, m.second] }
}

fn vnode_layout_ok() -> bool {
    use core::mem::{offset_of, size_of};
    let want = unsafe { rust_vnode_layout };
    want == [size_of::<Vnode>() as u32, offset_of!(Vnode, name) as u32, offset_of!(Vnode, dir) as u32, offset_of!(Vnode, readonly) as u32,
             offset_of!(Vnode, data) as u32, offset_of!(Vnode, size) as u32, offset_of!(Vnode, cap) as u32, offset_of!(Vnode, parent) as u32,
             offset_of!(Vnode, child) as u32, offset_of!(Vnode, next) as u32, offset_of!(Vnode, mtime) as u32, offset_of!(Vnode, drive) as u32,
             offset_of!(Vnode, dirty) as u32, offset_of!(Vnode, lazy) as u32, offset_of!(Vnode, lazy_loc) as u32]
}

/// A NUL-terminated copy of `s` in a stack buffer (names are at most 95 bytes in the VFS).
struct CName([u8; 96]);
impl CName {
    fn new(s: &str) -> Self {
        let mut b = [0u8; 96];
        let n = s.len().min(95);
        b[..n].copy_from_slice(&s.as_bytes()[..n]);
        CName(b)
    }
    fn ptr(&self) -> *const c_char { self.0.as_ptr() as *const c_char }
}

/// Copies `s` into a C buffer of `cap` bytes, cut to fit, NUL-terminated (like snprintf).
unsafe fn put_cstr(buf: *mut c_char, cap: c_int, s: &str) { put_cbytes(buf, cap, s.as_bytes()) }

unsafe fn put_cbytes(buf: *mut c_char, cap: c_int, s: &[u8]) {
    if buf.is_null() || cap <= 0 { return; }
    let n = s.len().min(cap as usize - 1);
    core::ptr::copy_nonoverlapping(s.as_ptr(), buf as *mut u8, n);
    *buf.add(n) = 0;
}

/// Hands a buffer to C: a kmalloc'd block (our allocator) that C frees with kfree, or NULL.
fn into_c_buffer(v: Vec<u8>) -> *mut u8 {
    if v.is_empty() { return core::ptr::null_mut(); }
    alloc::boxed::Box::into_raw(v.into_boxed_slice()) as *mut u8
}

/// Builds VFS nodes from a FAT volume: read-only, with the volume's dates.
struct VfsBuilder;
impl fat::Builder for VfsBuilder {
    type Node = *mut Vnode;
    fn dir(&mut self, parent: *mut Vnode, name: &str, t: fat::DosTime) -> *mut Vnode {
        node(parent, name, true, t)
    }
    fn file(&mut self, parent: *mut Vnode, name: &str, t: fat::DosTime, data: Vec<u8>) {
        let n = node(parent, name, false, t);
        if n.is_null() { return; }
        unsafe {
            (*n).size = data.len() as u32;
            (*n).cap = data.len() as u32;
            (*n).data = into_c_buffer(data);
        }
    }
}
fn node(parent: *mut Vnode, name: &str, dir: bool, t: fat::DosTime) -> *mut Vnode {
    let n = unsafe { vfs_new_node(parent, CName::new(name).ptr(), dir as CBool) };
    if !n.is_null() {
        unsafe {
            (*n).readonly = 1;
            (*n).mtime = RtcTime { year: t.year as c_int, month: t.month as c_int, day: t.day as c_int,
                                   hour: t.hour as c_int, minute: t.minute as c_int, second: t.second as c_int, weekday: 0 };
        }
    }
    n
}

/// Mounts the FAT volume in `img` as a new VFS tree: its root, or None with the reason.
fn mount_fat(img: &[u8]) -> Result<(*mut Vnode, fat::Info), &'static str> {
    let vol = fat::Volume::open(img)?;
    let root = unsafe { vfs_new_node(core::ptr::null_mut(), c"X:".as_ptr(), 1) };
    if root.is_null() { return Err("Not enough memory"); }
    let info = vol.load(root, &mut VfsBuilder);
    unsafe { (*root).readonly = 1; }
    klog!("fat: mounted FAT{} volume '{}' ({} clusters){}", info.bits, info.label, info.clusters,
          if info.damaged { "; the image is damaged, some entries were left out" } else { "" });
    Ok((root, info))
}

/// vnode_t *fat_mount_image(const uint8_t *img, uint32_t size, char *label_out, int label_cap, char *err, int errcap)
#[no_mangle]
pub unsafe extern "C" fn fat_mount_image(img: *const u8, size: u32, label: *mut c_char, lcap: c_int, err: *mut c_char, ecap: c_int) -> *mut Vnode {
    match mount_fat(in_slice(img, size)) {
        Ok((root, info)) => { put_cstr(label, lcap, &info.label); root }
        Err(e) => { put_cstr(err, ecap, e); core::ptr::null_mut() }
    }
}

/// uint8_t *dmg_extract(const uint8_t *file, uint32_t size, uint32_t *out_size, char *info, int icap):
/// the decoded disk (kfree it), or NULL with the reason in info.
#[no_mangle]
pub unsafe extern "C" fn dmg_extract(file: *const u8, size: u32, out_size: *mut u32, info: *mut c_char, icap: c_int) -> *mut u8 {
    match dmg::extract(in_slice(file, size)) {
        Ok(d) => {
            put_cstr(info, icap, &d.info);
            if !out_size.is_null() { *out_size = d.bytes.len() as u32; }
            let p = into_c_buffer(d.bytes);
            if p.is_null() { put_cstr(info, icap, "Empty disk image"); }
            p
        }
        Err(e) => { put_cstr(info, icap, &e); core::ptr::null_mut() }
    }
}

/// char dmg_mount(vnode_t *file, char *msg, int mcap): mounts a disk image file's FAT volume
/// as a new drive; its letter, or 0 with the reason in msg.
#[no_mangle]
pub unsafe extern "C" fn dmg_mount(file: *mut Vnode, msg: *mut c_char, mcap: c_int) -> c_char {
    let mut out = alloc::string::String::new();
    let letter = (|| -> Result<c_char, ()> {
        if file.is_null() { return Err(()); }
        let disk = dmg::extract(in_slice((*file).data, (*file).size)).map_err(|e| out = e)?;
        let (off, len) = dmg::find_partition(&disk.bytes).map_err(|why| {
            out = alloc::format!("{}. {} - this file system is not supported yet (FAT12/16/32 volumes are).", disk.info, why);
        })?;
        let (root, info) = mount_fat(&disk.bytes[off..off + len])
            .map_err(|e| out = alloc::format!("{}. Could not mount volume: {}", disk.info, e))?;
        let l = vfs_mount(root, CName::new(&info.label).ptr(), 2);
        if l == 0 { out = alloc::string::String::from("No free drive letters"); return Err(()); }
        out = alloc::format!("Mounted '{}' as {}: ({})", info.label, l as u8 as char, disk.info);
        klog!("dmg: {}", out);
        Ok(l)
    })();
    put_cstr(msg, mcap, &out);
    letter.unwrap_or(0)
}

// ---------------------------------------------------------------- network parsers (src/include/net.h)

#[repr(C)] pub struct NetArp { op: u32, spa: u32, tpa: u32, sha: [u8; 8] }
#[repr(C)] pub struct NetIpv4 { src: u32, dst: u32, proto: u32, off: u32, len: u32 }
#[repr(C)] pub struct NetUdp { sport: u32, dport: u32, off: u32, len: u32 }
#[repr(C)] pub struct NetTcp { sport: u32, dport: u32, seq: u32, ack: u32, flags: u32, win: u32, mss: u32, hl: u32 }
#[repr(C)] pub struct NetDhcp { kind: u32, yiaddr: u32, mask: u32, gw: u32, dns: u32, server: u32, lease: u32 }
fn net_layout() -> [u32; 12] {
    use core::mem::{offset_of, size_of};
    [size_of::<NetArp>() as u32, size_of::<NetIpv4>() as u32, size_of::<NetUdp>() as u32, size_of::<NetTcp>() as u32,
     size_of::<NetDhcp>() as u32, size_of::<Netif>() as u32, offset_of!(Netif, mac) as u32, offset_of!(Netif, ip) as u32,
     offset_of!(Netif, rx_dropped) as u32, size_of::<FwEvent>() as u32, size_of::<NicOps>() as u32, size_of::<PciDev>() as u32]
}

/// Stores `v` through `out` when both are there; the C bool result.
unsafe fn give<T>(out: *mut T, v: Option<T>) -> CBool {
    match v {
        Some(v) if !out.is_null() => { out.write(v); 1 }
        _ => 0,
    }
}

/// uint16_t ip_checksum(const void *data, uint32_t len, uint32_t initial)
#[no_mangle]
pub unsafe extern "C" fn ip_checksum(data: *const u8, len: u32, initial: u32) -> u16 {
    net::checksum(in_slice(data, len), initial)
}

/// bool str_to_ip(const char *s, uint32_t *ip)
#[no_mangle]
pub unsafe extern "C" fn str_to_ip(s: *const c_char, ip: *mut u32) -> CBool {
    if s.is_null() { return 0; }
    give(ip, net::parse_ipv4_addr(core::ffi::CStr::from_ptr(s).to_bytes()))
}

#[no_mangle]
pub unsafe extern "C" fn net_parse_arp(p: *const u8, len: u32, out: *mut NetArp) -> CBool {
    let mut sha = [0u8; 8];
    give(out, net::arp(in_slice(p, len)).map(|a| { sha[..6].copy_from_slice(&a.sha); NetArp { op: a.op as u32, spa: a.spa, tpa: a.tpa, sha } }))
}

#[no_mangle]
pub unsafe extern "C" fn net_parse_ipv4(p: *const u8, len: u32, out: *mut NetIpv4) -> CBool {
    give(out, net::ipv4(in_slice(p, len)).map(|i| NetIpv4 { src: i.src, dst: i.dst, proto: i.proto as u32, off: i.off as u32, len: i.len as u32 }))
}

#[no_mangle]
pub unsafe extern "C" fn net_parse_udp(p: *const u8, len: u32, out: *mut NetUdp) -> CBool {
    give(out, net::udp(in_slice(p, len)).map(|u| NetUdp { sport: u.sport as u32, dport: u.dport as u32, off: u.off as u32, len: u.len as u32 }))
}

#[no_mangle]
pub unsafe extern "C" fn net_parse_tcp(p: *const u8, len: u32, out: *mut NetTcp) -> CBool {
    give(out, net::tcp(in_slice(p, len)).map(|t| NetTcp {
        sport: t.sport as u32, dport: t.dport as u32, seq: t.seq, ack: t.ack, flags: t.flags as u32,
        win: t.win as u32, mss: t.mss as u32, hl: t.hl as u32,
    }))
}

#[no_mangle]
pub unsafe extern "C" fn net_parse_dhcp(m: *const u8, len: u32, xid: u32, out: *mut NetDhcp) -> CBool {
    give(out, net::dhcp(in_slice(m, len), xid).map(|d| NetDhcp {
        kind: d.kind as u32, yiaddr: d.yiaddr, mask: d.mask, gw: d.gw, dns: d.dns, server: d.server, lease: d.lease,
    }))
}

/// int net_parse_dns(const uint8_t *m, uint32_t len, uint16_t id, uint32_t *ip, int *rcode)
#[no_mangle]
pub unsafe extern "C" fn net_parse_dns(m: *const u8, len: u32, id: u16, ip: *mut u32, rcode: *mut c_int) -> c_int {
    match net::dns(in_slice(m, len), id) {
        net::Dns::NotOurs => -1,
        net::Dns::Address(a) => { if !ip.is_null() { *ip = a; } 1 }
        net::Dns::NoAddress { rcode: r } => { if !rcode.is_null() { *rcode = r as c_int; } 0 }
    }
}

// ---------------------------------------------------------------- the network stack (src/include/net.h)

extern "C" {
    fn timer_ticks() -> u32;
    fn task_sleep(ms: u32);
    fn rand_next() -> u32;
    fn task_create(name: *const c_char, entry: extern "C" fn(*mut c_void), arg: *mut c_void, stack: u32) -> *mut c_void;
    fn vfs_read_file(path: *const c_char, size: *mut u32) -> *mut u8;
    fn pci_list(out: *mut *mut PciDev) -> c_int;
    static computer_name: [c_char; 32];
    fn virtionet_probe(ops: *mut NicOps) -> CBool;
    fn vmxnet3_probe(ops: *mut NicOps) -> CBool;
    fn e1000_probe(ops: *mut NicOps) -> CBool;
    fn igb_probe(ops: *mut NicOps) -> CBool;
    fn rtl8169_probe(ops: *mut NicOps) -> CBool;
    fn rtl8139_probe(ops: *mut NicOps) -> CBool;
    fn pcnet_probe(ops: *mut NicOps) -> CBool;
}

/// nic_ops_t: what a network card driver's probe fills in.
#[repr(C)]
pub struct NicOps {
    name: *const c_char,
    send: Option<unsafe extern "C" fn(*const c_void, u32) -> CBool>,
    poll: Option<unsafe extern "C" fn()>,
    link_up: Option<unsafe extern "C" fn() -> CBool>,
}

/// pci_dev_t
#[repr(C)]
pub struct PciDev { bus: u8, dev: u8, func: u8, vendor: u16, device: u16, cls: u8, sub: u8, prog: u8 }

/// The interface's settings, shared with C (drivers, shell, Security Center).
#[no_mangle]
pub static mut netif: Netif = Netif::new();
/// The inbound firewall's switches (Security Center, saved settings).
#[no_mangle]
pub static mut fw_enabled: CBool = 0;
#[no_mangle]
pub static mut fw_block_tcp: CBool = 1;
#[no_mangle]
pub static mut fw_block_udp: CBool = 1;
#[no_mangle]
pub static mut fw_blocked: u32 = 0;

static mut NIC: NicOps = NicOps { name: core::ptr::null(), send: None, poll: None, link_up: None };

/// The stack, used by one task at a time. Kernel tasks switch only when they block, and no
/// code here blocks while it holds the stack, so `with_stack` is never entered twice; the
/// flag turns a mistake into a clear kernel panic instead of two live &mut to the stack.
struct StackCell { busy: core::cell::Cell<bool>, st: core::cell::UnsafeCell<Stack> }
unsafe impl Sync for StackCell {}
static STACK: StackCell = StackCell { busy: core::cell::Cell::new(false), st: core::cell::UnsafeCell::new(Stack::new()) };

struct KernelLink;
impl netstack::Link for KernelLink {
    fn now(&self) -> u32 { unsafe { timer_ticks() } }
    fn rand(&mut self) -> u32 { unsafe { rand_next() ^ (rdtsc() as u32) } }
    fn send(&mut self, frame: &[u8]) -> bool {
        match unsafe { NIC.send } { Some(f) => unsafe { f(frame.as_ptr() as *const c_void, frame.len() as u32) != 0 }, None => false }
    }
}
fn rdtsc() -> u64 {
    #[cfg(target_arch = "x86_64")] unsafe { core::arch::x86_64::_rdtsc() }
    #[cfg(target_arch = "x86")] unsafe { core::arch::x86::_rdtsc() }
}

fn with_stack<R>(f: impl FnOnce(&mut Stack, &mut netstack::Io) -> R) -> R {
    let _preempt = KernelPreemptGuard::new();       /* the stack is a single mutable borrow */
    if STACK.busy.replace(true) { unsafe { panic(c"Rust: the network stack was entered twice".as_ptr()) } }
    let name = unsafe { &*core::ptr::addr_of!(computer_name) };
    let len = name.iter().position(|&c| c == 0).unwrap_or(name.len());
    let host = unsafe { core::slice::from_raw_parts(name.as_ptr() as *const u8, len) };
    let mut link = KernelLink;
    let mut io = netstack::Io { nif: unsafe { &mut *core::ptr::addr_of_mut!(netif) }, link: &mut link, hostname: host };
    let r = f(unsafe { &mut *STACK.st.get() }, &mut io);
    STACK.busy.set(false);
    r
}
fn nif() -> &'static Netif { unsafe { &*core::ptr::addr_of!(netif) } }
fn now() -> u32 { unsafe { timer_ticks() } }
fn sleep(ms: u32) { unsafe { task_sleep(ms) } }

/// A dotted quad for messages.
struct Ip(u32);
impl fmt::Display for Ip {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result { let a = self.0.to_be_bytes(); write!(f, "{}.{}.{}.{}", a[0], a[1], a[2], a[3]) }
}
/// A message into a C buffer.
unsafe fn put_fmt(buf: *mut c_char, cap: c_int, args: fmt::Arguments) {
    let mut b = LineBuf::new();
    let _ = b.write_fmt(args);
    put_cstr(buf, cap, core::str::from_utf8(b.as_bytes()).unwrap_or(""));
}

/// void ip_to_str(uint32_t ip, char *buf), buf >= 16
#[no_mangle]
pub unsafe extern "C" fn ip_to_str(ip: u32, buf: *mut c_char) { put_fmt(buf, 16, format_args!("{}", Ip(ip))); }

// ---- the interface and the network task

#[no_mangle]
pub unsafe extern "C" fn net_rx(frame: *const u8, len: u32) {
    let f = in_slice(frame, len);
    /* The stack only handles ARP and IPv4. Real LANs carry IPv6, VLAN, LLDP
     * and other multicast traffic continuously; ignore those before touching
     * the stack or waking waiters so background broadcast traffic does not
     * turn into per-packet work. */
    if f.len() < 14 { return; }
    let ethertype = u16::from_be_bytes([f[12], f[13]]);
    if ethertype != 0x0800 && ethertype != 0x0806 { return; }
    let fw = FwConfig { enabled: fw_enabled != 0, block_tcp: fw_block_tcp != 0, block_udp: fw_block_udp != 0 };
    let r = with_stack(|st, io| st.rx(io, f, fw));
    fw_blocked = fw_blocked.wrapping_add(r.blocked);
    // a C handler is called with the stack free, so it can send in reply
    if let Some(d) = r.delivery {
        (d.f)(d.src, d.sport, f.as_ptr().add(d.off), d.len as u32, d.ctx as *mut c_void);
    }
    #[cfg(target_arch = "x86_64")]
    if r.touched || r.delivery.is_some() || r.blocked != 0 { lx::wake_events(); }
}

/// Network Connections: the adapter switched off by the user, a fixed address in place of DHCP
/// (ip 0: DHCP), and when the connection last came up (for the status dialog's Duration).
static mut NET_DISABLED: bool = false;
static mut NET_STATIC: [u32; 4] = [0; 4];
static mut NET_UP_SINCE: u32 = 0;
static mut NET_RECHECK: bool = false;

/// Gives the interface its address once the link is up: the fixed one, or DHCP.
unsafe fn configure(st: &mut Stack, io: &mut netstack::Io) {
    let s = *core::ptr::addr_of!(NET_STATIC);
    if s[0] != 0 {
        st.dhcp_stop();
        io.nif.ip = s[0]; io.nif.mask = if s[1] != 0 { s[1] } else { 0xFFFF_FF00 }; io.nif.gw = s[2];
        io.nif.dns = if s[3] != 0 { s[3] } else { s[2] };
        io.nif.dhcp_server = 0; io.nif.lease_s = 0; io.nif.configured = 1;
        NET_UP_SINCE = now();
    } else { st.dhcp_renew(io); }
}

extern "C" fn net_loop(_arg: *mut c_void) {
    /* Idle polling only needs to notice a link change; after actual traffic we poll the
     * NIC faster for latency, but an idle open connection is not traffic. Stack timers
     * have millisecond-scale deadlines (RTO >= 1 s, ARP retry 250 ms, DHCP retry >= 1 s),
     * so running them every 20 ms is plenty and avoids walking the connection list
     * hundreds of times a second. With the link down or the adapter off, only the link
     * state is checked, so a much slower cadence is enough. */
    const IDLE_MS: u32 = 20;
    const DOWN_MS: u32 = 100;
    const ACTIVE_MS: u32 = 2;
    const DHCP_MS: u32 = 2;
    const TICK_MS: u32 = 20;
    const BUSY_HOLD_MS: u32 = 250;
    const DHCP_FAST_MS: u32 = 1500;
    let mut was_up = false;
    let mut last_conns = 0usize;
    let mut next_tick = 0u32;
    let mut last_tx = 0u32;
    let mut busy_until = 0u32;
    let mut dhcp_was_pending = false;
    let mut dhcp_since = 0u32;
    loop {
        let mut changed = false;
        let pre_tx = nif().tx_packets;
        unsafe {
            let disabled = NET_DISABLED;
            let up = !disabled && NIC.link_up.is_some_and(|f| f() != 0);
            /* No receive frames can arrive while the link is down or the adapter is off,
             * so leave the NIC alone then (link_up above still notices it coming back). */
            if up {
                if let Some(p) = NIC.poll { p(); }
            }
            if up != was_up || core::mem::take(&mut *core::ptr::addr_of_mut!(NET_RECHECK)) {
                if up != was_up { klog!("net: link {}", if up { "up" } else if disabled { "down (disabled)" } else { "down" }); }
                was_up = up;
                (*core::ptr::addr_of_mut!(netif)).link = up as CBool;
                if up { with_stack(|st, io| configure(st, io)); }
                else { with_stack(|st, io| { st.dhcp_stop(); io.nif.configured = 0; io.nif.ip = 0; }); }
                changed = true;
                next_tick = now();                   /* run DHCP/stack timers right away */
            }
            let tnow = now();
            let tick_due = (tnow.wrapping_sub(next_tick) as i32) >= 0;
            let (bound, dhcp_pending, conns, ticked) = with_stack(|st, io| {
                let bound = core::mem::take(&mut st.dhcp_bound_event);
                let pending = matches!(st.dhcp_state(), DhcpState::Discover | DhcpState::Request);
                let conns = st.tcp.count();
                let ticked = tick_due && (up || conns > 0 || pending);
                if ticked { st.tick(io); }
                (bound, pending, conns, ticked)
            });
            if ticked { next_tick = now().wrapping_add(TICK_MS); }
            /* Only our own transmissions (replies, ACKs, requests) mean a real
             * conversation is in progress. Incoming LAN broadcast/multicast
             * traffic is not traffic for us: letting it hold the 2 ms cadence
             * kept netd at 500 Hz forever on a real network. */
            let tx = nif().tx_packets;
            if tx != pre_tx || tx != last_tx {
                busy_until = now().wrapping_add(BUSY_HOLD_MS);
            }
            last_tx = tx;
            if dhcp_pending && !dhcp_was_pending { dhcp_since = tnow; }
            dhcp_was_pending = dhcp_pending;
            if bound {
                NET_UP_SINCE = now();
                let n = nif();
                klog!("dhcp: address {}, gateway {}, DNS {}, lease {}s", Ip(n.ip), Ip(n.gw), Ip(n.dns), n.lease_s);
            }
            /* Packets wake Linux waiters from net_rx; here only state changes matter,
             * not every tick while a connection exists. */
            #[cfg(target_arch = "x86_64")]
            if changed || bound || conns != last_conns { lx::wake_events(); }
            last_conns = conns;
            let busy = (busy_until.wrapping_sub(tnow) as i32) > 0;
            let dhcp_fast = dhcp_pending && tnow.wrapping_sub(dhcp_since) < DHCP_FAST_MS;
            let ms = if disabled || !up { DOWN_MS }
                     else if dhcp_fast { DHCP_MS }
                     else if busy { ACTIVE_MS }
                     else { IDLE_MS };
            sleep(ms);
        }
    }
}

/// void net_init(void): finds a network card, then starts the network task and DHCP.
#[no_mangle]
pub unsafe extern "C" fn net_init() {
    *core::ptr::addr_of_mut!(netif) = Netif::new();
    // first match wins: paravirtual cards first, then the emulated/real ones
    let probes: [unsafe extern "C" fn(*mut NicOps) -> CBool; 7] = [virtionet_probe, vmxnet3_probe, e1000_probe, igb_probe, rtl8169_probe, rtl8139_probe, pcnet_probe];
    let mut found = false;
    for p in probes {
        *core::ptr::addr_of_mut!(NIC) = NicOps { name: core::ptr::null(), send: None, poll: None, link_up: None };
        if p(core::ptr::addr_of_mut!(NIC)) != 0 { found = true; break; }
    }
    let n = &mut *core::ptr::addr_of_mut!(netif);
    if !found {
        let mut devs: *mut PciDev = core::ptr::null_mut();
        let count = pci_list(&mut devs);
        for i in 0..count.max(0) as usize {
            let d = &*devs.add(i);
            if d.cls == 0x02 { klog!("net: no driver for network adapter {:04x}:{:04x}", d.vendor, d.device); }
        }
        klog!("net: no supported network adapter found");
        put_cstr(n.driver.as_mut_ptr() as *mut c_char, 48, "No supported adapter");
        return;
    }
    n.present = 1;
    with_stack(|st, _| st.dhcp_start());
    task_create(c"netd".as_ptr(), net_loop, core::ptr::null_mut(), 32768);
}

#[no_mangle]
pub extern "C" fn net_ready() -> CBool { nif().ready() as CBool }

fn wait_ready(ms: u32) -> bool {
    let t0 = now();
    while !nif().ready() {
        if nif().present == 0 || now().wrapping_sub(t0) > ms { return false; }
        sleep(20);
    }
    true
}
#[no_mangle]
pub extern "C" fn net_wait_ready(ms: u32) -> CBool { wait_ready(ms) as CBool }

#[no_mangle]
pub extern "C" fn dhcp_renew() {
    if unsafe { NET_DISABLED } { return; }
    with_stack(|st, io| unsafe { configure(st, io) });
}

/// void net_set_enabled(bool on): Network Connections' Disable / Enable.
#[no_mangle]
pub unsafe extern "C" fn net_set_enabled(on: CBool) { NET_DISABLED = on == 0; NET_RECHECK = true; }
#[no_mangle]
pub unsafe extern "C" fn net_enabled() -> CBool { (!NET_DISABLED) as CBool }
/// void net_set_static(ip, mask, gw, dns): a fixed address; ip 0 goes back to DHCP.
#[no_mangle]
pub unsafe extern "C" fn net_set_static(ip: u32, mask: u32, gw: u32, dns: u32) {
    *core::ptr::addr_of_mut!(NET_STATIC) = [ip, mask, gw, dns];
    NET_RECHECK = true;
}
#[no_mangle]
pub unsafe extern "C" fn net_is_static() -> CBool { (NET_STATIC[0] != 0) as CBool }
/// uint32_t net_up_ms(void): milliseconds since the address was configured (0 when not connected).
#[no_mangle]
pub unsafe extern "C" fn net_up_ms() -> u32 { if nif().ready() { now().wrapping_sub(NET_UP_SINCE) } else { 0 } }

static mut STATUS: [u8; 96] = [0; 96];
/// const char *net_status_text(void): one line for the UI.
#[no_mangle]
pub unsafe extern "C" fn net_status_text() -> *const c_char {
    let n = nif();
    if n.present == 0 { return c"No network adapter".as_ptr(); }
    if NET_DISABLED { return c"Disabled".as_ptr(); }
    if n.link == 0 { return c"Network cable unplugged".as_ptr(); }
    if n.configured == 0 { return c"Acquiring network address...".as_ptr(); }
    let buf = core::ptr::addr_of_mut!(STATUS) as *mut c_char;
    put_fmt(buf, 96, format_args!("Connected - {}", Ip(n.ip)));
    buf
}

// ---- IP, ICMP, UDP, firewall

#[no_mangle]
pub unsafe extern "C" fn ip_send(dst: u32, proto: u8, payload: *const u8, len: u32) -> CBool {
    let p = in_slice(payload, len);
    with_stack(|st, io| st.core.ip_send(io, dst, proto, p)) as CBool
}

/// int icmp_ping(uint32_t dst, uint16_t seq, uint32_t timeout_ms): round-trip ms, or -1
#[no_mangle]
pub extern "C" fn icmp_ping(dst: u32, seq: u16, timeout: u32) -> c_int {
    let t0 = now();
    if !with_stack(|st, io| st.ping_send(io, dst, seq)) { return -1; }
    while now().wrapping_sub(t0) < timeout {
        if with_stack(|st, _| st.ping_answered(seq)) { return now().wrapping_sub(t0) as c_int; }
        sleep(1);
    }
    -1
}

#[no_mangle]
pub extern "C" fn net_ephemeral_port() -> u16 { with_stack(|st, io| st.ephemeral_port(io)) }
#[no_mangle]
pub extern "C" fn udp_bind(port: u16, h: Option<UdpFn>, ctx: *mut c_void) -> CBool {
    match h { Some(f) => with_stack(|st, _| st.udp_bind(port, f, ctx as usize)) as CBool, None => 0 }
}
#[no_mangle]
pub extern "C" fn udp_unbind(port: u16) { with_stack(|st, _| st.udp_unbind(port)) }
#[no_mangle]
pub unsafe extern "C" fn udp_send(dst: u32, sport: u16, dport: u16, data: *const u8, len: u32) -> CBool {
    let d = in_slice(data, len);
    with_stack(|st, io| st.udp_send(io, dst, sport, dport, d)) as CBool
}

#[no_mangle]
pub extern "C" fn fw_port_allowed(p: u16) -> CBool { with_stack(|st, _| st.fw_port_allowed(p)) as CBool }
#[no_mangle]
pub extern "C" fn fw_allow_port(p: u16) -> CBool { with_stack(|st, _| st.fw_allow_port(p)) as CBool }
#[no_mangle]
pub extern "C" fn fw_clear_ports() { with_stack(|st, _| st.fw_clear_ports()) }
#[no_mangle]
pub extern "C" fn fw_port_count() -> c_int { with_stack(|st, _| st.fw_ports().len() as c_int) }
#[no_mangle]
pub extern "C" fn fw_port_at(i: c_int) -> u16 { with_stack(|st, _| st.fw_ports().get(i as usize).copied().unwrap_or(0)) }
#[no_mangle]
pub extern "C" fn fw_remove_port(p: u16) -> CBool { with_stack(|st, _| st.fw_remove_port(p)) as CBool }
#[no_mangle]
pub extern "C" fn fw_log_count() -> c_int { with_stack(|st, _| st.fw_log_count() as c_int) }
/// const fw_event_t *fw_log_at(int i): 0 = the most recent blocked attempt (in the stack, which lives forever)
#[no_mangle]
pub extern "C" fn fw_log_at(i: c_int) -> *const FwEvent {
    if i < 0 { return core::ptr::null(); }
    with_stack(|st, _| st.fw_log_at(i as usize).map_or(core::ptr::null(), |e| e as *const FwEvent))
}

// ---- DNS

/// bool dns_resolve(const char *name, uint32_t *ip, char *err, int errcap)
#[no_mangle]
pub unsafe extern "C" fn dns_resolve(name: *const c_char, ip: *mut u32, err: *mut c_char, errcap: c_int) -> CBool {
    if name.is_null() || ip.is_null() { return 0; }
    let Ok(name) = core::ffi::CStr::from_ptr(name).to_str() else {
        put_cstr(err, errcap, "That is not a valid server name."); return 0;
    };
    if let Some(a) = net::parse_ipv4_addr(name.as_bytes()) { *ip = a; return 1; }
    if name.eq_ignore_ascii_case("localhost") { *ip = 0x7F00_0001; return 1; }
    // the hosts file
    let mut size = 0u32;
    let text = vfs_read_file(c"C:\\WRLD\\hosts".as_ptr(), &mut size);
    if !text.is_null() {
        let hit = netstack::hosts_lookup(core::slice::from_raw_parts(text, size as usize), name);
        kfree(text as *mut c_void);
        if let Some(a) = hit { *ip = a; return 1; }
    }
    if let Some(a) = with_stack(|st, _| st.dns_cache_get(name, now())) { *ip = a; return 1; }
    if !wait_ready(8000) { put_cstr(err, errcap, "The network is not connected."); return 0; }
    if nif().dns == 0 { put_cstr(err, errcap, "No DNS server is configured."); return 0; }
    let Some(slot) = with_stack(|st, io| st.dns_begin(io, name)) else {
        put_fmt(err, errcap, format_args!("The server name \"{}\" could not be looked up.", name)); return 0;
    };
    let mut state = DnsState::Waiting;
    for attempt in 0..3 {
        if attempt > 0 { with_stack(|st, io| st.dns_send(io, slot, name)); }
        let t0 = now();
        while now().wrapping_sub(t0) < 1500 {
            state = with_stack(|st, _| st.dns_state(slot));
            if state != DnsState::Waiting { break; }
            sleep(5);
        }
        if state != DnsState::Waiting { break; }
    }
    let rcode = with_stack(|st, _| { let r = st.dns_rcode(slot); st.dns_end(slot); r });
    match state {
        DnsState::Address(a) => {
            with_stack(|st, io| st.dns_cache_put(io, name, a));
            *ip = a;
            1
        }
        _ if rcode == 3 => { put_fmt(err, errcap, format_args!("The server name \"{}\" could not be found.", name)); 0 }
        _ => { put_fmt(err, errcap, format_args!("The DNS server did not answer for \"{}\".", name)); 0 }
    }
}

// ---- TCP: handles are the connections' addresses; the stack checks them before use

fn tcb<R>(h: *const Tcb, f: impl FnOnce(&mut Tcb) -> R) -> Option<R> { with_stack(|st, _| st.tcp.get(h).map(f)) }

#[no_mangle]
pub extern "C" fn tcp_count() -> c_int { with_stack(|st, _| st.tcp.count() as c_int) }

#[no_mangle]
pub extern "C" fn tcp_open_from(ip: u32, port: u16, lport: u16) -> *mut Tcb {
    if !nif().ready() { return core::ptr::null_mut(); }
    with_stack(|st, io| {
        let lp = if lport != 0 { lport } else { st.ephemeral_port(io) };
        st.tcp.open(&mut st.core, io, lp, ip, port)
    }).unwrap_or(core::ptr::null_mut())
}
#[no_mangle]
pub extern "C" fn tcp_open(ip: u32, port: u16) -> *mut Tcb { tcp_open_from(ip, port, 0) }

/// tcb_t *tcp_connect(uint32_t ip, uint16_t port, uint32_t timeout_ms, char *err, int errcap)
#[no_mangle]
pub unsafe extern "C" fn tcp_connect(ip: u32, port: u16, timeout: u32, err: *mut c_char, errcap: c_int) -> *mut Tcb {
    if !wait_ready(8000) { put_cstr(err, errcap, "The network is not connected."); return core::ptr::null_mut(); }
    let Some(h) = with_stack(|st, io| { let lp = st.ephemeral_port(io); st.tcp.open(&mut st.core, io, lp, ip, port) }) else {
        put_cstr(err, errcap, "Not enough memory for a connection."); return core::ptr::null_mut();
    };
    let t0 = now();
    while tcb(h, |t| t.state) == Some(St::SynSent) && now().wrapping_sub(t0) < timeout { sleep(2); }
    let (state, e) = tcb(h, |t| (t.state, t.err)).unwrap_or((St::Closed, 3));
    if state != St::Established {
        if e == 1 { put_fmt(err, errcap, format_args!("The connection to {} port {} was refused.", Ip(ip), port)); }
        else { put_fmt(err, errcap, format_args!("The connection to {} port {} timed out.", Ip(ip), port)); }
        with_stack(|st, io| st.tcp.abort(&mut st.core, io, h));
        return core::ptr::null_mut();
    }
    h
}

/// int tcp_send(tcb_t *t, const void *data, uint32_t len): waits for room; bytes queued, -1 on error
#[no_mangle]
pub unsafe extern "C" fn tcp_send(h: *mut Tcb, data: *const u8, len: u32) -> c_int {
    let d = in_slice(data, len);
    let mut done = 0usize;
    while done < d.len() {
        let n = with_stack(|st, io| st.tcp.send(&mut st.core, io, h, &d[done..]));
        if n < 0 { return if done > 0 { done as c_int } else { -1 }; }
        if n == 0 { sleep(2); continue; }
        done += n as usize;
    }
    done as c_int
}
#[no_mangle]
pub unsafe extern "C" fn tcp_send_nb(h: *mut Tcb, data: *const u8, len: u32) -> c_int {
    let d = in_slice(data, len);
    with_stack(|st, io| st.tcp.send(&mut st.core, io, h, d))
}

/// int tcp_recv(tcb_t *t, void *buf, uint32_t max, uint32_t timeout_ms): >0 bytes, 0 closed by the peer, -1 error, -2 timeout
#[no_mangle]
pub unsafe extern "C" fn tcp_recv(h: *mut Tcb, buf: *mut u8, max: u32, timeout: u32) -> c_int {
    let out = out_slice(buf, max);
    let t0 = now();
    loop {
        let r = with_stack(|st, io| -> Option<c_int> {
            let t = st.tcp.get(h)?;
            if t.rlen() > 0 { return Some(st.tcp.recv(&mut st.core, io, h, out) as c_int); }
            if t.fin_rcvd { return Some(0); }
            if t.state == St::Closed { return Some(if t.err != 0 { -1 } else { 0 }); }
            Some(i32::MIN)
        });
        match r {
            None => return -1,
            Some(i32::MIN) => {}
            Some(v) => return v,
        }
        if now().wrapping_sub(t0) > timeout { return -2; }
        sleep(1);
    }
}
#[no_mangle]
pub unsafe extern "C" fn tcp_peek(h: *mut Tcb, buf: *mut u8, max: u32) -> c_int {
    let out = out_slice(buf, max);
    tcb(h, |t| {
        if t.rlen() == 0 { return if t.fin_rcvd || t.state == St::Closed { 0 } else { -2 }; }
        t.read(out, false) as c_int
    }).unwrap_or(-1)
}
#[no_mangle]
pub extern "C" fn tcp_shutdown_wr(h: *mut Tcb) { with_stack(|st, io| st.tcp.shutdown_wr(&mut st.core, io, h)) }
#[no_mangle]
pub extern "C" fn tcp_close(h: *mut Tcb) { with_stack(|st, io| st.tcp.close(&mut st.core, io, h)) }
#[no_mangle]
pub extern "C" fn tcp_status(h: *mut Tcb) -> c_int { tcb(h, |t| t.status()).unwrap_or(-1) }
#[no_mangle]
pub extern "C" fn tcp_error(h: *mut Tcb) -> c_int { tcb(h, |t| t.err).unwrap_or(0) }
#[no_mangle]
pub extern "C" fn tcp_recv_ready(h: *mut Tcb) -> CBool { tcb(h, |t| t.recv_ready()).unwrap_or(false) as CBool }
#[no_mangle]
pub extern "C" fn tcp_send_ready(h: *mut Tcb) -> CBool { tcb(h, |t| t.send_ready()).unwrap_or(false) as CBool }
#[no_mangle]
pub extern "C" fn tcp_hup(h: *mut Tcb) -> CBool { tcb(h, |t| t.hup()).unwrap_or(false) as CBool }
#[no_mangle]
pub extern "C" fn tcp_local_port(h: *mut Tcb) -> u16 { tcb(h, |t| t.lport).unwrap_or(0) }
#[no_mangle]
pub extern "C" fn tcp_remote_port(h: *mut Tcb) -> u16 { tcb(h, |t| t.rport).unwrap_or(0) }
#[no_mangle]
pub extern "C" fn tcp_remote_ip(h: *mut Tcb) -> u32 { tcb(h, |t| t.rip).unwrap_or(0) }
#[no_mangle]
pub extern "C" fn tcp_listen(port: u16) -> c_int { with_stack(|st, _| st.tcp.listen(port)) }
#[no_mangle]
pub extern "C" fn tcp_unlisten(port: u16) { with_stack(|st, _| st.tcp.unlisten(now(), port)) }
#[no_mangle]
pub extern "C" fn tcp_accept_ready(port: u16) -> CBool { with_stack(|st, _| st.tcp.accept_ready(port)) as CBool }
#[no_mangle]
pub extern "C" fn tcp_accept(port: u16) -> *mut Tcb { with_stack(|st, _| st.tcp.accept(now(), port)).unwrap_or(core::ptr::null_mut()) }

// ---------------------------------------------------------------- the PE format (src/win32/w32.h)

#[cfg(target_arch = "x86_64")]
const ARCH: pe::Arch = pe::Arch::X64;
#[cfg(target_arch = "x86")]
const ARCH: pe::Arch = pe::Arch::X86;

/// pe_hdr_t
#[repr(C)]
pub struct PeHdr {
    image_base: u64, stack_reserve: u64,
    entry: u32, size_image: u32, size_headers: u32, subsystem: u32, characteristics: u32, nsections: u32, nrva: u32, machine: u32,
    dir_rva: [u32; 16], dir_size: [u32; 16],
}
/// pe_tls_t
#[repr(C)]
pub struct PeTls { callbacks: u64, data_off: u32, data_len: u32, zero_fill: u32, index_off: u32 }

fn pe_layout() -> [u32; 4] {
    use core::mem::{offset_of, size_of};
    [size_of::<PeHdr>() as u32, offset_of!(PeHdr, entry) as u32, offset_of!(PeHdr, dir_rva) as u32, size_of::<PeTls>() as u32]
}

/// The kind of image C kept: the edition's own, or (64-bit edition, WoW64) a 32-bit one.
fn arch_of(h: &PeHdr) -> pe::Arch { if h.machine == 0x014C { pe::Arch::X86 } else { pe::Arch::X64 } }

/// The headers again from what C kept (the directories and flags; no sections).
fn headers_of(h: &PeHdr) -> pe::Headers {
    let mut x = pe::Headers { characteristics: h.characteristics as u16, nrva: 16, image_base: h.image_base, machine: h.machine as u16, ..pe::Headers::default() };
    for i in 0..16 { x.dirs[i] = (h.dir_rva[i], h.dir_size[i]); }
    x
}

#[no_mangle]
pub unsafe extern "C" fn pe_parse(file: *const u8, n: u32, dll: CBool, out: *mut PeHdr, err: *mut c_char, ecap: c_int) -> CBool {
    pe_parse_as(file, n, dll, out, err, ecap, ARCH)
}
/// A 32-bit (x86) image, for WoW64 on the 64-bit edition.
#[no_mangle]
pub unsafe extern "C" fn pe_parse32(file: *const u8, n: u32, dll: CBool, out: *mut PeHdr, err: *mut c_char, ecap: c_int) -> CBool {
    pe_parse_as(file, n, dll, out, err, ecap, pe::Arch::X86)
}
unsafe fn pe_parse_as(file: *const u8, n: u32, dll: CBool, out: *mut PeHdr, err: *mut c_char, ecap: c_int, arch: pe::Arch) -> CBool {
    match pe::parse(in_slice(file, n), dll != 0, arch) {
        Ok(h) => {
            if out.is_null() { return 1; }
            let mut o = PeHdr {
                image_base: h.image_base, stack_reserve: h.stack_reserve, entry: h.entry, size_image: h.size_image,
                size_headers: h.size_headers, subsystem: h.subsystem as u32, characteristics: h.characteristics as u32,
                nsections: h.sections.len() as u32, nrva: h.nrva, machine: h.machine as u32, dir_rva: [0; 16], dir_size: [0; 16],
            };
            for i in 0..16 { let (r, s) = h.dir(i); o.dir_rva[i] = r; o.dir_size[i] = s; }
            out.write(o);
            1
        }
        Err(e) => { put_cstr(err, ecap, &e); 0 }
    }
}

#[no_mangle]
pub unsafe extern "C" fn pe_load_image(file: *const u8, n: u32, dll: CBool, img: *mut u8, size: u32) {
    let f = in_slice(file, n);
    // the edition's own kind, else a 32-bit image (WoW64)
    if let Ok(h) = pe::parse(f, dll != 0, ARCH).or_else(|_| pe::parse(f, dll != 0, pe::Arch::X86)) { pe::load_image(f, &h, out_slice(img, size)); }
}

#[no_mangle]
pub unsafe extern "C" fn pe_relocate(img: *mut u8, size: u32, h: *const PeHdr, delta: i64) {
    if h.is_null() { return; }
    pe::relocate(out_slice(img, size), &headers_of(&*h), delta);
}

type DllCb = unsafe extern "C" fn(*mut c_void, *const c_char) -> usize;
type EntryCb = unsafe extern "C" fn(*mut c_void, usize, *const c_char, *const c_char, u32) -> usize;

/// A NUL-terminated copy of up to 255 bytes of a name, for C.
struct CStr256([u8; 256]);
impl CStr256 {
    fn new(s: &[u8]) -> Self { let mut b = [0u8; 256]; let n = s.len().min(255); b[..n].copy_from_slice(&s[..n]); CStr256(b) }
    fn ptr(&self) -> *const c_char { self.0.as_ptr() as *const c_char }
}

#[no_mangle]
pub unsafe extern "C" fn pe_bind_imports(img: *mut u8, size: u32, h: *const PeHdr, ctx: *mut c_void, dll: Option<DllCb>, entry: Option<EntryCb>) -> c_int {
    let (Some(dll), Some(entry)) = (dll, entry) else { return 0 };
    if h.is_null() { return 0; }
    // the callbacks may load other DLLs (other images); this one is only touched here
    pe::bind_imports(out_slice(img, size), &headers_of(&*h), arch_of(&*h),
        |name| dll(ctx, CStr256::new(name).ptr()),
        |m, dname, imp, _slot| {
            let d = CStr256::new(dname);
            match imp {
                pe::Import::Name(n) => entry(ctx, m, d.ptr(), CStr256::new(n).ptr(), 0) as u64,
                pe::Import::Ordinal(o) => entry(ctx, m, d.ptr(), core::ptr::null(), o as u32) as u64,
            }
        }) as c_int
}

#[no_mangle]
pub unsafe extern "C" fn pe_export(img: *const u8, size: u32, exp_rva: u32, exp_size: u32, name: *const c_char, ord: u32, fwd: *mut c_char, fcap: c_int) -> u32 {
    let n = if name.is_null() { None } else { Some(core::ffi::CStr::from_ptr(name).to_bytes()) };
    match pe::find_export(in_slice(img, size), (exp_rva, exp_size), n, ord) {
        Some(pe::Export::Rva(r)) => r,
        Some(pe::Export::Forward(f)) => { put_cbytes(fwd, fcap, &f); 0xFFFF_FFFF }
        None => 0,
    }
}

/// A FindResource type or name: a number below 0x10000, else a C string ("#123" is a number).
unsafe fn res_id(v: usize, wide: bool) -> pe::ResId {
    if v < 0x10000 { return pe::ResId::Num(v as u32); }
    let mut s: Vec<u16> = Vec::new();
    for i in 0..256 {
        let c = if wide { *(v as *const u16).add(i) } else { *(v as *const u8).add(i) as u16 };
        if c == 0 { break; }
        if s.try_reserve(1).is_err() { break; }
        s.push(c);
    }
    if s.first() == Some(&(b'#' as u16)) {
        let n = s[1..].iter().take_while(|&&c| (b'0' as u16..=b'9' as u16).contains(&c)).fold(0u32, |a, &c| a.wrapping_mul(10).wrapping_add((c - b'0' as u16) as u32));
        return pe::ResId::Num(n);
    }
    pe::ResId::Name(s)
}

#[no_mangle]
pub unsafe extern "C" fn pe_find_resource(img: *const u8, size: u32, res_rva: u32, kind: usize, name: usize, wide: CBool, lang: c_int) -> u32 {
    let (k, n) = (res_id(kind, wide != 0), res_id(name, wide != 0));
    pe::find_resource(in_slice(img, size), res_rva, &k, &n, lang.max(0) as u32).unwrap_or(0)
}

#[no_mangle]
pub unsafe extern "C" fn pe_resource_data(img: *const u8, size: u32, entry: u32, rva: *mut u32, len: *mut u32) -> CBool {
    match pe::resource_data(in_slice(img, size), entry) {
        Some((r, l)) => { if !rva.is_null() { *rva = r; } if !len.is_null() { *len = l; } 1 }
        None => 0,
    }
}

#[no_mangle]
pub unsafe extern "C" fn pe_tls(img: *const u8, size: u32, h: *const PeHdr, base: u64, out: *mut PeTls) -> CBool {
    if h.is_null() { return 0; }
    give(out, pe::tls(in_slice(img, size), &headers_of(&*h), base, arch_of(&*h)).map(|t| PeTls {
        callbacks: t.callbacks, data_off: t.data_off, data_len: t.data_len, zero_fill: t.zero_fill, index_off: t.index_off.unwrap_or(0xFFFF_FFFF),
    }))
}
