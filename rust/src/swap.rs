//! Compressed swap for Linux process pages (zram-like, in RAM).
//!
//! A 4 KiB page is compressed with a small LZ77 codec into at most
//! `MAX_COMPRESSED` bytes and kept in a slot of a `SwapCache`. The codec and
//! the cache are pure (no kernel calls), so they build and are fuzz-tested on
//! the host.
//!
//! Wire format of a compressed page:
//! - token < 0x80: a literal run of `token + 1` bytes (1..128), then the bytes.
//! - token >= 0x80: a match of `(token & 0x7F) + 4` bytes (4..131), then a
//!   little-endian u16 offset (1..4096). Each byte is copied from
//!   `output[pos - offset]`; overlapping copies (offset < length) are allowed.

use alloc::vec::Vec;

/// Linux page size.
pub const PAGE: usize = 4096;
/// A compressed page longer than this is not stored in compressed swap.
pub const MAX_COMPRESSED: usize = 3 * 1024;
/// Default budget of the compressed swap cache (256 MiB of compressed data).
pub const MAX_SWAP_BYTES: usize = 256 << 20;
/// Length of the hash table used to find matches.
const HASH_SIZE: usize = 4096;
/// Maximum match length representable by a token.
const MAX_MATCH: usize = 131;
/// Maximum literal run representable by a token.
const MAX_LITERAL: usize = 128;
/// Maximum back-reference offset representable in the format.
const MAX_OFFSET: usize = 4096;

#[inline]
fn hash4(b: &[u8], pos: usize) -> usize {
    let v = u32::from_le_bytes([b[pos], b[pos + 1], b[pos + 2], b[pos + 3]]);
    (v.wrapping_mul(2_654_435_761) >> 20) as usize & (HASH_SIZE - 1)
}

/// Compress one page. Returns `None` when `src` is not a page or when the
/// result would exceed `MAX_COMPRESSED` bytes (incompressible page).
pub fn compress(src: &[u8]) -> Option<Vec<u8>> {
    if src.len() != PAGE {
        return None;
    }
    let mut out: Vec<u8> = Vec::new();
    let mut head: Vec<u16> = alloc::vec![u16::MAX; HASH_SIZE];
    let mut pos = 0usize;
    let mut lit_start = 0usize;

    while pos < PAGE {
        let mut matched = false;
        if pos + 4 <= PAGE {
            let h = hash4(src, pos);
            let cand = head[h];
            head[h] = pos as u16;
            if cand != u16::MAX {
                let c = cand as usize;
                if c < pos {
                    let off = pos - c;
                    if (1..=MAX_OFFSET).contains(&off) {
                        let max_len = (PAGE - pos).min(MAX_MATCH);
                        let mut ml = 0usize;
                        while ml < max_len && src[c + ml] == src[pos + ml] {
                            ml += 1;
                        }
                        // A match costs 3 bytes (token + u16 offset); only emit
                        // it when it replaces more literal bytes than that.
                        if ml >= 4 && 3 < ml {
                            flush_literals(&mut out, &src[lit_start..pos])?;
                            if out.len() + 3 > MAX_COMPRESSED {
                                return None;
                            }
                            out.push(0x80 | ((ml - 4) as u8));
                            out.push((off & 0xFF) as u8);
                            out.push((off >> 8) as u8);
                            pos += ml;
                            lit_start = pos;
                            matched = true;
                        }
                    }
                }
            }
        }
        if !matched {
            pos += 1;
        }
    }
    flush_literals(&mut out, &src[lit_start..PAGE])?;
    if out.len() > MAX_COMPRESSED {
        return None;
    }
    Some(out)
}

fn flush_literals(out: &mut Vec<u8>, mut literals: &[u8]) -> Option<()> {
    while !literals.is_empty() {
        let n = literals.len().min(MAX_LITERAL);
        if out.len() + 1 + n > MAX_COMPRESSED {
            return None;
        }
        out.push((n - 1) as u8);
        out.extend_from_slice(&literals[..n]);
        literals = &literals[n..];
    }
    Some(())
}

/// Decode a compressed page into `out`, which must be exactly `PAGE` bytes.
/// Returns false (never panics) on any malformed or truncated input.
pub fn decompress_into(src: &[u8], out: &mut [u8]) -> bool {
    if out.len() != PAGE {
        return false;
    }
    let mut i = 0usize;
    let mut pos = 0usize;
    while i < src.len() {
        let token = src[i];
        i += 1;
        if token < 0x80 {
            let len = token as usize + 1;
            if i + len > src.len() {
                return false;
            }
            if pos + len > PAGE {
                return false;
            }
            out[pos..pos + len].copy_from_slice(&src[i..i + len]);
            i += len;
            pos += len;
        } else {
            let len = (token & 0x7F) as usize + 4;
            if i + 2 > src.len() {
                return false;
            }
            let off = u16::from_le_bytes([src[i], src[i + 1]]) as usize;
            i += 2;
            if off == 0 || off > MAX_OFFSET || off > pos {
                return false;
            }
            if pos + len > PAGE {
                return false;
            }
            let mut k = 0usize;
            while k < len {
                let b = out[pos + k - off];
                out[pos + k] = b;
                k += 1;
            }
            pos += len;
        }
    }
    pos == PAGE
}

/// Decompress a page. `None` on malformed input or if it does not produce
/// exactly one page.
pub fn decompress(src: &[u8]) -> Option<Vec<u8>> {
    let mut out = alloc::vec![0u8; PAGE];
    if decompress_into(src, &mut out) {
        Some(out)
    } else {
        None
    }
}

/// Compressed page store (zram-like RAM swap). Slots are allocated on demand
/// and recycled through a free list.
#[derive(Clone)]
pub struct SwapCache {
    slots: Vec<Option<Vec<u8>>>,
    free: Vec<u32>,
    stored_bytes: usize,
    max_bytes: usize,
    pub pages_out: u64,
    pub pages_in: u64,
    pub stored_pages: u64,
    pub failed: u64,
}

impl Default for SwapCache {
    fn default() -> Self {
        Self::new()
    }
}

impl SwapCache {
    /// An empty cache with the default 256 MiB budget.
    pub const fn new() -> Self {
        Self::with_limit(MAX_SWAP_BYTES)
    }

    /// An empty cache with an explicit byte budget (used by tests and tuning).
    pub const fn with_limit(max_bytes: usize) -> Self {
        Self {
            slots: Vec::new(),
            free: Vec::new(),
            stored_bytes: 0,
            max_bytes,
            pages_out: 0,
            pages_in: 0,
            stored_pages: 0,
            failed: 0,
        }
    }

    /// Compress and store a page. Returns the slot number, or `None` if the
    /// page is incompressible, the budget is full, or `page` is not a page.
    pub fn store(&mut self, page: &[u8]) -> Option<u32> {
        if page.len() != PAGE {
            self.failed = self.failed.saturating_add(1);
            return None;
        }
        let comp = match compress(page) {
            Some(c) => c,
            None => {
                self.failed = self.failed.saturating_add(1);
                return None;
            }
        };
        if comp.len() > MAX_COMPRESSED {
            self.failed = self.failed.saturating_add(1);
            return None;
        }
        let new_used = match self.stored_bytes.checked_add(comp.len()) {
            Some(v) => v,
            None => {
                self.failed = self.failed.saturating_add(1);
                return None;
            }
        };
        if new_used > self.max_bytes {
            self.failed = self.failed.saturating_add(1);
            return None;
        }
        let slot = if let Some(s) = self.free.pop() {
            s
        } else {
            if self.slots.len() >= u32::MAX as usize {
                self.failed = self.failed.saturating_add(1);
                return None;
            }
            let idx = self.slots.len() as u32;
            self.slots.push(None);
            idx
        };
        let idx = slot as usize;
        match self.slots.get_mut(idx) {
            Some(cell) => *cell = Some(comp),
            None => {
                self.failed = self.failed.saturating_add(1);
                return None;
            }
        }
        self.stored_bytes = new_used;
        self.stored_pages = self.stored_pages.saturating_add(1);
        self.pages_out = self.pages_out.saturating_add(1);
        Some(slot)
    }

    /// Decompress a stored slot into `out`. The slot stays allocated until
    /// the caller frees it.
    pub fn load(&mut self, slot: u32, out: &mut [u8]) -> bool {
        if out.len() != PAGE {
            return false;
        }
        let ok = match self.slots.get(slot as usize) {
            Some(Some(comp)) => decompress_into(comp, out),
            _ => false,
        };
        if ok {
            self.pages_in = self.pages_in.saturating_add(1);
        }
        ok
    }

    /// Release a stored slot. Returns false if it was not allocated.
    pub fn free(&mut self, slot: u32) -> bool {
        let entry: &mut Option<Vec<u8>> = match self.slots.get_mut(slot as usize) {
            Some(e) => e,
            None => return false,
        };
        match entry.take() {
            Some(comp) => {
                self.stored_bytes = self.stored_bytes.saturating_sub(comp.len());
                self.free.push(slot);
                self.stored_pages = self.stored_pages.saturating_sub(1);
                true
            }
            None => false,
        }
    }

    /// `(total_bytes, used_bytes)`.
    pub fn stats(&self) -> (usize, usize) {
        (self.max_bytes, self.stored_bytes)
    }

    /// Number of slot records ever allocated (live + free).
    pub fn slot_count(&self) -> usize {
        self.slots.len()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn pattern(seed: u32) -> [u8; PAGE] {
        let mut p = [0u8; PAGE];
        let mut s = seed;
        for b in p.iter_mut() {
            s = s.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
            *b = (s >> 24) as u8;
        }
        p
    }

    fn literal_encoding(data: &[u8]) -> Vec<u8> {
        let mut out = Vec::new();
        let mut i = 0;
        while i < data.len() {
            let n = (data.len() - i).min(MAX_LITERAL);
            out.push((n - 1) as u8);
            out.extend_from_slice(&data[i..i + n]);
            i += n;
        }
        out
    }

    #[test]
    fn roundtrip_zero() {
        let src = [0u8; PAGE];
        let c = compress(&src).expect("zeros compress");
        assert!(c.len() * 10 < PAGE, "zeros should compress well: {}", c.len());
        let d = decompress(&c).expect("decompress zeros");
        assert_eq!(&d[..], &src[..]);
    }

    #[test]
    fn roundtrip_repetitive() {
        let mut src = [0u8; PAGE];
        for (i, b) in src.iter_mut().enumerate() {
            *b = b"ABCD1234"[i & 7];
        }
        let c = compress(&src).expect("repetitive compresses");
        assert!(c.len() < PAGE / 3, "repetitive should compress well: {}", c.len());
        let d = decompress(&c).expect("decompress repetitive");
        assert_eq!(&d[..], &src[..]);
    }

    #[test]
    fn roundtrip_text() {
        let text = b"the quick brown fox jumps over the lazy dog. ";
        let mut src = [0u8; PAGE];
        for (i, b) in src.iter_mut().enumerate() {
            *b = text[i % text.len()];
        }
        let c = compress(&src).expect("text compresses");
        let d = decompress(&c).expect("decompress text");
        assert_eq!(&d[..], &src[..]);
    }

    #[test]
    fn roundtrip_random_if_compressible() {
        // A random page is normally incompressible (compress returns None);
        // if it does compress, it must round-trip exactly.
        let src = pattern(0x1234_5678);
        if let Some(c) = compress(&src) {
            assert!(c.len() <= MAX_COMPRESSED);
            let d = decompress(&c).expect("decompress random");
            assert_eq!(&d[..], &src[..]);
        } else {
            assert_eq!(decompress(&literal_encoding(&src)), Some(src.to_vec()));
        }
    }

    #[test]
    fn incompressible_rejected() {
        let src = pattern(0xCAFE_BABE);
        assert!(compress(&src).is_none());
    }

    #[test]
    fn wrong_length_rejected() {
        assert!(compress(&[]).is_none());
        assert!(compress(&[0u8; PAGE - 1]).is_none());
        assert!(compress(&[0u8; PAGE + 1]).is_none());
    }

    #[test]
    fn literal_only_roundtrip() {
        let mut src = [0u8; PAGE];
        // Enough distinct structure that matches are unlikely; encoding as
        // literals must still decode.
        for (i, b) in src.iter_mut().enumerate() {
            *b = (i.wrapping_mul(37) & 0xFF) as u8;
        }
        let lit = literal_encoding(&src);
        assert_eq!(decompress(&lit), Some(src.to_vec()));
    }

    #[test]
    fn malformed_truncated() {
        // Literal run says 6 bytes, only 3 present.
        assert!(decompress(&[0x05, 1, 2, 3]).is_none());
        // Match token without offset bytes.
        let mut v = literal_encoding(b"A");
        v.push(0x80);
        assert!(decompress(&v).is_none());
        v.push(0x01); // only one offset byte
        assert!(decompress(&v).is_none());
        // Empty input produces nothing, not a page.
        assert!(decompress(&[]).is_none());
        // Short valid prefix does not fill a page.
        assert!(decompress(&literal_encoding(b"hello")).is_none());
    }

    #[test]
    fn malformed_bad_offset() {
        // Offset 0.
        let mut v = literal_encoding(b"A");
        v.push(0x80);
        v.extend_from_slice(&0u16.to_le_bytes());
        assert!(decompress(&v).is_none());
        // Offset past the output produced so far.
        let mut v = literal_encoding(b"A");
        v.push(0x80);
        v.extend_from_slice(&2u16.to_le_bytes());
        assert!(decompress(&v).is_none());
        // Offset > 4096 with enough output to otherwise be in range.
        let mut v = literal_encoding(&[7u8; PAGE]);
        // No room for a match after a full page; check a fresh stream with
        // 4096 bytes of literal prefix fails on the match regardless.
        v.push(0x80);
        v.extend_from_slice(&4097u16.to_le_bytes());
        assert!(decompress(&v).is_none());
    }

    #[test]
    fn malformed_overlong_output() {
        // 32 literal runs of 128 = 4096, then one more byte.
        let mut v = Vec::new();
        for _ in 0..32 {
            v.push(127);
            v.extend_from_slice(&[1u8; 128]);
        }
        assert!(decompress(&v).is_some());
        v.push(0);
        v.push(2);
        assert!(decompress(&v).is_none());
    }

    #[test]
    fn malformed_match_beyond_page() {
        // 4094 literal bytes then a 4-byte match: 4098 > 4096.
        let mut v = literal_encoding(&[3u8; 4094]);
        v.push(0x80); // len 4
        v.extend_from_slice(&1u16.to_le_bytes());
        assert!(decompress(&v).is_none());

        // 4096 literal bytes then any match.
        let mut v = literal_encoding(&[3u8; PAGE]);
        v.push(0x80);
        v.extend_from_slice(&1u16.to_le_bytes());
        assert!(decompress(&v).is_none());
    }

    #[test]
    fn no_panic_arbitrary_input() {
        let mut s = 0xDEAD_BEEFu32;
        for len in 0..64usize {
            for _ in 0..200 {
                let mut v = Vec::with_capacity(len);
                for _ in 0..len {
                    s = s.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
                    v.push((s >> 24) as u8);
                }
                let _ = decompress(&v);
                let mut out = [0u8; PAGE];
                let _ = decompress_into(&v, &mut out);
                let _ = decompress_into(&v, &mut out[..100]);
            }
        }
        // Structured tokens with extreme lengths/offsets must not panic either.
        for a in 0u16..=255 {
            for b in [0u16, 1, 4095, 4096, 4097, 65535] {
                let v = [a as u8, b as u8, (b >> 8) as u8, 0x7F, 0xFF];
                let _ = decompress(&v);
            }
        }
    }

    #[test]
    fn cache_alloc_load_free_reuse() {
        let mut cache = SwapCache::with_limit(MAX_COMPRESSED * 8);
        let zero = [0u8; PAGE];
        let c = compress(&zero).unwrap();
        let slot = cache.store(&zero).expect("store zero");
        assert_eq!(slot, 0);
        assert_eq!(cache.slot_count(), 1);
        assert_eq!(cache.stored_pages, 1);
        assert_eq!(cache.pages_out, 1);
        assert_eq!(cache.stats(), (MAX_COMPRESSED * 8, c.len()));
        assert_eq!(cache.failed, 0);

        let mut out = [0xAAu8; PAGE];
        assert!(cache.load(slot, &mut out));
        assert_eq!(&out[..], &zero[..]);
        assert_eq!(cache.pages_in, 1);
        // Loading keeps the slot.
        assert!(cache.load(slot, &mut out));
        assert_eq!(cache.pages_in, 2);
        assert_eq!(cache.stored_pages, 1);

        // Wrong output size is rejected.
        let mut small = [0u8; 100];
        assert!(!cache.load(slot, &mut small));

        assert!(cache.free(slot));
        assert!(!cache.free(slot));
        assert_eq!(cache.stored_pages, 0);
        assert_eq!(cache.stats().1, 0);
        assert!(!cache.load(slot, &mut out));

        // The freed slot is reused instead of growing slot_count.
        let slot2 = cache.store(&zero).expect("store again");
        assert_eq!(slot2, 0);
        assert_eq!(cache.slot_count(), 1);
        assert!(!cache.load(999, &mut out));
    }

    #[test]
    fn cache_limit_enforcement() {
        let zero = [0u8; PAGE];
        let c = compress(&zero).unwrap();

        let mut tiny = SwapCache::with_limit(c.len() - 1);
        assert!(tiny.store(&zero).is_none());
        assert_eq!(tiny.failed, 1);
        assert_eq!(tiny.stored_pages, 0);
        assert_eq!(tiny.stats().1, 0);
        assert_eq!(tiny.slot_count(), 0);

        let mut exact = SwapCache::with_limit(c.len());
        let s = exact.store(&zero).expect("fits exactly");
        assert_eq!(exact.stats(), (c.len(), c.len()));
        // A second page would exceed the budget.
        assert!(exact.store(&zero).is_none());
        assert_eq!(exact.failed, 1);
        assert_eq!(exact.stored_pages, 1);
        assert!(exact.free(s));
        assert_eq!(exact.stats().1, 0);
        assert!(exact.store(&zero).is_some());
    }

    #[test]
    fn cache_rejects_incompressible_and_bad_len() {
        let mut cache = SwapCache::with_limit(MAX_COMPRESSED * 4);
        let rnd = pattern(0x7777_1111);
        assert!(cache.store(&rnd).is_none());
        assert_eq!(cache.failed, 1);
        assert!(cache.store(&[0u8; 10]).is_none());
        assert_eq!(cache.failed, 2);
        assert_eq!(cache.stored_pages, 0);
        assert_eq!(cache.stats().1, 0);
        assert_eq!(cache.slot_count(), 0);
    }

    #[test]
    fn default_cache_budget() {
        let cache = SwapCache::new();
        assert_eq!(cache.stats(), (256 << 20, 0));
        assert_eq!(cache.slot_count(), 0);
    }
}
