//! USB descriptors and reports, the parts that read what a device sends (was
//! `src/usb/hid.c`, `src/usb/audioclass.c` and the descriptor walks in `src/usb/usb.c`): the
//! HID interfaces of a configuration, HID report descriptors and the input reports they
//! describe, the USB audio class playback stream, the class and endpoints of the interface a
//! storage or hub driver uses, and mass storage's status word, capacity and model.
//!
//! A device can send anything, so every read is checked against the buffer it came in;
//! where the C code read past a descriptor it now reads 0 past the configuration. Results
//! otherwise match it exactly. The C interfaces (`hid.h`, `uac.h`, `usb.h`) are kept, and
//! nothing here needs the kernel: `make check-hid` and `make check-audio` link the host
//! build. The host controller drivers, enumeration and the input state stay in C.

use core::ffi::{c_char, c_int};
use crate::CBool;

#[inline] fn at(d: &[u8], i: usize) -> u8 { d.get(i).copied().unwrap_or(0) }
#[inline] fn le16(d: &[u8], i: usize) -> u16 { at(d, i) as u16 | (at(d, i + 1) as u16) << 8 }
/// The descriptors of a configuration, as (offset, bytes from there on): each at least 2
/// bytes long and inside the buffer; the walk stops at the first that is not.
fn descriptors(cfg: &[u8], start: usize) -> impl Iterator<Item = (usize, &[u8])> {
    let mut i = start;
    core::iter::from_fn(move || {
        if i + 2 > cfg.len() || cfg[i] < 2 || i + cfg[i] as usize > cfg.len() { return None; }
        // the rest of the configuration: the C code read past short descriptors
        let (o, p) = (i, &cfg[i..]);
        i += cfg[i] as usize;
        Some((o, p))
    })
}

// ---------------------------------------------------------------- HID

/// hid_iface_t
#[repr(C)]
#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub struct HidIface { pub num: u8, pub subcls: u8, pub proto: u8, pub ep: u8, pub interval: u8, pub maxpkt: u16, pub rlen: u16 }
#[repr(C)]
#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub struct HidMouse { pub present: CBool, pub id: c_int, pub len: c_int, pub btn_off: c_int, pub btn_bits: c_int, pub x_off: c_int, pub x_bits: c_int, pub y_off: c_int, pub y_bits: c_int, pub w_off: c_int, pub w_bits: c_int }
#[repr(C)]
#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub struct HidKeys { pub present: CBool, pub id: c_int, pub len: c_int, pub mod_off: c_int, pub key_off: c_int, pub key_bits: c_int, pub key_count: c_int, pub map_off: c_int, pub map_min: c_int, pub map_count: c_int }
/// hid_format_t
#[repr(C)]
#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub struct HidFormat { pub ids: CBool, pub mouse: HidMouse, pub keys: HidKeys }

/// The HID interfaces (alternate setting 0) of a configuration, with their interrupt IN
/// endpoints, at most `max`.
pub fn find_interfaces(cfg: &[u8], max: usize) -> alloc::vec::Vec<HidIface> {
    let mut out = alloc::vec::Vec::new();
    let mut open = false;
    let mut cur = HidIface::default();
    for (_, p) in descriptors(cfg, 0) {
        if at(p, 1) == 4 && at(p, 0) >= 9 {
            if open && cur.ep != 0 && out.len() < max { out.push(cur); }
            open = at(p, 5) == 3 && at(p, 3) == 0;
            cur = HidIface { num: at(p, 2), subcls: at(p, 6), proto: at(p, 7), ..Default::default() };
        } else if open && at(p, 1) == 0x21 && at(p, 0) >= 9 {
            if at(p, 6) == 0x22 { cur.rlen = le16(p, 7); }
        } else if open && at(p, 1) == 5 && at(p, 0) >= 7 && at(p, 2) & 0x80 != 0 && at(p, 3) & 3 == 3 && cur.ep == 0 {
            cur.ep = at(p, 2) & 0x0F;
            cur.maxpkt = le16(p, 4) & 0x7FF;
            cur.interval = at(p, 6);
        }
    }
    if open && cur.ep != 0 && out.len() < max { out.push(cur); }
    out
}
/// A bit field of a report, sign-extended if asked.
pub fn field(p: &[u8], off: i32, bits: i32, sign: bool) -> i32 {
    if bits <= 0 || bits > 32 || off < 0 { return 0; }
    let mut v: u32 = 0;
    for i in 0..bits {
        let b = off.wrapping_add(i);
        if b < 0 || (b >> 3) as usize >= p.len() { break; }
        v |= ((p[(b >> 3) as usize] >> (b & 7)) as u32 & 1) << i;
    }
    if sign && bits < 32 && v & (1 << (bits - 1)) != 0 { v |= !((1u32 << bits) - 1); }
    v as i32
}

const MAX_USAGES: usize = 16;
const MAX_IDS: usize = 16;
const MAX_STACK: usize = 4;
const APP_NONE: u8 = 0; const APP_KEYBOARD: u8 = 1; const APP_MOUSE: u8 = 2;
#[derive(Clone, Copy, Default)]
struct Globals { page: u32, rsize: i32, rcount: i32, id: i32 }
struct Parse {
    g: Globals, stack: [Globals; MAX_STACK], depth_stack: usize,
    usage: [u32; MAX_USAGES], wide: [bool; MAX_USAGES], nusage: usize,
    umin: u32, umax: u32, umin_wide: bool, umax_wide: bool, range: bool,
    ids: [i32; MAX_IDS], bits: [i32; MAX_IDS + 1], nids: usize,
}
const SPARE: usize = MAX_IDS;
impl Parse {
    /// A short usage belongs to the page in force at the main item.
    fn full(&self, u: u32, wide: bool) -> u32 { if wide { u } else { self.g.page << 16 | (u & 0xFFFF) } }
    fn field_usage(&self, f: usize) -> u32 {
        if self.nusage != 0 { let k = f.min(self.nusage - 1); return self.full(self.usage[k], self.wide[k]); }
        if self.range {
            let (lo, hi) = (self.full(self.umin, self.umin_wide), self.full(self.umax, self.umax_wide));
            let u = lo.wrapping_add(f as u32);
            return if u > hi { hi } else { u };
        }
        0
    }
    fn clear_locals(&mut self) { self.nusage = 0; self.range = false; self.umin = 0; self.umax = 0; }
    /// Where the next field of this report ID starts (a scratch slot past 16 IDs).
    fn bit_pos(&mut self, id: i32) -> usize {
        if let Some(i) = (0..self.nids).find(|&i| self.ids[i] == id) { return i; }
        if self.nids >= MAX_IDS { self.bits[SPARE] = 0; return SPARE; }
        self.ids[self.nids] = id; self.bits[self.nids] = 0;
        self.nids += 1;
        self.nids - 1
    }
}
/// Read a report descriptor: where the mouse's axes, buttons and wheel are, and the
/// keyboard's modifiers and keys.
pub fn parse_format(p: &[u8]) -> HidFormat {
    let mut s = Parse { g: Globals::default(), stack: [Globals::default(); MAX_STACK], depth_stack: 0, usage: [0; MAX_USAGES], wide: [false; MAX_USAGES], nusage: 0,
        umin: 0, umax: 0, umin_wide: false, umax_wide: false, range: false, ids: [0; MAX_IDS], bits: [0; MAX_IDS + 1], nids: 0 };
    let mut f = HidFormat::default();
    f.keys.mod_off = -1;
    let (mut depth, mut app) = (0i32, APP_NONE);
    let (mut x_id, mut y_id, mut btn_id, mut w_id, mut key_id) = (-1i32, -1i32, -1i32, -1i32, -1i32);
    let mut absolute = false;
    let n = p.len();
    let mut i = 0usize;
    while i < n {
        let b = p[i];
        if b == 0xFE {                                   // long item: skip it
            if i + 3 > n { break; }
            i += 3 + p[i + 1] as usize;
            continue;
        }
        let sz = if b & 3 == 3 { 4 } else { (b & 3) as usize };
        if i + 1 + sz > n { break; }
        let val = (0..sz).fold(0u32, |v, k| v | (p[i + 1 + k] as u32) << (8 * k));
        i += 1 + sz;
        match b & 0xFC {
            // global items
            0x04 => s.g.page = val & 0xFFFF,
            0x74 => s.g.rsize = val as i32,
            0x94 => s.g.rcount = val as i32,
            0x84 => { s.g.id = val as i32; f.ids = 1; }
            0xA4 => { if s.depth_stack < MAX_STACK { s.stack[s.depth_stack] = s.g; s.depth_stack += 1; } }
            0xB4 => { if s.depth_stack > 0 { s.depth_stack -= 1; s.g = s.stack[s.depth_stack]; } }
            // local items
            0x08 => { if s.nusage < MAX_USAGES { s.usage[s.nusage] = val; s.wide[s.nusage] = sz == 4; s.nusage += 1; } }
            0x18 => { s.umin = val; s.umin_wide = sz == 4; s.range = true; }
            0x28 => { s.umax = val; s.umax_wide = sz == 4; s.range = true; }
            // main items
            0xA0 => {                                    // Collection
                if depth == 0 && val == 1 {              // a top-level application
                    let u = if s.nusage != 0 { s.full(s.usage[s.nusage - 1], s.wide[s.nusage - 1]) } else { 0 };
                    app = if u == 0x10006 || u == 0x10007 { APP_KEYBOARD } else if u == 0x10002 || u == 0x10001 { APP_MOUSE } else { APP_NONE };
                }
                depth += 1;
                s.clear_locals();
            }
            0xC0 => {                                    // End Collection
                if depth > 0 { depth -= 1; }
                if depth == 0 { app = APP_NONE; }
                s.clear_locals();
            }
            0x80 => {                                    // Input
                let pos = s.bit_pos(s.g.id);
                let (size, count, id) = (s.g.rsize, s.g.rcount, s.g.id);
                let (constant, variable, relative) = (val & 1 != 0, val & 2 != 0, val & 4 != 0);
                if size <= 0 || count <= 0 || size > 32 || count > 4096 { s.clear_locals(); continue; }
                if !constant && app == APP_MOUSE {
                    for k in 0..count.min(64) {
                        let u = s.field_usage(k as usize);
                        let at_ = s.bits[pos].wrapping_add(k * size);
                        if u == 0x10030 || u == 0x10031 {
                            if !relative { absolute = true; }
                            else if u == 0x10030 && f.mouse.x_bits == 0 { f.mouse.x_off = at_; f.mouse.x_bits = size; x_id = id; }
                            else if u == 0x10031 && f.mouse.y_bits == 0 { f.mouse.y_off = at_; f.mouse.y_bits = size; y_id = id; }
                        } else if u == 0x10038 && relative && f.mouse.w_bits == 0 {
                            f.mouse.w_off = at_; f.mouse.w_bits = size; w_id = id;
                        } else if u >> 16 == 0x09 && variable && size == 1 {
                            if f.mouse.btn_bits == 0 { f.mouse.btn_off = at_; f.mouse.btn_bits = 1; btn_id = id; }
                            else if id == btn_id && at_ == f.mouse.btn_off.wrapping_add(f.mouse.btn_bits) { f.mouse.btn_bits += 1; }
                        }
                    }
                } else if !constant && app == APP_KEYBOARD && s.field_usage(0) >> 16 == 0x07 && (key_id < 0 || key_id == id) {
                    let first = (s.field_usage(0) & 0xFFFF) as i32;
                    if variable && size == 1 && first == 0xE0 && count == 8 && f.keys.mod_off < 0 {
                        f.keys.mod_off = s.bits[pos]; key_id = id;
                    } else if variable && size == 1 && s.range && s.nusage == 0 && f.keys.map_count == 0 {
                        let span = ((s.umax & 0xFFFF) as i32 - (s.umin & 0xFFFF) as i32) + 1;
                        f.keys.map_off = s.bits[pos]; f.keys.map_min = first;
                        f.keys.map_count = if count < span { count } else { span };
                        key_id = id;
                    } else if !variable && f.keys.key_count == 0 {
                        f.keys.key_off = s.bits[pos]; f.keys.key_bits = size;
                        f.keys.key_count = count.min(32);
                        key_id = id;
                    }
                }
                s.bits[pos] = s.bits[pos].wrapping_add(size * count);
                s.clear_locals();
            }
            0x90 | 0xB0 => s.clear_locals(),             // Output, Feature
            _ => {}
        }
    }
    f.mouse.present = (f.mouse.x_bits != 0 && f.mouse.y_bits != 0 && x_id == y_id && !absolute) as CBool;
    f.mouse.id = if x_id < 0 { 0 } else { x_id };
    if btn_id != x_id { f.mouse.btn_bits = 0; }
    if w_id != x_id { f.mouse.w_bits = 0; }
    f.keys.present = (f.keys.key_count > 0 || f.keys.map_count > 0) as CBool;
    f.keys.id = if key_id < 0 { 0 } else { key_id };
    let mp = s.bit_pos(f.mouse.id);
    f.mouse.len = s.bits[mp].wrapping_add(7) / 8;
    let kp = s.bit_pos(f.keys.id);
    f.keys.len = s.bits[kp].wrapping_add(7) / 8;
    f
}
pub const HID_REPORT_NONE: i32 = 0;
pub const HID_REPORT_KEYBOARD: i32 = 1;
pub const HID_REPORT_MOUSE: i32 = 2;
/// Which interface's format a report is in (see hid.h).
pub fn report_kind(f: &HidFormat, boot: bool, kind: i32, p: &[u8]) -> i32 {
    let n = p.len();
    if n < 1 { return HID_REPORT_NONE; }
    let (mut id, mut len) = (0i32, n as i32);
    if !boot && f.ids != 0 {
        if n < 2 { return HID_REPORT_NONE; }
        id = at(p, 0) as i32;
        len = n as i32 - 1;
    }
    if kind == HID_REPORT_KEYBOARD {
        if boot { return if n == 8 || (n == 9 && at(p, 0) != 0) { HID_REPORT_KEYBOARD } else { HID_REPORT_NONE }; }
        if f.keys.present == 0 { return HID_REPORT_NONE; }
        if f.ids != 0 && (id != f.keys.id || (f.keys.len != 0 && len != f.keys.len)) { return HID_REPORT_NONE; }
        return if len >= 8 { HID_REPORT_KEYBOARD } else { HID_REPORT_NONE };   // at least the boot layout's eight bytes
    }
    if boot { return if n == 3 || n == 4 { HID_REPORT_MOUSE } else { HID_REPORT_NONE }; }
    if f.mouse.present == 0 { return HID_REPORT_NONE; }
    if f.ids != 0 && (id != f.mouse.id || (f.mouse.len != 0 && len != f.mouse.len)) { return HID_REPORT_NONE; }
    if len >= 3 { HID_REPORT_MOUSE } else { HID_REPORT_NONE }
}
/// (dx, dy, buttons, wheel), HID's way up (Y down, wheel away from the user).
pub fn decode_mouse(f: &HidFormat, p: &[u8]) -> Option<(i32, i32, i32, i32)> {
    let m = &f.mouse;
    let bits = (p.len() as i32).wrapping_mul(8);
    if m.present == 0 || bits < m.x_off.wrapping_add(m.x_bits) || bits < m.y_off.wrapping_add(m.y_bits) { return None; }
    Some((field(p, m.x_off, m.x_bits, true), field(p, m.y_off, m.y_bits, true),
          if m.btn_bits != 0 { field(p, m.btn_off, m.btn_bits, false) } else { 0 },
          if m.w_bits != 0 { field(p, m.w_off, m.w_bits, true) } else { 0 }))
}
fn add_key(out: &mut [u8; 8], nkeys: &mut usize, u: i32) {
    if (0xE0..=0xE7).contains(&u) { out[0] |= 1 << (u - 0xE0); return; }
    if !(4..=0xFF).contains(&u) { return; }              // 1..3 are error codes
    if out[2..2 + *nkeys].contains(&(u as u8)) { return; }
    if *nkeys < 6 { out[2 + *nkeys] = u as u8; *nkeys += 1; }
}
/// The keys held down, in the boot keyboard layout; false on ErrorRollOver or no keyboard.
pub fn decode_keys(f: &HidFormat, p: &[u8]) -> (bool, [u8; 8]) {
    let mut out = [0u8; 8];
    let k = &f.keys;
    if k.present == 0 { return (false, out); }
    let mut nkeys = 0;
    if k.mod_off >= 0 { out[0] = field(p, k.mod_off, 8, false) as u8; }
    for i in 0..k.key_count {
        let u = field(p, k.key_off.wrapping_add(i.wrapping_mul(k.key_bits)), k.key_bits, false);
        if u == 1 { return (false, out); }               // ErrorRollOver: too many keys
        add_key(&mut out, &mut nkeys, u);
    }
    for i in 0..k.map_count { if field(p, k.map_off.wrapping_add(i), 1, false) != 0 { add_key(&mut out, &mut nkeys, k.map_min.wrapping_add(i)); } }
    (true, out)
}

// ---------------------------------------------------------------- USB audio class

/// uac_fmt_t
#[repr(C)]
#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub struct UacFmt {
    pub ac: c_int, pub stream: c_int, pub alt: c_int, pub ep: c_int, pub maxpkt: c_int, pub interval: c_int,
    pub rate: c_int, pub channels: c_int, pub frame_bytes: c_int, pub clock: c_int, pub link: c_int,
    pub class2: CBool, pub assumed: CBool,
    pub bits: c_int, pub pcm8: CBool,
    pub version: c_int, pub vfrom: c_int,
    pub clock_sel: c_int, pub clock_npins: c_int, pub clock_src: [c_int; 8],
}
#[inline] fn le24(d: &[u8], i: usize) -> i32 { at(d, i) as i32 | (at(d, i + 1) as i32) << 8 | (at(d, i + 2) as i32) << 16 }
#[inline] fn le32(d: &[u8], i: usize) -> u32 { le16(d, i) as u32 | (le16(d, i + 2) as u32) << 16 }

/// How the audio class version was decided (uac.h's UAC_FROM_*).
pub const UAC_FROM_PROTOCOL: i32 = 1;
pub const UAC_FROM_HEADER: i32 = 2;
pub const UAC_FROM_SHAPE: i32 = 3;
/// The USB Audio class a configuration speaks, and the evidence for it. Linux
/// takes it from each AudioStreaming interface's `bInterfaceProtocol` (0x00 class
/// 1, 0x20 class 2, 0x30 class 3) and assumes class 1 for a protocol it does not
/// know. The AudioControl header's `bcdADC` (0x0100/0x0200/0x0300) and the shape
/// of the class-specific streaming descriptors are cross-checks for firmware that
/// reports the wrong protocol: a device that claims class 1 but has a class 2
/// header and class 2 descriptors is treated as class 2. Returns
/// `(version, UAC_FROM_*)`; version 0 when the configuration has no audio
/// interface.
pub fn uac_version_of(cfg: &[u8]) -> (i32, i32) {
    let (mut proto, mut ac_proto) = (None, None);
    let (mut hdr, mut have_audio) = (0i32, false);
    // Track the AS_GENERAL and format lengths apart, so a class 2 format
    // descriptor that a device padded past six bytes cannot be mistaken for a
    // class 1 one when the 16-byte AS_GENERAL already proved the class.
    let (mut asg1, mut asg2) = (false, false);
    let (mut fmt1, mut fmt2) = (false, false);
    let (mut ac, mut as_iface) = (false, false);
    for (_, p) in descriptors(cfg, 0) {
        if at(p, 1) == 4 && at(p, 0) >= 9 {
            let sub = at(p, 6);
            ac = at(p, 5) == 1 && sub == 1;
            as_iface = at(p, 5) == 1 && sub == 2;
            if ac || as_iface {
                have_audio = true;
                let q = at(p, 7);
                if ac {
                    // the control interface's protocol is only a fallback
                    if ac_proto.is_none() || q == 0x20 || q == 0x30 { ac_proto = Some(q); }
                } else {
                    // Linux reads this per alternate setting; a definite class 2/3
                    // protocol wins over a class 1 one seen on another setting.
                    if proto.is_none() || q == 0x20 || q == 0x30 { proto = Some(q); }
                }
            }
            continue;
        }
        if !ac && !as_iface { continue; }
        if at(p, 1) != 0x24 { continue; }
        if ac && at(p, 2) == 1 && at(p, 0) >= 5 && hdr == 0 {
            hdr = match le16(p, 3) { 0x0100 => 1, 0x0200 => 2, 0x0300 => 3, _ => 0 };
        } else if as_iface && at(p, 2) == 1 {                      // AS_GENERAL
            if at(p, 0) >= 16 { asg2 = true; }                      // class 2/3 layout
            else if at(p, 0) >= 7 { asg1 = true; }                  // class 1 layout
        } else if as_iface && at(p, 2) == 2 {                       // format type I
            if at(p, 0) == 6 { fmt2 = true; }                       // class 2 (a longer one is padded)
            else if at(p, 0) >= 8 { fmt1 = true; }                  // class 1, never shorter
        }
    }
    if !have_audio { return (0, 0); }
    // A 16-byte AS_GENERAL is structural proof of class 2/3; so is a format type I
    // descriptor of exactly six bytes, which class 1 never is (its shortest is
    // eight, plus a rate). A class 2 one padded past that can only look like class 1.
    let shape2 = asg2 || (fmt2 && !fmt1);
    let shape1 = asg1 || (fmt1 && !asg2 && !fmt2);
    let ver = |q: u8| match q { 0x00 => 1, 0x20 => 2, 0x30 => 3, _ => 0 };
    let pv = proto.map(ver).unwrap_or(0);
    if pv == 2 || pv == 3 { return (pv, UAC_FROM_PROTOCOL); }
    if pv == 1 {
        // Some class 2 firmware leaves the streaming protocol at 0x00. A class 2
        // header or a class 2 descriptor layout is structural proof, so it wins.
        if hdr == 3 { return (3, UAC_FROM_HEADER); }
        if hdr == 2 && shape2 && !shape1 { return (2, UAC_FROM_HEADER); }
        if shape2 && !shape1 { return (2, UAC_FROM_SHAPE); }
        return (1, UAC_FROM_PROTOCOL);
    }
    if hdr != 0 { return (hdr, UAC_FROM_HEADER); }
    if shape2 && !shape1 { return (2, UAC_FROM_SHAPE); }
    if shape1 { return (1, UAC_FROM_SHAPE); }
    let av = ac_proto.map(ver).unwrap_or(0);   // the control interface is the last resort
    if av != 0 { return (av, UAC_FROM_PROTOCOL); }
    (1, UAC_FROM_SHAPE)                    // Linux assumes class 1 for an unknown protocol
}
/// The class of one streaming interface. Its own `bInterfaceProtocol` decides; a
/// class 1 protocol is corrected by the interface's own class-specific descriptors
/// and the configuration-level detector, so a device that exposes both classes
/// keeps each interface's own class and a class 2 stream whose protocol byte is
/// wrong is still read as class 2.
fn stream_version(cfg: &[u8], start: usize, cfg_ver: i32, cfg_vfrom: i32) -> (i32, i32) {
    let q = at(&cfg[start..], 7);
    if q == 0x20 { return (2, UAC_FROM_PROTOCOL); }
    if q == 0x30 { return (3, UAC_FROM_PROTOCOL); }
    // The interface's own descriptors are the strongest evidence when its
    // protocol is missing or wrong: a class 2 AS_GENERAL is 16 bytes (class 1 is
    // 7), and a class 2 format type I is 6 (class 1 is 8 or more).
    let (mut asg1, mut asg2, mut fmt1, mut fmt2) = (false, false, false, false);
    for (i, p) in descriptors(cfg, start) {
        if at(p, 1) == 4 && i != start { break; }
        if at(p, 1) != 0x24 { continue; }
        if at(p, 2) == 1 {
            if at(p, 0) >= 16 { asg2 = true; } else if at(p, 0) >= 7 { asg1 = true; }
        } else if at(p, 2) == 2 {
            if at(p, 0) == 6 { fmt2 = true; } else if at(p, 0) >= 8 { fmt1 = true; }
        }
    }
    let shape2 = asg2 || (fmt2 && !fmt1);
    let shape1 = asg1 || (fmt1 && !asg2 && !fmt2);
    // Prefer the configuration-level evidence when it agrees with the interface
    // and did not come from another interface's protocol; otherwise the
    // interface's own shape is the correction.
    if shape2 {
        if cfg_ver >= 2 && cfg_vfrom != UAC_FROM_PROTOCOL { return (cfg_ver, cfg_vfrom); }
        if cfg_ver == 3 { return (3, UAC_FROM_PROTOCOL); }
        return (2, UAC_FROM_SHAPE);
    }
    if shape1 {
        if cfg_ver == 1 && cfg_vfrom != 0 { return (1, cfg_vfrom); }
        return (1, if q == 0x00 { UAC_FROM_PROTOCOL } else { UAC_FROM_SHAPE });
    }
    if q == 0x00 {
        if cfg_ver == 2 && cfg_vfrom != UAC_FROM_PROTOCOL { return (cfg_ver, cfg_vfrom); }
        return (1, UAC_FROM_PROTOCOL);
    }
    if cfg_ver != 0 { return (cfg_ver, cfg_vfrom); }
    (1, UAC_FROM_PROTOCOL)
}
/// The listed rate nearest to `want` (on a tie the higher one), so a device without the
/// rate asked for plays the closest it has.
fn uac_rate(cfg: &[u8], freqs: usize, n: usize, want: i32) -> i32 {
    let mut best = 0;
    for k in 0..n {
        let r = le24(cfg, freqs + k * 3);
        if r <= 0 { continue; }
        let (d, bd) = ((r - want).abs(), (best - want).abs());
        if best == 0 || d < bd || (d == bd && r > best) { best = r; }
    }
    best
}
fn iso_out_ep(p: &[u8], o: &mut UacFmt) {
    let a = at(p, 2);
    /* wMaxPacketSize: bits 10:0 are the packet size, bits 12:11 the high-bandwidth
     * multiplier. Only the size is the endpoint's packet size; the rest is not data. */
    if at(p, 3) & 3 == 1 && a & 0x80 == 0 && o.ep == 0 { o.ep = (a & 0x0F) as c_int; o.maxpkt = (le16(p, 4) & 0x7FF) as c_int; o.interval = at(p, 6) as c_int; }
}
/// The channel count of the input terminal a stream links to: class 1 puts
/// `bNrChannels` at 7, class 2/3 at 8. Linux uses it when the format descriptor
/// (class 1) or AS_GENERAL (class 2) does not give a usable count.
fn uac_terminal_channels(cfg: &[u8], link: c_int, ver: i32) -> c_int {
    if link <= 0 { return 0; }
    let mut ac = false;
    for (_, p) in descriptors(cfg, 0) {
        if at(p, 1) == 4 && at(p, 0) >= 9 { ac = at(p, 5) == 1 && at(p, 6) == 1; continue; }
        if !ac || at(p, 1) != 0x24 || at(p, 2) != 2 || at(p, 3) as c_int != link { continue; }
        if ver >= 2 { if at(p, 0) >= 17 { return at(p, 8) as c_int; } }
        else if at(p, 0) >= 12 { return at(p, 7) as c_int; }
    }
    0
}
/// One alternate setting: its endpoint and its format. A class 1 format type I descriptor
/// carries the channels, the subframe size, the resolution and the rates (a list, or a
/// continuous range when the count is 0); the class 2 one is 6 bytes (subslot size and
/// resolution) and the channels are in the 16-byte class 2 AS_GENERAL. `want` picks the
/// rate of a class 1 stream; `ver` is the detected class, so a class 2 stream always
/// leaves the rate to its clock.
fn alt_format(cfg: &[u8], start: usize, o: &mut UacFmt, want: i32, ver: i32, vfrom: i32) -> bool {
    let (mut freqs, mut nfreq, mut ft, mut ch, mut sub, mut bits, mut have) = (None, 0usize, 0, 0, 0, 0, false);
    let (mut range, mut ch2, mut pcm8, mut pcm) = (None, 0, false, true);
    let (mut as_ftype, mut as_ftype_seen) = (0u8, false);
    let is2 = ver >= 2;                                  // the detected class decides the rate path
    o.ep = 0; o.link = 0; o.version = ver; o.vfrom = vfrom; o.class2 = 0; o.assumed = 0;
    o.clock = 0; o.clock_sel = 0; o.clock_npins = 0;
    for (i, p) in descriptors(cfg, start) {
        if at(p, 1) == 4 && i != start { break; }            // the next interface
        if at(p, 1) == 0x24 && at(p, 2) == 1 && at(p, 0) >= 4 && o.link == 0 {
            o.link = at(p, 3) as c_int;
            /* class 2's AS_GENERAL is 16 bytes: bTerminalLink 3, bmControls 4,
             * bFormatType 5, bmFormats 6-9, bNrChannels 10, bmChannelConfig 11-14,
             * iChannelNames 15. bmFormats bit 0 is PCM, bit 1 PCM8. */
            if at(p, 0) >= 16 {
                let bm = le32(p, 6);
                as_ftype = at(p, 5); as_ftype_seen = true;
                ch2 = at(p, 10) as i32;
                pcm8 = (bm & 0x3) == 2;
                /* bmFormats bit 0 is PCM, bit 1 PCM8. A stream that advertises
                 * only float/ALAW/MULAW (neither bit, bmFormats non-zero) is not
                 * something the mixer can play. */
                pcm = bm == 0 || (bm & 0x3) != 0;
            } else if !is2 && at(p, 0) >= 7 && at(p, 0) < 16 {   // class 1 wFormatTag: 1 PCM, 2 PCM8
                let tag = le16(p, 5);
                pcm8 = tag == 2;
                pcm = tag == 0 || tag == 1 || tag == 2;
            }
        }
        else if at(p, 1) == 0x24 && at(p, 2) == 2 {
            if is2 {                                     // class 2/3 format type I (Linux accepts >= 6)
                if at(p, 0) >= 6 { ft = at(p, 3); sub = at(p, 4) as i32; bits = at(p, 5) as i32; have = true; }
            } else if at(p, 0) >= 8 {                    // class 1 format type I
                ft = at(p, 3); ch = at(p, 4) as i32; sub = at(p, 5) as i32; bits = at(p, 6) as i32;
                if at(p, 7) != 0 {
                    nfreq = at(p, 7) as usize;
                    if at(p, 0) as usize >= 8 + nfreq * 3 && i + 8 + nfreq * 3 <= cfg.len() { freqs = Some(i + 8); }
                } else if at(p, 0) >= 14 { range = Some((le24(p, 8), le24(p, 11))); }
                have = true;
            }
        } else if at(p, 1) == 5 && at(p, 0) >= 7 { iso_out_ep(p, o); }
    }
    if !is2 {
        let t = uac_terminal_channels(cfg, o.link, ver);     // Linux prefers the linked terminal
        if t > 0 { ch = t; }
    } else if ch == 0 {
        ch = ch2;
        if ch == 0 { ch = uac_terminal_channels(cfg, o.link, ver); }
    }
    if bits == 0 && sub > 0 { bits = sub * 8; }             // bBitResolution omitted: full container
    /* Both classes transport a subslot in one to four bytes, so a wider one means
     * the descriptor was read as the wrong class. A class 1 format descriptor read
     * as class 2 has bits = bSubframeSize (1..4), which the >= 8 check rejects. */
    if o.ep == 0 || !have || ft != 1 || ch < 1 || ch > 8 || sub < 1 || sub > 4 ||
       bits < 8 || bits > 32 || bits > sub * 8 { return false; }
    if !pcm { return false; }                            // float/ALAW/MULAW: not playable as PCM
    if is2 && as_ftype_seen && as_ftype != 1 { return false; }   // only format type I
    o.channels = ch; o.frame_bytes = sub; o.bits = bits; o.pcm8 = pcm8 as CBool; o.rate = 0;
    if !is2 {
        if let Some(fq) = freqs { o.rate = uac_rate(cfg, fq, nfreq, want); return o.rate != 0; }   // class 1 lists its rates
        if let Some((lo, hi)) = range {
            if lo > 0 && hi >= lo { o.rate = want.clamp(lo, hi); return true; }               // class 1 range
        }
        return false;                                    // class 1 with no rate we can set
    }
    o.class2 = 1;                                        // class 2: the clock sets it
    true
}
/// A stream that did not parse as the class its interface advertises is tried as
/// the other one; that reading is kept only when it looks like something the mixer
/// can play, so a wrong interpretation of padded descriptors is not taken for a
/// working stream.
fn playable(f: &UacFmt) -> bool {
    (1..=8).contains(&f.channels) && (1..=4).contains(&f.frame_bytes)
        && f.bits >= 8 && f.bits <= 32
        && (f.class2 != 0 || (f.rate >= 8000 && f.rate <= 192000))
}
/// How well an alternate setting fits what the mixer can play and what was asked for:
/// the modern class 2 protocol first, then stereo, the sample size and the rate.
fn uac_score(f: &UacFmt, want_rate: i32, want_bits: i32) -> i32 {
    let mut s = 0;
    /* A device that exposes both a class 1 and a class 2 stream should use the
     * class 2 one: its bit depth or rate may fit the asked format less closely,
     * so this has to outweigh every other term. Only a stream the mixer can
     * actually play gets the preference. */
    if f.class2 != 0 {
        if (1..=8).contains(&f.channels) && (1..=4).contains(&f.frame_bytes) { s += 100000; }
    }
    if f.channels == 2 { s += 10000; }
    else if f.channels > 2 && f.channels <= 8 { s += 2000; }   /* stereo goes in the first two channels */
    if (1..=4).contains(&f.frame_bytes) { s += 5000; }
    let have_bits = if f.frame_bytes >= 3 { 24.min(f.bits.max(17)) } else { f.frame_bytes * 8 };
    s -= (have_bits - want_bits).abs() * 20;
    if f.class2 == 0 {
        s -= ((f.rate - want_rate).abs() / 100).min(400);
        if f.rate < 8000 || f.rate > 96000 { s -= 20000; }   /* outside what the mixer plays */
    }
    s
}
/// A streaming interface with an isochronous OUT endpoint but no readable format: assumed
/// stereo 16-bit at `want` (a class 2 stream leaves the rate to its clock).
fn alt_loose(cfg: &[u8], start: usize, o: &mut UacFmt, want: i32, ver: i32, vfrom: i32) -> bool {
    o.ep = 0; o.link = 0; o.version = ver; o.vfrom = vfrom; o.assumed = 0;
    o.clock = 0; o.clock_sel = 0; o.clock_npins = 0;
    let is2 = ver >= 2;
    let mut pcm = true;
    for (i, p) in descriptors(cfg, start) {
        if at(p, 1) == 4 && i != start { break; }
        if at(p, 1) == 0x24 && at(p, 2) == 1 && at(p, 0) >= 4 && o.link == 0 {
            o.link = at(p, 3) as c_int;
            if is2 && at(p, 0) >= 16 {
                let bm = le32(p, 6);
                if at(p, 5) != 1 || !(bm == 0 || (bm & 0x3) != 0) { pcm = false; }
            } else if !is2 && at(p, 0) >= 7 && at(p, 0) < 16 {
                let tag = le16(p, 5);
                if tag != 0 && tag != 1 && tag != 2 { pcm = false; }
            }
        } else if at(p, 1) == 5 && at(p, 0) >= 7 { iso_out_ep(p, o); }
    }
    if o.ep == 0 || !pcm { return false; }
    o.channels = 2; o.frame_bytes = 2; o.assumed = 1;
    o.class2 = is2 as CBool;
    o.rate = if is2 { 0 } else { want.clamp(8000, 96000) };
    true
}
/// The clock source a class 2 stream takes its rate from. A playback stream links to a
/// USB streaming input terminal (bCSourceID at 7), a capture one to an output terminal
/// (at 8); that clock can be a selector or a multiplier in front of the source, which is
/// followed to the clock source whose sampling frequency control sets the rate. Only the
/// audio control interface's descriptors are read: the streaming interfaces reuse the
/// subtype numbers for their own descriptors.
#[derive(Clone, Copy, Default)]
struct ClkEnt { sub: u8, id: u8, nsrc: u8, src: [u8; 8] }
fn resolve_clock(ents: &[ClkEnt], mut id: c_int) -> c_int {
    for _ in 0..8 {
        let e = match ents.iter().find(|e| e.id as c_int == id) { Some(e) => *e, None => return 0 };
        if e.sub == 10 { return id; }
        if e.nsrc == 0 || e.src[0] == 0 { return 0; }
        id = e.src[0] as c_int;
    }
    0
}
fn clock_of(cfg: &[u8], link: c_int, o: &mut UacFmt) {
    let (mut clock, mut term, mut first) = (0, 0, 0);
    let mut ac = false;
    let mut ents: alloc::vec::Vec<ClkEnt> = alloc::vec::Vec::new();
    for (_, p) in descriptors(cfg, 0) {
        if at(p, 1) == 4 && at(p, 0) >= 9 { ac = at(p, 5) == 1 && at(p, 6) == 1; continue; }
        if !ac || at(p, 1) != 0x24 || at(p, 0) < 4 { continue; }
        let id = at(p, 3);
        match at(p, 2) {
            10 => {
                if clock == 0 { clock = id as c_int; }
                ents.push(ClkEnt { sub: 10, id, ..Default::default() });
            }
            11 if at(p, 0) >= 6 => {                                           // clock selector
                let n = (at(p, 4) as usize).min(8);
                let mut src = [0u8; 8];
                for k in 0..n { src[k] = at(p, 5 + k); }
                ents.push(ClkEnt { sub: 11, id, nsrc: n as u8, src });
            }
            12 if at(p, 0) >= 5 => {                                           // clock multiplier
                let mut src = [0u8; 8]; src[0] = at(p, 4);
                ents.push(ClkEnt { sub: 12, id, nsrc: 1, src });
            }
            13 if at(p, 0) >= 8 => {                                           // sample-rate converter
                let mut src = [0u8; 8]; src[0] = at(p, 7);
                ents.push(ClkEnt { sub: 13, id, nsrc: 1, src });
            }
            2 if at(p, 0) >= 17 => {                                           // input terminal
                if link != 0 && id as c_int == link && term == 0 { term = at(p, 7) as c_int; }
            }
            3 if at(p, 0) >= 12 => {                                           // output terminal
                if first == 0 { first = at(p, 8) as c_int; }
                if link != 0 && id as c_int == link && term == 0 { term = at(p, 8) as c_int; }
            }
            _ => {}
        }
    }
    o.clock = 0; o.clock_sel = 0; o.clock_npins = 0;
    let mut id = if term != 0 { term } else if first != 0 { first } else { clock };
    for _ in 0..8 {                                                            // selector/multiplier -> source
        let e = match ents.iter().find(|e| e.id as c_int == id) { Some(e) => *e, None => break };
        if e.sub == 10 { o.clock = id; return; }
        if e.sub == 11 && o.clock_sel == 0 {
            o.clock_sel = e.id as c_int;
            o.clock_npins = e.nsrc as c_int;
            for k in 0..e.nsrc as usize {
                o.clock_src[k] = resolve_clock(&ents, e.src[k] as c_int);
            }
        }
        if e.nsrc == 0 || e.src[0] == 0 { break; }
        id = e.src[0] as c_int;
    }
    o.clock = 0;                                                               // did not reach a clock source
}

/// uac_fu_t: a Feature Unit control the host may program on the playback path.
/// `channel` is the control's channel number in the requests: 0 is the unit's
/// master control, 1.. are the individual channels.
#[repr(C)]
#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub struct UacFu {
    pub unit: c_int, pub channel: c_int, pub mute: CBool, pub volume: CBool,
}
/// One entity of the audio control interface, for walking the playback topology.
#[derive(Clone, Copy, Default)]
struct UacEnt { id: u8, sub: u8, ttype: u16, nsrc: u8, src: [u8; 16], off: usize }
/// Read one class-specific audio control descriptor as an entity. Terminals have no
/// sources; a unit's inputs are the IDs it takes its signal from.
fn uac_entity(i: usize, p: &[u8], class2: bool) -> Option<UacEnt> {
    let sub = at(p, 2);
    let mut e = UacEnt { id: at(p, 3), sub, off: i, ..Default::default() };
    match sub {
        2 => {}                                                        // input terminal (the stream)
        3 => { e.ttype = le16(p, 4); e.src[0] = at(p, 7); e.nsrc = 1; } // output terminal -> its source
        4 | 5 => {                                                     // mixer, selector
            let n = at(p, 4) as usize;
            if p.len() < 5 + n { return None; }
            e.nsrc = n.min(16) as u8;
            for k in 0..e.nsrc as usize { e.src[k] = at(p, 5 + k); }
        }
        6 => { e.src[0] = at(p, 4); e.nsrc = 1; }                      // feature unit
        7 if class2 => { e.src[0] = at(p, 6); e.nsrc = 1; }            // effect unit
        7 | 8 | 9 => {                                                 // processing, extension
            let n = at(p, 6) as usize;
            if p.len() < 7 + n { return None; }
            e.nsrc = n.min(16) as u8;
            for k in 0..e.nsrc as usize { e.src[k] = at(p, 7 + k); }
        }
        _ => return None,                                              // clocks, headers, formats
    }
    Some(e)
}
/// The mute and volume controls of one feature unit. Class 1 has a byte per control
/// (bit 0 mute, bit 1 volume); class 2 has 4-byte bit pairs (bit 1 mute writable,
/// bit 3 volume writable). Only controls the host may program are returned.
fn uac_fu_controls(cfg: &[u8], e: &UacEnt, class2: bool, out: &mut alloc::vec::Vec<UacFu>) {
    let p = &cfg[e.off..];
    let blen = at(p, 0) as usize;
    if blen < 7 || blen > p.len() { return; }
    if class2 {
        let entries = (blen - 6) / 4;
        for c in 0..entries {
            let o = 5 + c * 4;
            if o + 4 > blen { break; }
            let bits = at(p, o) as u32 | (at(p, o + 1) as u32) << 8 |
                       (at(p, o + 2) as u32) << 16 | (at(p, o + 3) as u32) << 24;
            let (mute, volume) = ((bits >> 1) & 1 != 0, (bits >> 3) & 1 != 0);
            if mute || volume {
                out.push(UacFu { unit: e.id as c_int, channel: c as c_int, mute: mute as CBool, volume: volume as CBool });
            }
        }
    } else {
        let csize = at(p, 5) as usize;
        if csize == 0 { return; }
        let entries = (blen - 7) / csize;
        for c in 0..entries {
            let o = 6 + c * csize;
            if o + csize > blen { break; }
            let bits = at(p, o);
            let (mute, volume) = (bits & 1 != 0, bits & 2 != 0);
            if mute || volume {
                out.push(UacFu { unit: e.id as c_int, channel: c as c_int, mute: mute as CBool, volume: volume as CBool });
            }
        }
    }
}
/// The feature units on the playback path (see uac.h): walk back from every output
/// terminal that is not a USB streaming (capture) terminal, through mixers, selectors,
/// processing and extension units, to the terminals. A feature unit controls that no
/// host can write is skipped. If the walk finds none, every feature unit is returned.
fn uac_feature_units_of(cfg: &[u8], link: c_int, class2: bool, max: usize) -> alloc::vec::Vec<UacFu> {
    let mut ents: alloc::vec::Vec<UacEnt> = alloc::vec::Vec::new();
    let mut ac = false;
    for (i, p) in descriptors(cfg, 0) {
        if at(p, 1) == 4 && at(p, 0) >= 9 { ac = at(p, 5) == 1 && at(p, 6) == 1; continue; }
        if ac && at(p, 1) == 0x24 {
            if let Some(e) = uac_entity(i, p, class2) { if ents.len() < 64 { ents.push(e); } }
        }
    }
    let mut inc = [false; 64];
    let mut any = false;
    for e in ents.iter() {
        if e.sub != 3 || e.nsrc == 0 { continue; }
        if e.ttype == 0x0101 && link != 0 && e.id as c_int != link { continue; }   // capture sink
        let mut seen = [false; 256];
        let mut stack: alloc::vec::Vec<u8> = alloc::vec::Vec::new();
        stack.push(e.src[0]);
        while let Some(id) = stack.pop() {
            if id == 0 || seen[id as usize] { continue; }
            seen[id as usize] = true;
            if let Some(ci) = ents.iter().position(|x| x.id == id) {
                if ents[ci].sub == 6 && ci < 64 { inc[ci] = true; any = true; }
                for k in 0..ents[ci].nsrc as usize { stack.push(ents[ci].src[k]); }
            }
        }
    }
    if !any { for (ei, e) in ents.iter().enumerate() { if e.sub == 6 { inc[ei] = true; } } }
    let mut out = alloc::vec::Vec::new();
    for (ei, e) in ents.iter().enumerate() {
        if e.sub == 6 && inc[ei] { uac_fu_controls(cfg, e, class2, &mut out); if out.len() >= max { break; } }
    }
    out.truncate(max);
    out
}
// ---------------------------------------------------------------- the interface a driver uses

/// usb_cfg_t: the class, and the bulk and interrupt endpoints, of the interface a storage
/// or hub driver will use (the first one of the device's class).
#[repr(C)]
#[derive(Clone, Copy, Default, Debug, PartialEq, Eq)]
pub struct UsbCfg { pub cls: u8, pub subcls: u8, pub proto: u8, pub iface: c_int, pub ep_int: c_int, pub ep_in: c_int, pub ep_out: c_int, pub maxpkt_int: u16, pub maxpkt_in: u16, pub maxpkt_out: u16 }
/// `c` comes in with the device descriptor's class (0: take the first interface's).
pub fn parse_config(cfg: &[u8], c: &mut UsbCfg) {
    let (mut mine, mut have) = (false, false);
    for (_, p) in descriptors(cfg, 0) {
        if at(p, 1) == 4 && at(p, 0) >= 9 {
            if c.cls == 0 { c.cls = at(p, 5); c.subcls = at(p, 6); c.proto = at(p, 7); }
            mine = !have && at(p, 5) == c.cls && at(p, 3) == 0;
            if mine { c.iface = at(p, 2) as c_int; have = true; }
        } else if at(p, 1) == 5 && at(p, 0) >= 7 && mine {
            let (ep, attr, maxpkt) = ((at(p, 2) & 0x0F) as c_int, at(p, 3) & 3, le16(p, 4) & 0x7FF);
            if attr == 3 && at(p, 2) & 0x80 != 0 && c.ep_int == 0 { c.ep_int = ep; c.maxpkt_int = maxpkt; }
            else if attr == 2 {
                if at(p, 2) & 0x80 != 0 { c.ep_in = ep; c.maxpkt_in = maxpkt; } else { c.ep_out = ep; c.maxpkt_out = maxpkt; }
            }
        }
    }
}

// ---------------------------------------------------------------- the C interfaces

unsafe fn sl<'a>(p: *const u8, n: c_int) -> &'a [u8] { if p.is_null() || n <= 0 { &[] } else { core::slice::from_raw_parts(p, n as usize) } }
#[no_mangle]
pub unsafe extern "C" fn hid_find_interfaces(cfg: *const u8, len: c_int, out: *mut HidIface, max: c_int) -> c_int {
    let v = find_interfaces(sl(cfg, len), max.max(0) as usize);
    for (i, x) in v.iter().enumerate() { out.add(i).write(*x); }
    v.len() as c_int
}
#[no_mangle]
pub unsafe extern "C" fn hid_parse_format(f: *mut HidFormat, desc: *const u8, n: c_int) { f.write(parse_format(sl(desc, n))); }
#[no_mangle]
pub unsafe extern "C" fn hid_field(p: *const u8, n: c_int, off: c_int, bits: c_int, sign: CBool) -> c_int { field(sl(p, n), off, bits, sign != 0) }
#[no_mangle]
pub unsafe extern "C" fn hid_report_kind(f: *const HidFormat, boot: CBool, kind: c_int, p: *const u8, n: c_int) -> c_int { report_kind(&*f, boot != 0, kind, sl(p, n)) }
#[no_mangle]
pub unsafe extern "C" fn hid_decode_mouse(f: *const HidFormat, p: *const u8, n: c_int, dx: *mut c_int, dy: *mut c_int, buttons: *mut c_int, wheel: *mut c_int) -> CBool {
    match decode_mouse(&*f, sl(p, n)) { Some((a, b, c, d)) => { *dx = a; *dy = b; *buttons = c; *wheel = d; 1 } None => 0 }
}
#[no_mangle]
pub unsafe extern "C" fn hid_decode_keys(f: *const HidFormat, p: *const u8, n: c_int, out: *mut u8) -> CBool {
    let (ok, k) = decode_keys(&*f, sl(p, n));
    core::ptr::copy_nonoverlapping(k.as_ptr(), out, 8);
    ok as CBool
}
#[no_mangle]
pub unsafe extern "C" fn uac_parse(cfg: *const u8, len: c_int, o: *mut UacFmt) -> CBool {
    let (ok, f) = uac_parse_any(sl(cfg, len));
    o.write(f);
    ok as CBool
}
#[no_mangle]
pub unsafe extern "C" fn uac_parse_format(cfg: *const u8, len: c_int, rate: c_int, bits: c_int, o: *mut UacFmt) -> CBool {
    let (ok, f) = uac_parse_want(sl(cfg, len), rate, bits);
    o.write(f);
    ok as CBool
}
#[no_mangle]
pub unsafe extern "C" fn uac_version(cfg: *const u8, len: c_int) -> c_int { uac_version_of(sl(cfg, len)).0 }
#[no_mangle]
pub unsafe extern "C" fn uac_feature_units(cfg: *const u8, len: c_int, link: c_int, class2: CBool,
                                           out: *mut UacFu, max: c_int) -> c_int {
    let v = uac_feature_units_of(sl(cfg, len), link, class2 != 0, max.max(0) as usize);
    if !out.is_null() { for (i, x) in v.iter().enumerate() { out.add(i).write(*x); } }
    v.len() as c_int
}
/// The playback stream of a configuration (see uac.h): whether one was found, and what
/// uac_parse leaves in its result either way.
pub fn uac_parse_any(cfg: &[u8]) -> (bool, UacFmt) { uac_parse_want(cfg, 48000, 16) }
/// The playback stream that best fits `rate` Hz and `bits`-bit samples (see uac.h).
pub fn uac_parse_want(cfg: &[u8], rate: i32, bits: i32) -> (bool, UacFmt) {
    let mut o = UacFmt { ac: -1, stream: -1, ..Default::default() };
    let r = uac_scan(cfg, &mut o, rate, bits);
    (r, o)
}
fn uac_scan(cfg: &[u8], o: &mut UacFmt, want_rate: i32, want_bits: i32) -> bool {
    let (ver, vfrom) = uac_version_of(cfg);
    o.version = ver; o.vfrom = vfrom;
    let audio = |p: &[u8]| p[1] == 4 && p[0] >= 9 && p[5] == 1;
    /* An AudioStreaming interface normally follows its AudioControl interface;
     * remember the first AC number in case the descriptors are ordered the other
     * way around, and associate each stream with the AC interface before it. */
    let mut first_ac = -1;
    for (_, p) in descriptors(cfg, 0) { if audio(p) && p[6] == 1 { first_ac = p[2] as c_int; break; } }
    if o.ac < 0 { o.ac = first_ac; }
    let mut cur_ac = -1;
    let mut best = i32::MIN;
    for (i, p) in descriptors(cfg, 0) {
        if !audio(p) { continue; }
        if p[6] == 1 { cur_ac = p[2] as c_int; if o.ac < 0 { o.ac = cur_ac; } continue; }
        if p[6] != 2 || p[4] == 0 { continue; }
        let ac = if cur_ac >= 0 { cur_ac } else { o.ac };
        let (iver, ifrom) = stream_version(cfg, i, ver, vfrom);
        let mut one = UacFmt { ac, stream: -1, version: iver, vfrom: ifrom, ..Default::default() };
        if !alt_format(cfg, i, &mut one, want_rate, iver, ifrom) || !playable(&one) {
            /* Firmware pads a class 2 format descriptor until it looks like class 1,
             * or gives a class 2 stream protocol 0x00: read the interface as the
             * other class before the stream is given up on. A device the detector
             * read as class 1 is never turned into a class 2 one this way. */
            let (tver, tfrom) = if iver >= 2 { (1, UAC_FROM_SHAPE) }
                                else if ver >= 2 { (2, UAC_FROM_SHAPE) }
                                else { continue };
            let mut alt = UacFmt { ac, stream: -1, version: tver, vfrom: tfrom, ..Default::default() };
            if !alt_format(cfg, i, &mut alt, want_rate, tver, tfrom) || !playable(&alt) { continue; }
            one = alt;
        }
        one.stream = p[2] as c_int; one.alt = p[3] as c_int;
        let s = uac_score(&one, want_rate, want_bits);
        if o.stream < 0 || s > best { *o = one; best = s; }
    }
    if o.stream < 0 {
        let mut lbest = i32::MIN;
        for (i, p) in descriptors(cfg, 0) {
            if !audio(p) || p[6] != 2 || p[4] == 0 { continue; }
            let ac = if cur_ac >= 0 { cur_ac } else { o.ac };
            let (iver, ifrom) = stream_version(cfg, i, ver, vfrom);
            let mut one = UacFmt { ac, stream: -1, version: iver, vfrom: ifrom, ..Default::default() };
            if !alt_loose(cfg, i, &mut one, want_rate, iver, ifrom) { continue; }
            one.stream = p[2] as c_int; one.alt = p[3] as c_int;
            let s = uac_score(&one, want_rate, want_bits);
            if o.stream < 0 || s > lbest { *o = one; lbest = s; }
        }
    }
    if o.stream < 0 || o.ep == 0 { return false; }
    /* A stream whose control interface is missing or mislabelled can still be
     * played; it just has no feature units or clock entity to program. Name it
     * after its streaming interface so the caller can still list it. */
    if o.ac < 0 { o.ac = o.stream; }
    if o.class2 != 0 { clock_of(cfg, o.link, o); }
    true
}
/// void usb_parse_config(usb_cfg_t *c, const uint8_t *cfg, int len)
#[no_mangle]
pub unsafe extern "C" fn usb_parse_config(c: *mut UsbCfg, cfg: *const u8, len: c_int) { parse_config(sl(cfg, len), &mut *c); }
/// int usb_csw_check(const uint8_t *csw, int n, uint32_t tag): 0 passed, -2 the device
/// refused the command (retry), -1 no valid status.
#[no_mangle]
pub unsafe extern "C" fn usb_csw_check(csw: *const u8, n: c_int, tag: u32) -> c_int {
    let c = sl(csw, n);
    if c.len() < 13 { return -1; }
    let rd = |o: usize| u32::from_le_bytes([c[o], c[o + 1], c[o + 2], c[o + 3]]);
    let (sig, t, status) = (rd(0), rd(4), c[12]);
    if sig != 0x5342_5355 || t != tag || status != 0 { return if sig == 0x5342_5355 && t == tag { -2 } else { -1 }; }
    0
}
/// bool usb_read_capacity(const uint8_t cap[8], uint32_t *blocks, uint32_t *bsize): false for
/// a block size the disk layer cannot use.
#[no_mangle]
pub unsafe extern "C" fn usb_read_capacity(cap: *const u8, blocks: *mut u32, bsize: *mut u32) -> CBool {
    let c = sl(cap, 8);
    let (last, bs) = (u32::from_be_bytes([c[0], c[1], c[2], c[3]]), u32::from_be_bytes([c[4], c[5], c[6], c[7]]));
    *bsize = bs;
    *blocks = last.wrapping_add(1);
    matches!(bs, 512 | 1024 | 2048 | 4096) as CBool
}
/// void usb_inquiry_model(const uint8_t inq[36], char *out, int cap): vendor and product.
#[no_mangle]
pub unsafe extern "C" fn usb_inquiry_model(inq: *const u8, out: *mut c_char, cap: c_int) {
    if out.is_null() || cap <= 0 { return; }
    let q = sl(inq, 36);
    let s = |a: usize, n: usize| { let f = &q[a..a + n]; &f[..f.iter().position(|&x| x == 0).unwrap_or(n)] };
    let mut v = alloc::vec::Vec::new();
    v.extend_from_slice(s(8, 8)); v.extend_from_slice(s(16, 16));
    let n = v.len().min(cap as usize - 1);
    core::ptr::copy_nonoverlapping(v.as_ptr(), out as *mut u8, n);
    *out.add(n) = 0;
}

#[cfg(test)]
mod tests {
    use super::*;
    // the boot keyboard and a typical wheel mouse
    const KBD: &[u8] = &[0x05,0x01,0x09,0x06,0xA1,0x01,0x05,0x07,0x19,0xE0,0x29,0xE7,0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x08,0x81,0x02,
        0x95,0x01,0x75,0x08,0x81,0x01,0x95,0x06,0x75,0x08,0x15,0x00,0x25,0x65,0x05,0x07,0x19,0x00,0x29,0x65,0x81,0x00,0xC0];
    const MOUSE: &[u8] = &[0x05,0x01,0x09,0x02,0xA1,0x01,0x09,0x01,0xA1,0x00,0x05,0x09,0x19,0x01,0x29,0x03,0x15,0x00,0x25,0x01,0x95,0x03,0x75,0x01,
        0x81,0x02,0x95,0x01,0x75,0x05,0x81,0x01,0x05,0x01,0x09,0x30,0x09,0x31,0x09,0x38,0x15,0x81,0x25,0x7F,0x75,0x08,0x95,0x03,0x81,0x06,0xC0,0xC0];
    const UAC1FU: &[u8] = &[ 9,4,0,0,0,1,1,0,0,  9,0x24,1,0x00,0x01,0x22,0x00,1,1,
        12,0x24,2,1,0x01,0x01,0,2,0x03,0x00,0,0,
        13,0x24,6,2,1,2,0x03,0x00,0x00,0x00,0x00,0x00,0,
        9,0x24,3,3,0x01,0x03,0,2,0 ];
    const UAC2FU: &[u8] = &[ 9,4,0,0,0,1,1,0,0,  9,0x24,1,0x00,0x02,1,0x22,0x00,0,
        17,0x24,2,1,0x01,0x01,0,41,2,0x03,0x00,0x00,0x00,0,0x00,0x00,0,
        18,0x24,6,2,1,0x0F,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0,
        12,0x24,3,3,0x01,0x03,0,2,41,0x00,0x00,0 ];
    #[test]
    fn uac_fu() {
        let f = uac_feature_units_of(UAC1FU, 1, false, 16);
        assert_eq!(f.len(), 1);
        assert_eq!((f[0].unit, f[0].channel, f[0].mute, f[0].volume), (2, 0, 1, 1));
        let g = uac_feature_units_of(UAC2FU, 1, true, 16);
        assert_eq!(g.len(), 1);
        assert_eq!((g[0].unit, g[0].channel, g[0].mute, g[0].volume), (2, 0, 1, 1));
        assert!(uac_feature_units_of(UAC1FU, 1, false, 0).is_empty());
    }
    // class 1: alt 1 is 16-bit at 44.1/48 kHz, alt 2 is 24-bit (3-byte) at 48/96 kHz
    const UAC1MULTI: &[u8] = &[ 9,4,0,0,0,1,1,0,0,  9,0x24,1,0x00,0x01,0x14,0x00,1,1,
        9,4,1,0,0,1,2,0,0,
        9,4,1,1,1,1,2,0,0,  7,0x24,1,1,0,0x01,0x00,
        14,0x24,2,1,2,2,16,2, 0x44,0xAC,0x00, 0x80,0xBB,0x00,
        9,5,0x01,1,0xC4,0x00,1,0,0,
        9,4,1,2,1,1,2,0,0,  7,0x24,1,1,0,0x01,0x00,
        14,0x24,2,1,2,3,24,2, 0x80,0xBB,0x00, 0x00,0x77,0x01,
        9,5,0x01,1,0x40,0x02,1,0,0 ];
    // class 2: 6-byte format descriptors; channels in the 16-byte AS_GENERAL
    // (bmFormats 6, bNrChannels 10, bmChannelConfig 11)
    const UAC2MULTI: &[u8] = &[ 9,4,0,0,0,1,1,0x20,0,  9,0x24,1,0x00,0x02,1,0x1C,0x00,0,
        8,0x24,10,41,3,3,0,0,  12,0x24,3,4,0x01,0x03,0,5,41,0,0,0,
        9,4,1,1,1,1,2,0x20,0,  16,0x24,1,4,0,1,1,0,0,0,2,3,0,0,0,0,  6,0x24,2,1,2,16,
        7,5,0x01,5,0x60,0x00,1,
        9,4,1,2,1,1,2,0x20,0,  16,0x24,1,4,0,1,1,0,0,0,2,3,0,0,0,0,  6,0x24,2,1,4,24,
        7,5,0x01,5,0xC0,0x00,1 ];
    // class 2 playback: the stream links to input terminal 1, whose clock is selector 40
    // in front of clock source 41
    const UAC2SEL: &[u8] = &[ 9,4,0,0,0,1,1,0x20,0,  9,0x24,1,0x00,0x02,1,0x30,0x00,0,
        8,0x24,10,41,3,3,0,0,  8,0x24,11,40,1,41,3,0,
        17,0x24,2,1,0x01,0x01,0,40,2,3,0,0,0,0,0,0,0,
        12,0x24,3,3,0x01,0x03,0,1,40,0,0,0,
        9,4,1,1,1,1,2,0x20,0,  16,0x24,1,1,0,1,1,0,0,0,2,3,0,0,0,0,  6,0x24,2,1,2,16,
        7,5,0x01,5,0x60,0x00,1 ];
    // a soundbar/AVR: its only playback stream is 6 channels of 16-bit at 48 kHz
    const UAC2SIX: &[u8] = &[ 9,4,0,0,0,1,1,0x20,0,  9,0x24,1,0x00,0x02,1,0x10,0x00,0,
        8,0x24,10,41,3,3,0,0,  12,0x24,3,4,0x01,0x03,0,5,41,0,0,0,
        9,4,1,1,1,1,2,0x20,0,  16,0x24,1,4,0,1,1,0,0,0,6,0x3F,0,0,0,0,  6,0x24,2,1,2,16,
        7,5,0x01,5,0x60,0x00,1 ];
    #[test]
    fn uac_clock() {
        let (ok, f) = uac_parse_want(UAC2SEL, 48000, 16);
        assert!(ok);
        assert_eq!((f.class2, f.link, f.clock, f.channels, f.frame_bytes), (1, 1, 41, 2, 2));
        assert_eq!((f.version, f.vfrom), (2, UAC_FROM_PROTOCOL));
    }
    #[test]
    fn uac_channels() {
        let (ok, f) = uac_parse_want(UAC2SIX, 48000, 16);
        assert!(ok);
        assert_eq!((f.channels, f.frame_bytes, f.bits, f.class2), (6, 2, 16, 1));
    }
    #[test]
    fn uac_want() {
        let (ok, f) = uac_parse_want(UAC1MULTI, 48000, 16);
        assert!(ok);
        assert_eq!((f.alt, f.frame_bytes, f.bits, f.rate, f.class2), (1, 2, 16, 48000, 0));
        assert_eq!((f.version, f.vfrom), (1, UAC_FROM_PROTOCOL));
        let (_, f) = uac_parse_want(UAC1MULTI, 96000, 24);
        assert_eq!((f.alt, f.frame_bytes, f.bits, f.rate), (2, 3, 24, 96000));
        let (_, f) = uac_parse_want(UAC1MULTI, 44100, 16);
        assert_eq!((f.alt, f.rate), (1, 44100));
        let (_, f) = uac_parse_want(UAC1MULTI, 8000, 8);       // nothing 8-bit: the nearest
        assert_eq!((f.alt, f.frame_bytes, f.rate), (1, 2, 44100));
        let (_, f) = uac_parse_want(UAC2MULTI, 48000, 24);
        assert_eq!((f.alt, f.channels, f.frame_bytes, f.bits, f.class2, f.clock), (2, 2, 4, 24, 1, 41));
        assert_eq!((f.version, f.vfrom), (2, UAC_FROM_PROTOCOL));
        let (_, f) = uac_parse_want(UAC2MULTI, 48000, 16);
        assert_eq!((f.alt, f.frame_bytes), (1, 2));
    }
    // A class 2 device whose streaming interface wrongly reports protocol 0x00:
    // the control header (bcdADC 2.00) and the descriptor shapes correct it.
    const UAC2BADPROTO: &[u8] = &[ 9,4,0,0,0,1,1,0,0,  9,0x24,1,0x00,0x02,1,0x1C,0x00,0,
        8,0x24,10,41,3,3,0,0,  12,0x24,3,4,0x01,0x03,0,5,41,0,0,0,
        9,4,1,1,1,1,2,0,0,  16,0x24,1,4,0,1,1,0,0,0,2,3,0,0,0,0,  6,0x24,2,1,2,16,
        7,5,0x01,5,0x60,0x00,1 ];
    // A protocol no class defines: the header decides, then the descriptor shape.
    const UAC2UNKNOWN: &[u8] = &[ 9,4,0,0,0,1,1,0,0,  9,0x24,1,0x00,0x02,1,0x1C,0x00,0,
        8,0x24,10,41,3,3,0,0,  12,0x24,3,4,0x01,0x03,0,5,41,0,0,0,
        9,4,1,1,1,1,2,0x55,0,  16,0x24,1,4,0,1,1,0,0,0,2,3,0,0,0,0,  6,0x24,2,1,2,16,
        7,5,0x01,5,0x60,0x00,1 ];
    const UAC2SHAPE: &[u8] = &[ 9,4,0,0,0,1,1,0,0,  9,0x24,1,0x00,0x00,1,0x1C,0x00,0,
        8,0x24,10,41,3,3,0,0,  12,0x24,3,4,0x01,0x03,0,5,41,0,0,0,
        9,4,1,1,1,1,2,0x55,0,  16,0x24,1,4,0,1,1,0,0,0,2,3,0,0,0,0,  6,0x24,2,1,2,16,
        7,5,0x01,5,0x60,0x00,1 ];
    const UAC3: &[u8] = &[ 9,4,0,0,0,1,1,0,0,  9,0x24,1,0x00,0x03,1,0x1C,0x00,0,
        9,4,1,1,1,1,2,0x30,0,  16,0x24,1,1,0,1,1,0,0,0,2,3,0,0,0,0,  6,0x24,2,1,2,16,
        7,5,0x01,5,0x60,0x00,1 ];
    // The class 1 format says 2 channels but the linked input terminal says 6.
    const UAC1TERM: &[u8] = &[ 9,4,0,0,0,1,1,0,0,  9,0x24,1,0x00,0x01,0x14,0x00,1,1,
        12,0x24,2,1,0x01,0x01,0,6,0x3F,0x00,0,0,
        9,4,1,1,1,1,2,0,0,  7,0x24,1,1,0,0x01,0x00,
        11,0x24,2,1,2,2,16,1,0x80,0xBB,0x00,  9,5,0x01,1,0xC0,0x00,1,0,0 ];
    // A device exposing both classes: streaming interface 1 is class 1 with a
    // readable rate list, interface 2 claims class 2 but its format is truncated.
    const UACMIXED: &[u8] = &[ 9,4,0,0,0,1,1,0,0,  9,0x24,1,0x00,0x02,0x14,0x00,1,1,
        9,4,1,1,1,1,2,0,0,  7,0x24,1,1,0,0x01,0x00,
        11,0x24,2,1,2,2,16,1,0x80,0xBB,0x00,  9,5,0x01,1,0xC0,0x00,1,0,0,
        9,4,2,1,1,1,2,0x20,0,  16,0x24,1,1,0,1,1,0,0,0,2,3,0,0,0,0,  5,0x24,2,1,2,
        7,5,0x01,3,0x60,0x00,1 ];
    #[test]
    fn uac_version() {
        assert_eq!(uac_version_of(UAC1MULTI), (1, UAC_FROM_PROTOCOL));
        assert_eq!(uac_version_of(UAC2MULTI), (2, UAC_FROM_PROTOCOL));
        assert_eq!(uac_version_of(UAC2BADPROTO), (2, UAC_FROM_HEADER));
        assert_eq!(uac_version_of(UAC2UNKNOWN), (2, UAC_FROM_HEADER));
        assert_eq!(uac_version_of(UAC2SHAPE), (2, UAC_FROM_SHAPE));
        assert_eq!(uac_version_of(UAC3), (3, UAC_FROM_PROTOCOL));
        assert_eq!(uac_version_of(&[9,2,9,0,1,1,0,0x80,50, 9,4,0,0,0,3,1,1,0]), (0, 0));
        // the misleading protocol still parses as class 2 (clock and channels)
        let (ok, f) = uac_parse_want(UAC2BADPROTO, 48000, 16);
        assert!(ok);
        assert_eq!((f.version, f.vfrom, f.class2, f.channels, f.clock), (2, UAC_FROM_HEADER, 1, 2, 41));
        // class 3 is detected and parses, so the caller can report it as unsupported
        let (ok, f) = uac_parse_want(UAC3, 48000, 16);
        assert!(ok);
        assert_eq!((f.version, f.class2), (3, 1));
        // Linux takes the class 1 channel count from the linked input terminal
        let (ok, f) = uac_parse_want(UAC1TERM, 48000, 16);
        assert!(ok);
        assert_eq!((f.version, f.channels, f.frame_bytes), (1, 6, 2));
    }
    #[test]
    fn uac_mixed_classes() {
        // the class 2 interface has no usable format, so the class 1 stream is used
        let (ok, f) = uac_parse_want(UACMIXED, 48000, 16);
        assert!(ok);
        assert_eq!((f.stream, f.version, f.vfrom, f.class2, f.rate, f.channels),
                   (1, 1, UAC_FROM_PROTOCOL, 0, 48000, 2));
        // each interface keeps its own protocol, even when the configuration-level
        // detector found class 2 on the other one
        let c = &[9,4,1,1,1,1,2,0x00,0, 9,4,2,1,1,1,2,0x20,0];
        assert_eq!(stream_version(c, 0, 2, UAC_FROM_PROTOCOL), (1, UAC_FROM_PROTOCOL));
        assert_eq!(stream_version(c, 9, 2, UAC_FROM_PROTOCOL), (2, UAC_FROM_PROTOCOL));
    }
    // A class 2 device whose format descriptor is padded to eight bytes and whose
    // streaming protocol is 0x00: the 16-byte AS_GENERAL still proves the class.
    const UAC2PADDED: &[u8] = &[ 9,4,0,0,0,1,1,0,0,  9,0x24,1,0x00,0x02,1,0x1C,0x00,0,
        8,0x24,10,41,3,3,0,0,  12,0x24,3,4,0x01,0x03,0,5,41,0,0,0,
        9,4,1,1,1,1,2,0,0,  16,0x24,1,4,0,1,1,0,0,0,2,3,0,0,0,0,
        8,0x24,2,1,2,16,0,0,  7,5,0x01,5,0x60,0x00,1 ];
    // Playback says protocol 0x00 while capture says 0x20: the playback stream
    // must still be read as class 2 from its own descriptors, not as class 1.
    const UAC2MIXEDPROTO: &[u8] = &[ 9,4,0,0,0,1,1,0,0,  9,0x24,1,0x00,0x02,1,0x1C,0x00,0,
        8,0x24,10,41,3,3,0,0,  12,0x24,3,4,0x01,0x03,0,5,41,0,0,0,
        9,4,1,1,1,1,2,0x20,0,  16,0x24,1,1,0,1,1,0,0,0,2,3,0,0,0,0,  6,0x24,2,1,2,16,
        7,5,0x81,5,0x60,0x00,1,
        9,4,2,1,1,1,2,0,0,  16,0x24,1,4,0,1,1,0,0,0,2,3,0,0,0,0,  6,0x24,2,1,2,16,
        7,5,0x02,5,0x60,0x00,1 ];
    // A streaming interface with no AudioControl interface at all: still list it
    // (the clock and feature units simply cannot be programmed).
    const UAC2NOAC: &[u8] = &[ 9,4,1,1,1,1,2,0x20,0,  16,0x24,1,1,0,1,1,0,0,0,2,3,0,0,0,0,
        6,0x24,2,1,2,16,  7,5,0x01,5,0x60,0x00,1 ];
    // A device exposing both a class 1 and a class 2 playback stream: the class 2
    // stream wins even though the asked format (16-bit) fits the class 1 one better.
    const UAC2PREF: &[u8] = &[ 9,4,0,0,0,1,1,0,0,  9,0x24,1,0x00,0x02,1,0x1C,0x00,0,
        8,0x24,10,41,3,3,0,0,  12,0x24,3,4,0x01,0x03,0,5,41,0,0,0,
        9,4,1,1,1,1,2,0,0,  7,0x24,1,1,0,0x01,0x00,
        11,0x24,2,1,2,2,16,1,0x80,0xBB,0x00,  9,5,0x01,1,0xC0,0x00,1,0,0,
        9,4,2,1,1,1,2,0x20,0,  16,0x24,1,1,0,1,1,0,0,0,2,3,0,0,0,0,
        6,0x24,2,1,3,24,  7,5,0x01,5,0x60,0x00,1 ];
    // The same, but the class 2 stream advertises only IEEE float (bmFormats bit 2):
    // the mixer cannot play it, so the class 1 PCM stream must win.
    const UAC2NONPCM: &[u8] = &[ 9,4,0,0,0,1,1,0,0,  9,0x24,1,0x00,0x02,1,0x1C,0x00,0,
        8,0x24,10,41,3,3,0,0,  12,0x24,3,4,0x01,0x03,0,5,41,0,0,0,
        9,4,1,1,1,1,2,0,0,  7,0x24,1,1,0,0x01,0x00,
        11,0x24,2,1,2,2,16,1,0x80,0xBB,0x00,  9,5,0x01,1,0xC0,0x00,1,0,0,
        9,4,2,1,1,1,2,0x20,0,  16,0x24,1,1,0,1,4,0,0,0,2,3,0,0,0,0,
        6,0x24,2,1,3,24,  7,5,0x01,5,0x60,0x00,1 ];
    // Protocol 0x00 and a class 1-sized AS_GENERAL, but the format type I is six
    // bytes, which class 1 never is: the stream is read as class 2 and takes its
    // channels from the terminal it links to.
    const UAC2RESCUE: &[u8] = &[ 9,4,0,0,0,1,1,0,0,  9,0x24,1,0x00,0x02,1,0x1C,0x00,0,
        8,0x24,10,41,3,3,0,0,  17,0x24,2,1,0x01,0x01,0,41,2,3,0,0,0,0,0,0,0,
        9,4,1,1,1,1,2,0,0,  7,0x24,1,1,0,1,1,  6,0x24,2,1,2,16,
        7,5,0x01,5,0x60,0x00,1 ];
    // Protocol 0x20 with a class 1 format descriptor that lists its rates: read as
    // class 2 the channel count would be the subslot size, so the stream falls back
    // to being read as class 1 and keeps the rate it advertises.
    const UAC2BADFMT: &[u8] = &[ 9,4,0,0,0,1,1,0x20,0,  9,0x24,1,0x00,0x02,1,0x1C,0x00,0,
        8,0x24,10,41,3,3,0,0,
        9,4,1,1,1,1,2,0x20,0,  16,0x24,1,4,0,1,1,0,0,0,6,0x3F,0,0,0,0,
        11,0x24,2,1,6,2,16,1,0x80,0xBB,0x00,  9,5,0x01,5,0xC0,0x00,1,0,0 ];
    #[test]
    fn uac_padded_and_missing() {
        let (ok, f) = uac_parse_want(UAC2PADDED, 48000, 16);
        assert!(ok);
        assert_eq!((f.version, f.class2, f.channels, f.frame_bytes, f.bits, f.clock),
                   (2, 1, 2, 2, 16, 41));
        let (ok, f) = uac_parse_want(UAC2MIXEDPROTO, 48000, 16);
        assert!(ok);
        assert_eq!((f.stream, f.version, f.vfrom, f.class2, f.channels, f.ep),
                   (2, 2, UAC_FROM_SHAPE, 1, 2, 2));
        let (ok, f) = uac_parse_want(UAC2NOAC, 48000, 16);
        assert!(ok);
        assert_eq!((f.ac, f.stream, f.version, f.class2, f.channels, f.ep),
                   (1, 1, 2, 1, 2, 1));
    }
    #[test]
    fn uac_prefers_class2() {
        // the class 1 stream is a closer fit for 16-bit, but class 2 is the modern path
        let (ok, f) = uac_parse_want(UAC2PREF, 48000, 16);
        assert!(ok);
        assert_eq!((f.stream, f.version, f.class2, f.channels, f.frame_bytes, f.bits, f.clock),
                   (2, 2, 1, 2, 3, 24, 41));
        // a non-PCM class 2 stream does not take the preference from a PCM class 1 one
        let (ok, f) = uac_parse_want(UAC2NONPCM, 48000, 16);
        assert!(ok);
        assert_eq!((f.stream, f.version, f.class2, f.bits), (1, 1, 0, 16));
    }
    #[test]
    fn uac_confused_shapes() {
        // a six-byte format type I cannot be class 1, however the rest is labelled
        let (ok, f) = uac_parse_want(UAC2RESCUE, 48000, 16);
        assert!(ok);
        assert_eq!((f.version, f.vfrom, f.class2, f.channels, f.frame_bytes, f.clock),
                   (2, UAC_FROM_SHAPE, 1, 2, 2, 41));
        // and a class 1 format descriptor is not read as class 2 just because the
        // interface says protocol 0x20
        let (ok, f) = uac_parse_want(UAC2BADFMT, 48000, 16);
        assert!(ok);
        assert_eq!((f.version, f.class2, f.channels, f.frame_bytes, f.bits, f.rate),
                   (1, 0, 6, 2, 16, 48000));
    }
    #[test]
    fn hid() {
        let k = parse_format(KBD);
        assert_eq!((k.keys.present, k.keys.mod_off, k.keys.key_off, k.keys.key_count, k.keys.len), (1, 0, 16, 6, 8));
        let (ok, keys) = decode_keys(&k, &[0x02, 0, 0x04, 0x05, 0, 0, 0, 0]);
        assert!(ok && keys == [0x02, 0, 4, 5, 0, 0, 0, 0]);
        let m = parse_format(MOUSE);
        assert_eq!((m.mouse.present, m.mouse.btn_bits, m.mouse.x_off, m.mouse.y_off, m.mouse.w_off, m.mouse.len), (1, 3, 8, 16, 24, 4));
        assert_eq!(decode_mouse(&m, &[0x01, 0xFF, 0x02, 0x01]), Some((-1, 2, 1, 1)));
        assert_eq!(field(&[0xF0], 4, 4, true), -1);
    }
    #[test]
    fn junk_does_not_panic() {
        let mut seed = 0xC0FF_EE11u32;
        let mut next = || { seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5; seed };
        for _ in 0..20000 {
            let d: alloc::vec::Vec<u8> = (0..next() % 300).map(|_| next() as u8).collect();
            let f = parse_format(&d);
            let _ = (decode_mouse(&f, &d), decode_keys(&f, &d), report_kind(&f, false, 1, &d), find_interfaces(&d, 4), uac_parse_any(&d));
            let mut c = UsbCfg::default(); parse_config(&d, &mut c);
        }
    }
}
