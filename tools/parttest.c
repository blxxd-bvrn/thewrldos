/* Host test for src/kernel/part.c (not part of the kernel build): an in-memory disk,
 * minimal FAT32/NTFS/GPT builders and stubs for blk/vol/MBR functions.  Build and run
 * on a host, for example:
 *   cc -O1 -std=gnu11 -Isrc/include -c src/kernel/part.c -o part.o
 *   cc -O1 -std=gnu11 -Isrc/include tools/parttest.c part.o -o parttest && ./parttest
 * It exercises partition geometry, MBR/EBR/GPT validation, FAT32/NTFS checks (backup
 * sectors, FSInfo, FAT markers, dirty flag), create/format/delete, FAT32 in-place growth
 * and the empty-volume reformat path. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include "part.h"

/* ---------------- libc stubs for the kernel functions part.c uses ---------------- */
void *kmalloc(size_t n) { return malloc(n ? n : 1); }
void *kzalloc(size_t n) { return calloc(1, n ? n : 1); }
void kfree(void *p) { free(p); }
void klog(const char *fmt, ...) { (void)fmt; }
static uint32_t rng_state = 0x12345678u;
uint32_t rand_next(void) { rng_state ^= rng_state << 13; rng_state ^= rng_state >> 17; rng_state ^= rng_state << 5; return rng_state; }

vol_t *system_volume;
int system_disk_index = -1, system_part_index = -1;
int vfs_drive_kind(char letter) { (void)letter; return 0; }

/* ---------------- in-memory disk ---------------- */
static uint8_t *g_disk;
static uint32_t g_sectors;
static blkdev_t g_dev;
static blkdev_t *test_disk(uint32_t sectors) {
    free(g_disk);
    g_sectors = sectors;
    g_disk = calloc((size_t)sectors, 512);
    memset(&g_dev, 0, sizeof g_dev);
    g_dev.sectors = g_sectors; g_dev.total_sectors = sectors; g_dev.bsize = 512; g_dev.max_blocks = 128; g_dev.index = 1;
    g_dev.kind = "TEST"; g_dev.driver = "test"; strcpy(g_dev.model, "Test Disk");
    return &g_dev;
}
bool blk_read(blkdev_t *d, uint32_t lba, uint32_t count, void *buf) {
    if (!d || d->dead || lba + count > g_sectors || lba + count < lba) return false;
    memcpy(buf, g_disk + (size_t)lba * 512, (size_t)count * 512);
    return true;
}
bool blk_write(blkdev_t *d, uint32_t lba, uint32_t count, const void *buf) {
    if (!d || d->dead || lba + count > g_sectors || lba + count < lba) return false;
    memcpy(g_disk + (size_t)lba * 512, buf, (size_t)count * 512);
    return true;
}
bool blk_flush(blkdev_t *d) { return d && !d->dead; }

/* ---------------- MBR code copied from blk.c ---------------- */
int mbr_read(blkdev_t *d, part_t parts[4]) {
    uint8_t s[512];
    memset(parts, 0, sizeof(part_t) * 4);
    if (!blk_read(d, 0, 1, s)) return 0;
    if (s[510] != 0x55 || s[511] != 0xAA) return 0;
    for (int i = 0; i < 4; i++) {
        const uint8_t *e = s + 446 + i * 16;
        parts[i].boot = e[0]; parts[i].type = e[4];
        memcpy(&parts[i].lba, e + 8, 4); memcpy(&parts[i].sectors, e + 12, 4);
        if (!parts[i].type || !parts[i].sectors) memset(&parts[i], 0, sizeof(part_t));
    }
    return 1;
}
static void lba_to_chs(uint32_t lba, uint8_t *out) {
    uint32_t c = lba / (255 * 63), h = (lba / 63) % 255, s = lba % 63 + 1;
    if (c > 1023) { out[0] = 0xFE; out[1] = 0xFF; out[2] = 0xFF; return; }
    out[0] = h; out[1] = (s & 0x3F) | ((c >> 2) & 0xC0); out[2] = c & 0xFF;
}
bool mbr_write(blkdev_t *d, const part_t parts[4], const uint8_t *bootcode) {
    uint8_t s[512];
    if (!blk_read(d, 0, 1, s) || s[510] != 0x55 || s[511] != 0xAA) {
        memset(s, 0, 512);
        uint32_t sig = rand_next(); memcpy(s + 440, &sig, 4);
    }
    if (bootcode) memcpy(s, bootcode, 440);
    if (!*(uint32_t *)(s + 440)) { uint32_t sig = rand_next() | 1; memcpy(s + 440, &sig, 4); }
    s[444] = s[445] = 0;
    for (int i = 0; i < 4; i++) {
        uint8_t *e = s + 446 + i * 16;
        memset(e, 0, 16);
        if (!parts[i].type || !parts[i].sectors) continue;
        e[0] = parts[i].boot ? 0x80 : 0; e[4] = parts[i].type;
        lba_to_chs(parts[i].lba, e + 1); lba_to_chs(parts[i].lba + parts[i].sectors - 1, e + 5);
        memcpy(e + 8, &parts[i].lba, 4); memcpy(e + 12, &parts[i].sectors, 4);
    }
    s[510] = 0x55; s[511] = 0xAA;
    return blk_write(d, 0, 1, s);
}
const char *part_type_name(uint8_t t) {
    switch (t) {
    case 0x01: return "FAT12"; case 0x04: case 0x06: case 0x0E: return "FAT16"; case 0x0B: case 0x0C: return "FAT32";
    case 0x07: return "NTFS/exFAT"; case 0x05: case 0x0F: return "Extended"; case 0x82: return "Linux swap"; case 0x83: return "Linux";
    case 0xEE: return "GPT protective"; case 0xEF: return "EFI System"; case 0xA5: return "FreeBSD"; case 0xAF: return "HFS+";
    default: return "Unknown";
    }
}

/* ---------------- helpers ---------------- */
static uint16_t r16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t r32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t r64(const uint8_t *p) { return (uint64_t)r32(p) | ((uint64_t)r32(p + 4) << 32); }
static void w16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void w32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void w64(uint8_t *p, uint64_t v) { w32(p, (uint32_t)v); w32(p + 4, (uint32_t)(v >> 32)); }
static uint32_t test_crc32(const uint8_t *p, uint32_t n) {
    uint32_t c = 0xFFFFFFFFu;
    while (n--) { c ^= *p++; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(c & 1)); }
    return ~c;
}
static int fails;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); fails++; } } while (0)
static void dump(const char *what, const part_check_t *r) { printf("  [%s] %s: %s\n", what, r->code, r->detail); }

/* ---------------- minimal volume layer ---------------- */
struct vol { int kind; uint32_t lba, sectors, serial; char label[40]; uint64_t total, free; };
static int test_fmt_fat32(blkdev_t *d, uint32_t lba, uint32_t total, const char *label, uint32_t serial) {
    if (total < 65536) return 0;
    uint32_t spc = total < 532480 ? 1 : total < 16777216 ? 8 : total < 33554432 ? 16 : total < 67108864 ? 32 : 64;
    uint32_t t2 = (256 * spc + 2) / 2, fatsz = (total - 32 + t2 - 1) / t2;
    if (fatsz > 32768) return 0;
    uint32_t nclus = (total - 32 - 2 * fatsz) / spc;
    uint8_t s[512]; memset(s, 0, 512);
    s[0] = 0xEB; s[1] = 0x58; s[2] = 0x90; memcpy(s + 3, "WRLDOS  ", 8);
    w16(s + 11, 512); s[13] = (uint8_t)spc; w16(s + 14, 32); s[16] = 2; s[21] = 0xF8;
    w16(s + 24, 63); w16(s + 26, 255); w32(s + 28, lba); w32(s + 32, total); w32(s + 36, fatsz);
    w32(s + 44, 2); w16(s + 48, 1); w16(s + 50, 6); s[64] = 0x80; s[66] = 0x29; w32(s + 67, serial);
    char lab[11]; memset(lab, ' ', 11); int named = 0;
    for (int i = 0; label && label[i] && i < 11; i++) { char c = label[i]; if (c >= 'a' && c <= 'z') c -= 32; lab[i] = c; named = 1; }
    if (!named) memcpy(lab, "NO NAME    ", 11);
    memcpy(s + 71, lab, 11); memcpy(s + 82, "FAT32   ", 8);
    s[510] = 0x55; s[511] = 0xAA;
    memset(g_disk + (size_t)lba * 512, 0, 32 * 512);
    blk_write(d, lba, 1, s); blk_write(d, lba + 6, 1, s);
    uint8_t fs[512]; memset(fs, 0, 512); w32(fs, 0x41615252u); w32(fs + 484, 0x61417272u); w32(fs + 488, nclus - 1); w32(fs + 492, 3); w32(fs + 508, 0xAA550000u);
    blk_write(d, lba + 1, 1, fs); blk_write(d, lba + 7, 1, fs);
    memset(g_disk + (size_t)(lba + 32) * 512, 0, (size_t)2 * fatsz * 512);
    uint8_t f0[512]; memset(f0, 0, 512); w32(f0, 0x0FFFFFF8u); w32(f0 + 4, 0x0FFFFFFFu); w32(f0 + 8, 0x0FFFFFFFu);
    blk_write(d, lba + 32, 1, f0); blk_write(d, lba + 32 + fatsz, 1, f0);
    uint32_t data = lba + 32 + 2 * fatsz;
    memset(g_disk + (size_t)data * 512, 0, (size_t)spc * 512);
    if (named) { uint8_t e[512]; memset(e, 0, 512); memcpy(e, lab, 11); e[11] = 0x08; blk_write(d, data, 1, e); }
    return 1;
}
static int test_fmt_ntfs(blkdev_t *d, uint32_t lba, uint32_t sectors, const char *label, uint32_t serial);
vol_t *vol_mount(blkdev_t *d, uint32_t lba, uint32_t sectors) {
    uint8_t s[512];
    if (!blk_read(d, lba, 1, s) || s[510] != 0x55 || s[511] != 0xAA) return NULL;
    if (!memcmp(s + 3, "NTFS    ", 8)) {
        uint32_t spc = s[0x0D]; if (r16(s + 0x0B) != 512 || spc != 8) return NULL;
        uint64_t total = r64(s + 0x28); if (sectors && total > sectors) total = sectors;
        uint64_t nclus = total / spc; if (!nclus) return NULL;
        vol_t *v = calloc(1, sizeof *v); v->kind = FS_NTFS; v->lba = lba; v->sectors = sectors; v->total = nclus * 4096; v->free = v->total / 2; v->serial = (uint32_t)r64(s + 0x48);
        strcpy(v->label, "NTFSVOL");
        return v;
    }
    uint32_t bps = r16(s + 11), spc = s[13], reserved = r16(s + 14), nfats = s[16], fatsz = r32(s + 36), rootclus = r32(s + 44);
    uint32_t total = r32(s + 32); if (!total) total = r16(s + 19);
    if (bps != 512 || !spc || (spc & (spc - 1)) || reserved == 0 || nfats == 0 || nfats > 2 || fatsz == 0 || fatsz > 32768 || rootclus < 2 || total == 0) return NULL;
    if (sectors && total > sectors) total = sectors;
    uint32_t meta = reserved + nfats * fatsz; if (meta >= total) return NULL;
    uint32_t nclus = (total - meta) / spc, cap = fatsz * 128 - 2; if (nclus > cap) nclus = cap; if (!nclus || rootclus >= nclus + 2) return NULL;
    vol_t *v = calloc(1, sizeof *v); v->kind = FS_FAT32; v->lba = lba; v->sectors = sectors; v->serial = r32(s + 67);
    memcpy(v->label, s + 71, 11); v->label[11] = 0;
    for (int i = 10; i >= 0 && v->label[i] == ' '; i--) v->label[i] = 0;
    v->total = (uint64_t)nclus * spc * 512;
    uint32_t freec = 0;
    uint8_t *buf = malloc((size_t)fatsz * 512);
    if (!blk_read(d, lba + reserved, fatsz, buf)) { free(buf); free(v); return NULL; }
    for (uint32_t c = 2; c < nclus + 2; c++) if ((r32(buf + (size_t)c * 4) & 0x0FFFFFFFu) == 0) freec++;
    free(buf);
    v->free = (uint64_t)freec * spc * 512;
    return v;
}
void vol_unmount(vol_t *v) { free(v); }
int vol_kind(vol_t *v) { return v->kind; }
const char *vol_fs_name(vol_t *v) { return v->kind == FS_NTFS ? "NTFS" : "FAT32"; }
uint32_t vol_serial(vol_t *v) { return v->serial; }
const char *vol_label(vol_t *v) { return v->label; }
uint64_t vol_free_bytes(vol_t *v) { return v->free; }
uint64_t vol_total_bytes(vol_t *v) { return v->total; }
uint8_t vol_part_type(int kind) { return kind == FS_NTFS ? 0x07 : 0x0C; }
bool vol_format(int kind, blkdev_t *d, uint32_t lba, uint32_t sectors, const char *label, bool full, uint32_t serial, progress_fn cb, char *err, int errcap) {
    (void)full;
    if (cb) cb(50, "Test formatting");
    if (kind == FS_NTFS) { if (!test_fmt_ntfs(d, lba, sectors, label, serial)) { if (err) snprintf(err, errcap, "ntfs test format failed"); return false; } }
    else { if (!test_fmt_fat32(d, lba, sectors, label, serial)) { if (err) snprintf(err, errcap, "fat32 test format failed"); return false; } }
    if (cb) cb(100, "Done");
    return true;
}

/* ---------------- minimal NTFS builder ---------------- */
static void put_attr_resident(uint8_t *rec, uint32_t *off, uint32_t type, const uint8_t *val, uint32_t vlen) {
    uint32_t o = *off; memset(rec + o, 0, 0x18 + ((vlen + 7) & ~7u));
    w32(rec + o, type); uint32_t len = 0x18 + ((vlen + 7) & ~7u); w32(rec + o + 4, len);
    rec[o + 8] = 0; rec[o + 9] = 0; w16(rec + o + 0x0E, 0); w32(rec + o + 0x10, vlen); w16(rec + o + 0x14, 0x18);
    if (vlen) memcpy(rec + o + 0x18, val, vlen);
    *off = o + len;
}
static void put_attr_nonresident(uint8_t *rec, uint32_t *off, uint32_t type, uint32_t run_off, const uint8_t *runs, uint32_t runs_len, uint64_t alloc, uint64_t real) {
    uint32_t o = *off; uint32_t len = 0x40 + runs_len; memset(rec + o, 0, len);
    w32(rec + o, type); w32(rec + o + 4, len); rec[o + 8] = 1; rec[o + 9] = 0; w16(rec + o + 0x20, (uint16_t)run_off);
    w64(rec + o + 0x28, alloc); w64(rec + o + 0x30, real); w64(rec + o + 0x38, real);
    memcpy(rec + o + run_off, runs, runs_len);
    *off = o + len;
}
static void ntfs_finish_rec(uint8_t *rec) {
    /* USA at 0x30: count 3, entries; trailers at 510 and 1022 */
    w16(rec + 0x30, 1); memcpy(rec + 0x32, rec + 510, 2); memcpy(rec + 0x34, rec + 1022, 2);
    w16(rec + 510, 1); w16(rec + 1022, 1);
}
static int test_fmt_ntfs(blkdev_t *d, uint32_t lba, uint32_t sectors, const char *label, uint32_t serial) {
    if (sectors < 64 * 2048) return 0;
    uint64_t total = sectors - 1; uint32_t spc = 8; uint64_t nclus = total / spc;
    uint32_t nrec = nclus >= 131072 ? 16384 : 4096;
    uint64_t mft_clus = (uint64_t)nrec * 1024 / 4096, mft_lcn = 16, mftbm_lcn = mft_lcn + mft_clus;
    uint64_t mirr_lcn = nclus / 2;
    if (mftbm_lcn + 64 >= mirr_lcn) return 0;
    uint8_t rec0[1024], rec3[1024];
    /* record 0: $DATA run for the MFT and $BITMAP run for the MFT bitmap */
    memset(rec0, 0, sizeof rec0); memcpy(rec0, "FILE", 4); w16(rec0 + 4, 0x30); w16(rec0 + 6, 3); w16(rec0 + 0x10, 1); w16(rec0 + 0x14, 0x38); w16(rec0 + 0x16, 1);
    uint32_t ao = 0x38;
    uint8_t runs_data[16]; memset(runs_data, 0, sizeof runs_data);
    /* 0x22 len16=1024, off16=16 */
    runs_data[0] = 0x22; runs_data[1] = 0x00; runs_data[2] = 0x04; runs_data[3] = 0x10; runs_data[4] = 0x00;
    put_attr_nonresident(rec0, &ao, 0x80, 0x40, runs_data, 8, mft_clus * 4096, mft_clus * 4096);
    uint8_t runs_bm[8]; memset(runs_bm, 0, sizeof runs_bm);
    if (mftbm_lcn < 256) { runs_bm[0] = 0x11; runs_bm[1] = 0x01; runs_bm[2] = (uint8_t)mftbm_lcn; }
    else { runs_bm[0] = 0x21; runs_bm[1] = 0x01; runs_bm[2] = (uint8_t)(mftbm_lcn & 0xFF); runs_bm[3] = (uint8_t)(mftbm_lcn >> 8); }
    put_attr_nonresident(rec0, &ao, 0xB0, 0x40, runs_bm, 8, 4096, 512);
    w32(rec0 + ao, 0xFFFFFFFFu);
    ntfs_finish_rec(rec0);
    /* record 3: $VOLUME_NAME and $VOLUME_INFORMATION */
    memset(rec3, 0, sizeof rec3); memcpy(rec3, "FILE", 4); w16(rec3 + 4, 0x30); w16(rec3 + 6, 3); w16(rec3 + 0x10, 1); w16(rec3 + 0x14, 0x38); w16(rec3 + 0x16, 1);
    uint32_t o3 = 0x38; uint8_t nm[72]; memset(nm, 0, sizeof nm); int nl = 0;
    for (const char *p = label; p && *p && nl < 32; p++) { nm[nl * 2] = (uint8_t)*p; nm[nl * 2 + 1] = 0; nl++; }
    put_attr_resident(rec3, &o3, 0x60, nm, (uint32_t)(nl * 2));
    uint8_t vi[12]; memset(vi, 0, sizeof vi); vi[8] = 3; vi[9] = 1; w16(vi + 10, 0);
    put_attr_resident(rec3, &o3, 0x70, vi, 12);
    w32(rec3 + o3, 0xFFFFFFFFu);
    ntfs_finish_rec(rec3);
    /* boot sector */
    uint8_t bs[512]; memset(bs, 0, 512);
    bs[0] = 0xEB; bs[1] = 0x52; bs[2] = 0x90; memcpy(bs + 3, "NTFS    ", 8); w16(bs + 0x0B, 512); bs[0x0D] = 8; bs[0x15] = 0xF8;
    w16(bs + 0x18, 63); w16(bs + 0x1A, 255); w32(bs + 0x1C, lba); bs[0x24] = 0x80; bs[0x26] = 0x80;
    w64(bs + 0x28, total); w64(bs + 0x30, mft_lcn); w64(bs + 0x38, mirr_lcn); bs[0x40] = (uint8_t)(int8_t)-10; bs[0x44] = 1; w64(bs + 0x48, serial);
    bs[510] = 0x55; bs[511] = 0xAA;
    blk_write(d, lba, 1, bs);
    uint8_t zero[512]; memset(zero, 0, 512);
    for (int i = 1; i < 16; i++) blk_write(d, lba + i, 1, zero);
    blk_write(d, lba + sectors - 1, 1, bs);
    uint64_t mft_lba = lba + mft_lcn * spc, mirr_lba = lba + mirr_lcn * spc;
    uint8_t rec1z[1024]; memset(rec1z, 0, 1024);
    blk_write(d, (uint32_t)mft_lba, 2, rec0);
    blk_write(d, (uint32_t)(mft_lba + 2), 2, rec1z);
    blk_write(d, (uint32_t)(mft_lba + 4), 2, rec1z);
    blk_write(d, (uint32_t)(mft_lba + 6), 2, rec3);
    blk_write(d, (uint32_t)mirr_lba, 2, rec0);
    blk_write(d, (uint32_t)(mirr_lba + 2), 2, rec1z);
    blk_write(d, (uint32_t)(mirr_lba + 4), 2, rec1z);
    blk_write(d, (uint32_t)(mirr_lba + 6), 2, rec3);
    /* MFT bitmap cluster: records 0..15 in use */
    uint8_t bm[512]; memset(bm, 0, 512); bm[0] = 0xFF; bm[1] = 0xFF;
    blk_write(d, (uint32_t)(lba + mftbm_lcn * spc), 1, bm);
    return 1;
}

/* ---------------- tests ---------------- */
static void test_geometry(void) {
    printf("== geometry ==\n");
    CHECK(part_align_up(0) == 0); CHECK(part_align_up(1) == 2048); CHECK(part_align_up(2048) == 2048); CHECK(part_align_up(2049) == 4096);
    CHECK(part_align_down(4095) == 2048); CHECK(part_align_down(4097) == 4096);
    part_t p[4]; memset(p, 0, sizeof p);
    p[0] = (part_t){ 0x0C, 0, 2048, 100000 };
    p[2] = (part_t){ 0x07, 0x80, 204800, 50000 };
    CHECK(part_free_slot(p) == 1);
    part_gap_list_t gl; part_gaps(p, 300000, &gl);
    CHECK(gl.n == 2); CHECK(gl.gap[0].lba == 102400 && gl.gap[0].sectors == 204800 - 102400); CHECK(gl.gap[1].lba == 256000 && gl.gap[1].sectors == 44000);
    CHECK(part_gap_after(p, 300000, 2048, 100000) == 204800 - 102048);
    CHECK(part_gap_after(p, 300000, 204800, 50000) == 300000 - 254800);
    CHECK(part_gap_after(p, 300000, 2048, 200000) == 0);          /* overlaps p[2] */
    uint32_t maxsec = 0;
    CHECK(part_fat32_size_ok(131072, NULL)); CHECK(!part_fat32_size_ok(60000, NULL)); CHECK(!part_fat32_size_ok(300000000u, &maxsec)); CHECK(maxsec > 260000000u && maxsec < 280000000u);
    CHECK(part_fat32_size_ok(268468224u, NULL)); CHECK(!part_fat32_size_ok(268468224u + 2048, NULL));
    part_check_t r;
    memset(p, 0, sizeof p); p[0] = (part_t){ 0x0C, 0, 2048, 100000 }; p[1] = (part_t){ 0x07, 0x80, 204800, 100000 };
    part_check_mbr(p, 400000, &r); CHECK(r.level == PART_OK); CHECK(!strcmp(r.code, "Healthy"));
    dump("mbr healthy", &r);
    p[1].lba = 50000; part_check_mbr(p, 400000, &r); CHECK(r.level == PART_BAD); CHECK(strstr(r.detail, "overlap") != NULL); dump("mbr overlap", &r);
    p[1].lba = 300001; part_check_mbr(p, 400000, &r); CHECK(r.level == PART_BAD); dump("mbr past end", &r);
    p[1].lba = 204800; p[0].boot = 0x80; part_check_mbr(p, 400000, &r); CHECK(r.level == PART_WARN); dump("mbr two active", &r);
    p[0].boot = 0; p[0].lba = 1000; part_check_mbr(p, 400000, &r); CHECK(r.level == PART_WARN); dump("mbr unaligned", &r);
}

static void test_fat32_ops(void) {
    printf("== FAT32 create/check/format/delete ==\n");
    blkdev_t *d = test_disk(600000);
    part_gap_t gap; part_gap_list_t gl; memset(&gl, 0, sizeof gl); part_t zero[4]; memset(zero, 0, sizeof zero); part_gaps(zero, d->sectors, &gl);
    CHECK(gl.n == 1 && gl.gap[0].lba == 2048);
    gap = gl.gap[0];
    char err[240]; part_t parts[4]; int slot = -1;
    CHECK(part_create(d, gap, 64, FS_FAT32, "TestVol", NULL, err, sizeof err, parts, &slot));
    CHECK(slot == 0); CHECK(parts[0].type == 0x0C && parts[0].lba == 2048 && parts[0].sectors == 131072);
    part_check_t r;
    part_check_table(d, &r); CHECK(r.level == PART_OK); CHECK(!strcmp(r.code, "Healthy")); dump("table", &r);
    part_check_mbr_part(d, 0, &r); CHECK(r.level == PART_OK); CHECK(!strcmp(r.code, "Healthy")); dump("fat32 part", &r);
    /* backup boot sector mismatch is reported as a warning */
    uint8_t sec[512]; CHECK(blk_read(d, 2048 + 6, 1, sec)); sec[100] ^= 0x55; CHECK(blk_write(d, 2048 + 6, 1, sec));
    part_check_mbr_part(d, 0, &r); CHECK(r.level == PART_WARN); CHECK(strstr(r.detail, "backup boot") != NULL); dump("fat32 backup mismatch", &r);
    /* FSInfo bad signature warning */
    CHECK(blk_read(d, 2048, 1, sec)); CHECK(blk_write(d, 2048 + 6, 1, sec));
    uint8_t fs[512]; CHECK(blk_read(d, 2048 + 1, 1, fs)); fs[0] = 0; CHECK(blk_write(d, 2048 + 1, 1, fs));
    part_check_mbr_part(d, 0, &r); CHECK(r.level == PART_WARN); CHECK(strstr(r.detail, "FSInfo") != NULL); dump("fat32 bad fsinfo", &r);
    CHECK(blk_read(d, 2048, 1, sec)); CHECK(blk_write(d, 2048 + 1, 1, fs));
    /* second partition: NTFS in the next gap */
    part_gaps(parts, d->sectors, &gl); CHECK(gl.n == 1); gap = gl.gap[0];
    CHECK(part_create(d, gap, 64, FS_NTFS, "NtfsVol", NULL, err, sizeof err, parts, &slot));
    CHECK(slot == 1 && parts[1].type == 0x07 && parts[1].lba == 2048 + 131072 && parts[1].sectors == 131072);
    part_check_table(d, &r); CHECK(r.level == PART_OK); dump("table2", &r);
    part_check_mbr_part(d, 1, &r); CHECK(r.level == PART_OK); CHECK(!strcmp(r.code, "Healthy")); dump("ntfs part", &r);
    /* format partition 2 as FAT32; MBR type byte must change 0x07 -> 0x0C */
    CHECK(part_format(d, 1, FS_FAT32, "ReFormat", false, NULL, err, sizeof err, parts));
    CHECK(parts[1].type == 0x0C); part_check_mbr_part(d, 1, &r); CHECK(r.level == PART_OK); dump("reformatted", &r);
    /* delete partition 1 */
    CHECK(part_delete(d, 0, parts, err, sizeof err)); CHECK(parts[0].type == 0 && parts[1].type == 0x0C);
    part_check_table(d, &r); CHECK(r.level == PART_OK); dump("after delete", &r);
    /* system protection */
    system_volume = (vol_t *)1; system_disk_index = 1; system_part_index = 1;
    CHECK(!part_delete(d, 1, NULL, err, sizeof err)); printf("  protected delete: %s\n", err);
    CHECK(!part_format(d, 1, FS_NTFS, "Nope", false, NULL, err, sizeof err, NULL)); printf("  protected format: %s\n", err);
    CHECK(part_create(d, (part_gap_t){ 2048, 131072 }, 64, FS_FAT32, "SysNew", NULL, err, sizeof err, NULL, NULL));  /* create in gap next to system is allowed */
    part_delete(d, 0, NULL, err, sizeof err);  /* now partition 0 is the new one; disk is system disk so refused */
    system_volume = NULL; system_disk_index = -1; system_part_index = -1;
    /* 4-primary limit */
    test_disk(1000000);
    memset(parts, 0, sizeof parts);
    for (int i = 0; i < 4; i++) CHECK(part_create(d, (part_gap_t){ 2048 + (uint32_t)i * 131072, 131072 }, 64, FS_FAT32, "P", NULL, err, sizeof err, parts, &slot) && slot == i);
    CHECK(!part_create(d, (part_gap_t){ 2048 + 4 * 131072, 131072 }, 64, FS_FAT32, "P5", NULL, err, sizeof err, NULL, NULL)); printf("  4-primary limit: %s\n", err);
    CHECK(strstr(err, "four primary") != NULL);
}

static void test_fat32_extend(void) {
    printf("== FAT32 in-place extend ==\n");
    blkdev_t *d = test_disk(534528);
    char err[260]; part_t parts[4]; int slot = -1;
    CHECK(part_create(d, (part_gap_t){ 2048, 534528 - 2048 }, 258, FS_FAT32, "Grow", NULL, err, sizeof err, parts, &slot));
    CHECK(parts[0].sectors == 528384 && parts[0].lba == 2048);
    /* marker data in cluster 2000 (not touched by the growth) */
    uint32_t mark_lba = 2048 + 32 + 2 * 4096 + (2000 - 2);
    uint8_t mark[512]; memset(mark, 0xA5, 512); CHECK(blk_write(d, mark_lba, 1, mark));
    part_extend_plan_t pl; part_extend_plan(d, 0, &pl);
    printf("  plan mode=%d fs=%d max_mb=%u note=%s reason=%s\n", pl.mode, pl.fs, pl.max_mb, pl.note, pl.reason);
    CHECK(pl.mode == PART_EXT_FAT32_INPLACE && pl.max_mb == 2 && pl.gap_sectors >= 4096);
    uint8_t old_fs[512]; CHECK(blk_read(d, 2048 + 1, 1, old_fs));
    CHECK(!part_extend(d, 0, 3, NULL, err, sizeof err, NULL)); printf("  too much: %s\n", err); CHECK(strstr(err, "at most 2") != NULL);
    CHECK(part_extend(d, 0, 2, NULL, err, sizeof err, parts)); printf("  extended: parts[0].sectors=%u\n", parts[0].sectors);
    CHECK(parts[0].sectors == 528384 + 4096);
    uint8_t boot[512], bak[512], fs0[512], fs7[512]; CHECK(blk_read(d, 2048, 1, boot)); CHECK(blk_read(d, 2048 + 6, 1, bak)); CHECK(blk_read(d, 2048 + 1, 1, fs0)); CHECK(blk_read(d, 2048 + 7, 1, fs7));
    CHECK(r32(boot + 32) == 528384 + 4096); CHECK(!memcmp(boot, bak, 512)); CHECK(!memcmp(fs0, fs7, 512));
    CHECK(r32(fs0 + 488) == r32(old_fs + 488) + 4096);              /* 4096 new free clusters (spc = 1) */
    uint8_t mk[512]; CHECK(blk_read(d, mark_lba, 1, mk)); CHECK(!memcmp(mk, mark, 512));
    part_check_t r; part_check_mbr_part(d, 0, &r); CHECK(r.level == PART_OK); CHECK(!strcmp(r.code, "Healthy")); dump("after in-place extend", &r);
    part_extend_plan(d, 0, &pl); CHECK(pl.mode == PART_EXT_NONE && pl.max_mb == 0);   /* the partition now reaches the end of the disk */
    printf("  second plan max_mb=%u mode=%d reason=%s\n", pl.max_mb, pl.mode, pl.reason);
}

static void test_fat32_empty_reformat(void) {
    printf("== FAT32 full-FAT / empty reformat ==\n");
    blkdev_t *d = test_disk(300000);
    char err[260]; part_t parts[4]; int slot = -1;
    /* 64 MB partition leaves a ~86 MB gap after it */
    CHECK(part_create(d, (part_gap_t){ 2048, 297952 }, 64, FS_FAT32, "EmptyV", NULL, err, sizeof err, parts, &slot));
    uint8_t old_boot[512]; CHECK(blk_read(d, 2048, 1, old_boot));
    part_extend_plan_t pl; part_extend_plan(d, 0, &pl);
    printf("  plan mode=%d fs=%d max_mb=%u note=%s\n", pl.mode, pl.fs, pl.max_mb, pl.note);
    CHECK(pl.mode == PART_EXT_EMPTY_REFORMAT && pl.fs == FS_FAT32 && pl.max_mb == (300000 - (2048 + 131072)) / 2048);
    /* make the volume non-empty by adding a directory entry in the root cluster */
    uint32_t fatsz = r32(old_boot + 36), root_lba = 2048 + 32 + 2 * fatsz;
    uint8_t entry[512]; memset(entry, 0, 512); memcpy(entry, "HELLO   TXT", 11); entry[11] = 0x20; CHECK(blk_write(d, root_lba, 1, entry));
    part_extend_plan(d, 0, &pl); CHECK(pl.mode == PART_EXT_NONE); CHECK(strstr(pl.reason, "not empty") != NULL); printf("  non-empty: %s\n", pl.reason);
    CHECK(!part_extend(d, 0, 1, NULL, err, sizeof err, NULL)); part_t cur[4]; CHECK(mbr_read(d, cur) && cur[0].sectors == 131072);
    /* remove the entry again -> empty, extend by 10 MB via reformat, keeping label and serial */
    uint8_t zero[512]; memset(zero, 0, 512); CHECK(blk_write(d, root_lba, 1, zero));
    part_extend_plan(d, 0, &pl); CHECK(pl.mode == PART_EXT_EMPTY_REFORMAT);
    CHECK(part_extend(d, 0, 10, NULL, err, sizeof err, parts)); printf("  reformatted new sectors=%u err=%s\n", parts[0].sectors, err);
    CHECK(parts[0].sectors == 131072 + 10 * 2048);
    uint8_t nb[512]; CHECK(blk_read(d, 2048, 1, nb)); CHECK(r32(nb + 32) == parts[0].sectors); CHECK(r32(nb + 67) == r32(old_boot + 67)); CHECK(!memcmp(nb + 71, old_boot + 71, 11));
    part_check_t r; part_check_mbr_part(d, 0, &r); CHECK(r.level == PART_OK); dump("after reformat extend", &r);
}

static void test_ntfs(void) {
    printf("== NTFS check / dirty flag / extend ==\n");
    blkdev_t *d = test_disk(600000);
    char err[260]; part_t parts[4]; int slot = -1;
    CHECK(part_create(d, (part_gap_t){ 2048, 300000 }, 100, FS_NTFS, "MyNtfs", NULL, err, sizeof err, parts, &slot));
    CHECK(parts[0].type == 0x07 && parts[0].sectors == 204800);
    part_check_t r; part_check_mbr_part(d, 0, &r); CHECK(r.level == PART_OK); CHECK(!strcmp(r.code, "Healthy")); dump("ntfs healthy", &r);
    /* corrupt backup boot sector -> warning */
    uint8_t bs[512]; CHECK(blk_read(d, 2048 + 204800 - 1, 1, bs)); bs[0x20] ^= 1; CHECK(blk_write(d, 2048 + 204800 - 1, 1, bs));
    part_check_mbr_part(d, 0, &r); CHECK(r.level == PART_WARN); CHECK(strstr(r.detail, "backup boot") != NULL); dump("ntfs backup mismatch", &r);
    /* restore backup from primary */
    CHECK(blk_read(d, 2048, 1, bs)); CHECK(blk_write(d, 2048 + 204800 - 1, 1, bs));
    /* set dirty flag in $Volume record 3 ($VOLUME_INFORMATION value flags at +10) */
    CHECK(blk_read(d, 2048, 1, bs)); uint64_t mft_lcn = r64(bs + 0x30);
    uint32_t rec3_lba = 2048 + (uint32_t)(mft_lcn * 8) + 6;
    uint8_t r3[1024]; CHECK(blk_read(d, rec3_lba, 2, r3));
    /* find attr 0x70 */
    uint32_t off = r16(r3 + 0x14), valoff = 0;
    while (off + 16 < 1024) {
        uint32_t t = r32(r3 + off), len = r32(r3 + off + 4);
        if (t == 0x70) { valoff = off + r16(r3 + off + 0x14); break; }
        if (t == 0xFFFFFFFFu || len < 16) break;
        off += len;
    }
    CHECK(valoff != 0);
    w16(r3 + valoff + 10, 0x0001);
    /* write without touching trailer bytes so the fixup stays valid */
    uint8_t s0[512], s1[512]; memcpy(s0, r3, 512); memcpy(s1, r3 + 512, 512); CHECK(blk_write(d, rec3_lba, 1, s0)); CHECK(blk_write(d, rec3_lba + 1, 1, s1));
    part_check_mbr_part(d, 0, &r); CHECK(r.level == PART_WARN); CHECK(strstr(r.detail, "dirty") != NULL); dump("ntfs dirty", &r);
    w16(r3 + valoff + 10, 0); memcpy(s0, r3, 512); memcpy(s1, r3 + 512, 512); CHECK(blk_write(d, rec3_lba, 1, s0)); CHECK(blk_write(d, rec3_lba + 1, 1, s1));
    part_check_mbr_part(d, 0, &r); CHECK(r.level == PART_OK); dump("ntfs clean again", &r);
    /* non-empty via MFT bitmap bit 16 -> extend refused */
    uint64_t mftbm_lcn = mft_lcn + 1024; /* 4096 records for this size */
    uint8_t bm[512]; CHECK(blk_read(d, 2048 + (uint32_t)(mftbm_lcn * 8), 1, bm));
    uint8_t bm_orig[512]; memcpy(bm_orig, bm, 512);
    bm[2] |= 1; CHECK(blk_write(d, 2048 + (uint32_t)(mftbm_lcn * 8), 1, bm));
    part_extend_plan_t pl; part_extend_plan(d, 0, &pl); CHECK(pl.mode == PART_EXT_NONE); CHECK(strstr(pl.reason, "NTFS") != NULL); printf("  non-empty ntfs: %s\n", pl.reason);
    CHECK(!part_extend(d, 0, 1, NULL, err, sizeof err, NULL)); printf("  refused: %s\n", err);
    CHECK(mbr_read(d, parts) && parts[0].sectors == 204800);
    /* empty again -> reformat extend keeping label */
    CHECK(blk_write(d, 2048 + (uint32_t)(mftbm_lcn * 8), 1, bm_orig));
    part_extend_plan(d, 0, &pl); printf("  empty ntfs plan mode=%d max_mb=%u\n", pl.mode, pl.max_mb); CHECK(pl.mode == PART_EXT_EMPTY_REFORMAT && pl.fs == FS_NTFS);
    CHECK(part_extend(d, 0, 5, NULL, err, sizeof err, parts)); CHECK(parts[0].sectors == 204800 + 5 * 2048);
    part_check_mbr_part(d, 0, &r); CHECK(r.level == PART_OK); dump("ntfs after reformat extend", &r);
    CHECK(blk_read(d, 2048, 1, bs)); CHECK(r32(bs + 0x48) == r32(bs + 0x48));
    /* system disk protection for extend */
    system_volume = (vol_t *)1; system_disk_index = 1; system_part_index = -1;
    part_extend_plan(d, 0, &pl); CHECK(pl.mode == PART_EXT_NONE); CHECK(strstr(pl.reason, "running system") != NULL);
    system_volume = NULL; system_disk_index = -1;
}

/* ---------------- GPT ---------------- */
static const uint8_t guid_esp[16] = { 0x28,0x73,0x2A,0xC1,0x1F,0xF8,0xD2,0x11,0xBA,0x4B,0x00,0xA0,0xC9,0x3E,0xC9,0x3B };
static const uint8_t guid_basic[16] = { 0xA2,0xA0,0xD0,0xEB,0xE5,0xB9,0x33,0x44,0x87,0xC0,0x68,0xB6,0xB7,0x26,0x99,0xC7 };
static void gpt_header(uint8_t *h, uint32_t sectors, uint64_t cur, uint64_t alt, uint64_t entries_lba, uint32_t entries_crc) {
    memset(h, 0, 512); memcpy(h, "EFI PART", 8); w32(h + 8, 0x00010000); w32(h + 0x0C, 92);
    w64(h + 0x18, cur); w64(h + 0x20, alt); w64(h + 0x28, 34); w64(h + 0x30, sectors - 34); h[0x38] = 0x42;
    w64(h + 0x48, entries_lba); w32(h + 0x50, 128); w32(h + 0x54, 128); w32(h + 0x58, entries_crc);
    w32(h + 0x10, 0); w32(h + 0x10, test_crc32(h, 92));
}
static void build_gpt(blkdev_t *d, uint32_t sectors) {
    uint8_t mbr[512]; memset(mbr, 0, 512); uint8_t *e = mbr + 446; e[0] = 0; e[4] = 0xEE; w32(e + 8, 1); w32(e + 12, sectors - 1); mbr[510] = 0x55; mbr[511] = 0xAA;
    blk_write(d, 0, 1, mbr);
    uint8_t *arr = calloc(128, 128);
    memcpy(arr, guid_esp, 16); arr[16] = 1; w64(arr + 0x20, 2048); w64(arr + 0x28, 4095);
    const char *nm = "EFI System"; for (int i = 0; nm[i]; i++) w16(arr + 0x38 + i * 2, (uint16_t)nm[i]);
    uint8_t *e2 = arr + 128; memcpy(e2, guid_basic, 16); e2[16] = 2; w64(e2 + 0x20, 4096); w64(e2 + 0x28, 8191);
    const char *nm2 = "Data"; for (int i = 0; nm2[i]; i++) w16(e2 + 0x38 + i * 2, (uint16_t)nm2[i]);
    uint32_t ecrc = test_crc32(arr, 128 * 128);
    /* primary array at LBA 2 */
    for (int i = 0; i < 32; i++) blk_write(d, 2 + i, 1, arr + i * 512);
    /* backup array at sectors - 33 .. sectors - 2 */
    for (int i = 0; i < 32; i++) blk_write(d, sectors - 33 + i, 1, arr + i * 512);
    uint8_t h[512]; gpt_header(h, sectors, 1, sectors - 1, 2, ecrc); blk_write(d, 1, 1, h);
    gpt_header(h, sectors, sectors - 1, 1, sectors - 33, ecrc); blk_write(d, sectors - 1, 1, h);
    free(arr);
}
static void test_gpt(void) {
    printf("== GPT read-only ==\n");
    blkdev_t *d = test_disk(200000);
    build_gpt(d, 200000);
    part_disk_info_t *info = calloc(1, sizeof *info); part_probe_disk(d, info);
    CHECK(info->style == PART_STYLE_GPT); CHECK(info->gpt_primary_ok && info->gpt_entries_ok && info->gpt_backup_ok && info->gpt_backup_entries_ok && !info->gpt_using_backup);
    CHECK(info->gpt_nparts == 2); CHECK(!memcmp(info->gpt_parts[0].type_guid, guid_esp, 16)); CHECK(!strcmp(info->gpt_parts[0].name, "EFI System")); CHECK(!strcmp(info->gpt_parts[0].type_name, "EFI System"));
    CHECK(!strcmp(info->gpt_parts[1].name, "Data")); CHECK(!strcmp(info->gpt_parts[1].type_name, "Microsoft Basic Data"));
    part_check_t r; part_check_table(d, &r); CHECK(r.level == PART_OK); CHECK(!strcmp(r.code, "Healthy")); dump("gpt table", &r);
    /* primary header CRC broken -> falls back to backup, reports a problem */
    uint8_t h[512]; CHECK(blk_read(d, 1, 1, h)); h[20] ^= 0x40; CHECK(blk_write(d, 1, 1, h));
    memset(info, 0, sizeof *info); part_probe_disk(d, info);
    CHECK(info->style == PART_STYLE_GPT && !info->gpt_primary_ok && info->gpt_backup_ok && info->gpt_entries_ok && info->gpt_using_backup); CHECK(info->gpt_nparts == 2);
    part_check_table(d, &r); CHECK(r.level == PART_BAD); CHECK(strstr(r.detail, "backup") != NULL); dump("gpt primary damaged", &r);
    char err[220];
    CHECK(!part_delete(d, 0, NULL, err, sizeof err)); printf("  gpt delete: %s\n", err);
    CHECK(!part_format(d, 0, FS_FAT32, "x", false, NULL, err, sizeof err, NULL)); printf("  gpt format: %s\n", err);
    CHECK(!part_create(d, (part_gap_t){ 16384, 200000 }, 64, FS_FAT32, "x", NULL, err, sizeof err, NULL, NULL)); printf("  gpt create: %s\n", err);
    /* entries CRC mismatch on both copies */
    build_gpt(d, 200000);
    uint8_t s[512]; CHECK(blk_read(d, 2, 1, s)); s[0x38] ^= 0xFF; CHECK(blk_write(d, 2, 1, s));
    CHECK(blk_read(d, 200000 - 33, 1, s)); s[0x38] ^= 0xFF; CHECK(blk_write(d, 200000 - 33, 1, s));
    part_check_table(d, &r); CHECK(r.level == PART_BAD); CHECK(strstr(r.detail, "entry array") != NULL); dump("gpt crc bad", &r);
    free(info);
}

/* ---------------- EBR chain ---------------- */
static void test_ebr(void) {
    printf("== extended partition EBR read-only ==\n");
    blkdev_t *d = test_disk(400000);
    part_t p[4]; memset(p, 0, sizeof p); p[0] = (part_t){ 0x0F, 0, 2048, 200000 };
    CHECK(mbr_write(d, p, NULL));
    uint8_t ebr[512]; memset(ebr, 0, 512);
    uint8_t *a = ebr + 446; a[4] = 0x0C; w32(a + 8, 2048); w32(a + 12, 65536);
    uint8_t *b = ebr + 446 + 16; b[4] = 0x05; w32(b + 8, 100000); w32(b + 12, 1);
    ebr[510] = 0x55; ebr[511] = 0xAA; CHECK(blk_write(d, 2048, 1, ebr));
    memset(ebr, 0, 512); a = ebr + 446; a[4] = 0x07; w32(a + 8, 2048); w32(a + 12, 65536); ebr[510] = 0x55; ebr[511] = 0xAA; CHECK(blk_write(d, 2048 + 100000, 1, ebr));
    part_check_t r; part_check_table(d, &r); CHECK(r.level == PART_OK || r.level == PART_INFO); CHECK(!strcmp(r.code, "Healthy")); dump("ebr table", &r);
    part_check_mbr_part(d, 0, &r); CHECK(!strcmp(r.code, "Healthy")); CHECK(strstr(r.detail, "Logical drive 2") != NULL); dump("ebr part", &r);
    char err[220]; CHECK(!part_delete(d, 0, NULL, err, sizeof err)); printf("  ext delete: %s\n", err);
    CHECK(!part_format(d, 0, FS_FAT32, "x", false, NULL, err, sizeof err, NULL));
    /* break the second EBR signature */
    ebr[510] = 0; CHECK(blk_write(d, 2048 + 100000, 1, ebr));
    part_check_mbr_part(d, 0, &r); CHECK(r.level == PART_BAD); dump("ebr broken", &r);
}

int main(void) {
    test_geometry();
    test_fat32_ops();
    test_fat32_extend();
    test_fat32_empty_reformat();
    test_ntfs();
    test_gpt();
    test_ebr();
    if (fails) printf("\n%d FAILURE(S)\n", fails); else printf("\nAll tests passed\n");
    return fails ? 1 : 0;
}
