/* SCSI disks behind any host adapter driver (LSI Logic Fusion-MPT, VMware
 * PVSCSI, virtio-scsi): discovery (INQUIRY, REPORT LUNS), capacity, and
 * READ/WRITE(10/16) + SYNCHRONIZE CACHE, UNMAP and WRITE SAME. */
#include "kernel.h"
#include "disk.h"

typedef struct {
    scsi_host_t *h;
    int target, lun;
    bool rw16;
    uint32_t max_ws;       /* maximum WRITE SAME(16) blocks, 0 when not advertised */
    bool lbprz;            /* UNMAP returns zeroed blocks */
} scsi_disk_t;

typedef struct {
    bool valid;
    uint32_t max_ws, max_unmap, max_unmap_descs, granularity, alignment;
} blk_limits_t;

static inline uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static inline uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
static inline void put_be16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v; }
static inline void put_be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static inline void put_be64(uint8_t *p, uint64_t v) { put_be32(p, (uint32_t)(v >> 32)); put_be32(p + 4, (uint32_t)v); }

/* ---- sense decoding: fixed (0x70/0x71) and descriptor (0x72/0x73) format ---- */
static int host_sense_len(const scsi_host_t *h) {
    if (!h || h->sense_len <= 0) return 0;
    return h->sense_len > (int)sizeof h->sense ? (int)sizeof h->sense : h->sense_len;
}
static bool parse_sense(const uint8_t *s, int len, int *key, int *asc, int *ascq) {
    if (!s || len < 1) return false;
    uint8_t rc = s[0] & 0x7F;
    if ((rc == 0x70 || rc == 0x71) && len >= 14) {
        *key = s[2] & 0x0F; *asc = s[12]; *ascq = s[13];
        return true;
    }
    if ((rc == 0x72 || rc == 0x73) && len >= 4) {
        *key = s[1] & 0x0F; *asc = s[2]; *ascq = s[3];
        return true;
    }
    return false;
}
static const char *sense_key_name(int key) {
    switch (key) {
    case 0x0: return "no sense";
    case 0x1: return "recovered error";
    case 0x2: return "not ready";
    case 0x3: return "medium error";
    case 0x4: return "hardware error";
    case 0x5: return "illegal request";
    case 0x6: return "unit attention";
    case 0x7: return "data protect";
    case 0x8: return "blank check";
    case 0x9: return "vendor specific";
    case 0xA: return "copy aborted";
    case 0xB: return "aborted command";
    case 0xC: return "volume overflow";
    case 0xD: return "miscompare";
    case 0xE: return "completed";
    default:  return "unknown sense";
    }
}
static const char *sense_asc_name(int asc) {
    switch (asc) {
    case 0x00: return "no additional sense";
    case 0x04: return "logical unit not ready";
    case 0x1A: return "parameter list length error";
    case 0x20: return "invalid command operation code";
    case 0x21: return "LBA out of range";
    case 0x24: return "invalid field in CDB";
    case 0x25: return "logical unit not supported";
    case 0x26: return "invalid field in parameter list";
    case 0x27: return "write protected";
    case 0x28: return "not ready to ready change";
    case 0x29: return "power on or reset occurred";
    case 0x2A: return "parameters changed";
    case 0x2C: return "command sequence error";
    case 0x3A: return "medium not present";
    case 0x44: return "internal target failure";
    case 0x47: return "SCSI parity error";
    case 0x4B: return "data phase error";
    case 0x50: return "write error";
    default:   return "sense data";
    }
}
static bool sense_text(const scsi_host_t *h, char *out, size_t cap) {
    int key, asc, ascq;
    if (out && cap) out[0] = 0;
    if (!parse_sense(h->sense, host_sense_len(h), &key, &asc, &ascq)) return false;
    if (!out || !cap) return true;
    snprintf(out, cap, "%s (key %d, ASC 0x%02x/0x%02x %s)", sense_key_name(key), key, asc, ascq, sense_asc_name(asc));
    return true;
}
static void scsi_io_fail(blkdev_t *d, scsi_disk_t *s, const char *what, uint64_t blk, uint32_t n, int st) {
    char desc[128];
    if (sense_text(s->h, desc, sizeof desc)) {
        klog("scsi: %s target %d: %s failed at block %llu (%u blocks, status %d: %s)",
             s->h->driver, s->target, what, (unsigned long long)blk, n, st, desc);
        blk_set_error(d, "%s failed at block %llu (%u blocks, status %d): %s",
                      what, (unsigned long long)blk, n, st, desc);
    } else {
        klog("scsi: %s target %d: %s failed at block %llu (%u blocks, status %d)",
             s->h->driver, s->target, what, (unsigned long long)blk, n, st);
        blk_set_error(d, "%s failed at block %llu (%u blocks, status %d)",
                      what, (unsigned long long)blk, n, st);
    }
}
static void probe_fail(scsi_host_t *h, int t, int l, const char *what, int st) {
    char desc[128];
    if (sense_text(h, desc, sizeof desc))
        klog("scsi: %s target %d lun %d: %s failed (status %d: %s)", h->driver, t, l, what, st, desc);
    else
        klog("scsi: %s target %d lun %d: %s failed (status %d)", h->driver, t, l, what, st);
}

/* A command, retried while the device reports BUSY, UNIT ATTENTION, or NOT READY
 * while becoming ready.  Sense is taken from the host adapter's capture buffer. */
static int cmd(scsi_host_t *h, int t, int l, const uint8_t *cdb, int cl, void *buf, uint32_t len, int dir, uint32_t *retries) {
    int busy = 0, ua = 0, nosense = 0;
    for (;;) {
        memset(h->sense, 0, sizeof h->sense);
        h->sense_len = 0;
        int st = h->exec(h, t, l, cdb, cl, buf, len, dir);
        if (st != 2 && st != 8) return st;                /* not CHECK CONDITION / BUSY */
        if (st == 8) {
            if (++busy >= 6) return st;
            if (retries) (*retries)++;
            task_sleep(5);
            continue;
        }
        int key, asc, ascq;
        if (!parse_sense(h->sense, host_sense_len(h), &key, &asc, &ascq)) {
            /* simple adapters that do not capture sense: give it one more try */
            if (nosense >= 1) return st;
            nosense++;
            if (retries) (*retries)++;
            task_sleep(5);
            continue;
        }
        if (key == 6 || (key == 2 && asc == 0x04)) {
            if (++ua >= 6) return st;
            if (retries) (*retries)++;
            task_sleep(10);
            continue;
        }
        return st;                                        /* medium/illegal/hardware errors are final */
    }
}

static bool sd_rw(blkdev_t *d, uint64_t blk, uint32_t n, void *buf, bool write) {
    scsi_disk_t *s = d->priv;
    uint8_t cdb[16] = { 0 };
    int cl;
    if (s->rw16 || blk > 0xFFFFFFFFull || (uint64_t)n > 0xFFFFFFFFull - blk) {
        cdb[0] = write ? 0x8A : 0x88;
        put_be32(cdb + 2, (uint32_t)(blk >> 32)); put_be32(cdb + 6, (uint32_t)blk);
        put_be32(cdb + 10, n);
        cl = 16;
    } else {
        cdb[0] = write ? 0x2A : 0x28;
        put_be32(cdb + 2, (uint32_t)blk);
        cdb[7] = n >> 8; cdb[8] = n;
        cl = 10;
    }
    int st = cmd(s->h, s->target, s->lun, cdb, cl, buf, n * d->bsize, write ? 2 : 1, &d->info.retries);
    if (st) { scsi_io_fail(d, s, write ? "write" : "read", blk, n, st); return false; }
    return true;
}
static bool sd_read(blkdev_t *d, uint64_t blk, uint32_t n, void *buf) { return sd_rw(d, blk, n, buf, false); }
static bool sd_write(blkdev_t *d, uint64_t blk, uint32_t n, const void *buf) { return sd_rw(d, blk, n, (void *)buf, true); }
static bool sd_flush(blkdev_t *d) {
    scsi_disk_t *s = d->priv;
    uint8_t cdb[10] = { 0x35 };
    int st = cmd(s->h, s->target, s->lun, cdb, 10, NULL, 0, 0, &d->info.retries);
    if (!st) return true;
    if (st == 2) {
        int key, asc, ascq;
        if (parse_sense(s->h->sense, host_sense_len(s->h), &key, &asc, &ascq) && key == 5 &&
            (asc == 0x20 || asc == 0x24 || asc == 0x26))
            return true;                                   /* device has no SYNCHRONIZE CACHE command */
    }
    scsi_io_fail(d, s, "flush", 0, 0, st);
    return false;
}
static bool sd_discard(blkdev_t *d, uint64_t blk, uint32_t n) {
    scsi_disk_t *s = d->priv;
    if (!n) return true;
    if (!(d->info.features & BLK_F_TRIM)) { blk_set_error(d, "discard unsupported"); return false; }
    if (d->info.max_discard_blocks && n > d->info.max_discard_blocks) {
        blk_set_error(d, "discard of %u blocks exceeds %u", n, d->info.max_discard_blocks);
        return false;
    }
    uint8_t cdb[10] = { 0 };
    uint8_t unmap[24] = { 0 };
    cdb[0] = 0x42;
    cdb[7] = 0; cdb[8] = 24;                              /* parameter list length = 24 */
    put_be16(unmap, 22); put_be16(unmap + 2, 16);        /* UNMAP data length; descriptor length */
    put_be64(unmap + 8, blk);
    put_be32(unmap + 16, n);
    int st = cmd(s->h, s->target, s->lun, cdb, 10, unmap, sizeof unmap, 2, &d->info.retries);
    if (st) { scsi_io_fail(d, s, "discard", blk, n, st); return false; }
    return true;
}

static uint8_t sd_zero_block[4096] __attribute__((aligned(64)));   /* zero data-out block for WRITE SAME */
static bool sd_write_zeroes(blkdev_t *d, uint64_t blk, uint32_t n) {
    scsi_disk_t *s = d->priv;
    if (!n) return true;
    if (!(d->info.features & BLK_F_ZEROES)) { blk_set_error(d, "write-zeroes unsupported"); return false; }
    if (d->info.max_zeroes_blocks && n > d->info.max_zeroes_blocks) {
        blk_set_error(d, "write-zeroes of %u blocks exceeds %u", n, d->info.max_zeroes_blocks);
        return false;
    }
    if (!s->max_ws) {
        if (s->lbprz && (d->info.features & BLK_F_TRIM)) return sd_discard(d, blk, n);
        blk_set_error(d, "write-zeroes has no WRITE SAME or UNMAP path");
        return false;
    }
    uint8_t cdb[16] = { 0 };
    cdb[0] = 0x93;                                        /* WRITE SAME(16), data-out (no UNMAP flag) */
    put_be64(cdb + 2, blk);
    put_be32(cdb + 10, n);
    int st = cmd(s->h, s->target, s->lun, cdb, 16, sd_zero_block, d->bsize, 2, &d->info.retries);
    if (st) { scsi_io_fail(d, s, "write-zeroes", blk, n, st); return false; }
    return true;
}
static const blkops_t sd_ops = { sd_read, sd_write, sd_flush, sd_discard, sd_write_zeroes };

static void host_transport(scsi_host_t *h, char *out, size_t cap) {
    const char *src = h->transport[0] ? h->transport : (h->driver ? h->driver : "scsi");
    if (!cap) return;
    size_t n = 0;
    while (n + 1 < cap && n < 16 && src[n]) { out[n] = src[n]; n++; }
    out[n] = 0;
}
static void vpd_serial(scsi_host_t *h, int t, int l, char out[21]) {
    uint8_t b[64], cdb[6] = { 0x12, 1, 0x80, 0, 64, 0 };
    out[0] = 0;
    memset(b, 0, sizeof b);
    if (cmd(h, t, l, cdb, 6, b, sizeof b, 1, NULL) != 0) return;
    if (b[1] != 0x80) return;
    int plen = (int)b[2] << 8 | b[3];
    if (plen > (int)sizeof b - 4) plen = (int)sizeof b - 4;
    int n = 0;
    for (int i = 0; i < plen && n < 20; i++) {
        uint8_t c = b[4 + i];
        if (!c) break;
        out[n++] = c >= 32 && c < 127 ? (char)c : ' ';
    }
    while (n > 0 && out[n - 1] == ' ') n--;
    out[n] = 0;
}
static void read_block_limits(scsi_host_t *h, int t, int l, blk_limits_t *lim) {
    uint8_t b[64], cdb[6] = { 0x12, 1, 0xB0, 0, 64, 0 };
    memset(lim, 0, sizeof *lim);
    memset(b, 0, sizeof b);
    if (cmd(h, t, l, cdb, 6, b, sizeof b, 1, NULL) != 0) return;
    if (b[1] != 0xB0) return;
    if ((((uint32_t)b[2] << 8) | b[3]) < 60) return;
    lim->valid = true;
    uint64_t ws = be64(b + 36);
    lim->max_ws = ws > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)ws;
    lim->max_unmap = be32(b + 20);
    lim->max_unmap_descs = be32(b + 24);
    lim->granularity = be32(b + 28);
    lim->alignment = be32(b + 32) & 0x7FFFFFFFu;
}

/* ---- CD/DVD/Blu-ray drives (SCSI peripheral type 5), here and for ATAPI and USB ---- */
static int cdb_len(uint8_t op) { return op < 0x20 ? 6 : op < 0x60 ? 10 : op >= 0xA0 && op < 0xC0 ? 12 : 16; }
/* Is a disc in, and how big is it? TEST UNIT READY (a fresh disc first reports UNIT ATTENTION,
 * so it is asked twice), then READ CAPACITY. Sets the drive's size: 0 without a disc. */
int optical_media(blkdev_t *d, packet_fn run) {
    uint8_t tur[12] = { 0 }, rs[12] = { 0x03, 0, 0, 0, 18 }, sense[18];
    int r = run(d, tur, NULL, 0);
    /* a drive whose disc changed answers UNIT ATTENTION until the sense data is read */
    for (int i = 0; r && i < 3; i++) { run(d, rs, sense, sizeof sense); r = run(d, tur, NULL, 0); }
    uint8_t rc[12] = { 0x25 }, b[8] = { 0 };
    if (r || run(d, rc, b, 8)) { d->sectors = 0; d->total_sectors = 0; return 0; }
    uint64_t blocks = (uint64_t)be32(b) + 1;
    uint64_t secs = blocks * 4;                               /* 2048-byte blocks in 512-byte sectors */
    d->total_sectors = secs;
    d->sectors = secs > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)secs;
    return blocks > 1;
}
bool optical_eject(blkdev_t *d, packet_fn run) {
    uint8_t allow[12] = { 0x1E }, stop[12] = { 0x1B, 0, 0, 0, 0x02 };   /* allow removal; stop, eject */
    run(d, allow, NULL, 0);
    return run(d, stop, NULL, 0) == 0;
}
static int sd_packet(blkdev_t *d, const uint8_t *cdb, void *buf, uint32_t len) {
    scsi_disk_t *s = d->priv;
    return cmd(s->h, s->target, s->lun, cdb, cdb_len(cdb[0]), buf, len, len ? 1 : 0, &d->info.retries);
}
static int sd_media(blkdev_t *d) { return optical_media(d, sd_packet); }
static bool sd_eject(blkdev_t *d) { return optical_eject(d, sd_packet); }
static bool cd_write(blkdev_t *d, uint64_t blk, uint32_t n, const void *buf) { (void)d; (void)blk; (void)n; (void)buf; return false; }
static const blkops_t cd_ops = { sd_read, cd_write, NULL };
static void probe_cd(scsi_host_t *h, int t, int l, const char *model) {
    blkdev_t *d = blk_register();
    if (!d) return;
    scsi_disk_t *s = kzalloc(sizeof *s);
    if (!s) return;
    s->h = h; s->target = t; s->lun = l;
    d->bsize = 2048; d->max_blocks = MAX(1u, h->max_xfer / 2048);
    strncpy(d->model, model, sizeof d->model - 1);
    d->ops = &cd_ops; d->priv = s; d->kind = "SCSI"; d->driver = h->driver;
    d->busno = h->busno; d->id = t; d->lun = l;
    d->removable = d->optical = true; d->media = sd_media; d->eject = sd_eject;
    d->io_lock_ptr = &h->io_lock;
    d->info.features = BLK_F_SENSE;
    d->info.physical_bsize = 2048;
    d->info.queues = 1;
    d->info.queue_depth = h->queue_depth ? h->queue_depth : 1;
    host_transport(h, d->info.transport, sizeof d->info.transport);
    sd_media(d);
    blk_commit(d);
}

static void probe_lun(scsi_host_t *h, int t, int l, uint8_t *buf) {
    uint8_t inq[6] = { 0x12, 0, 0, 0, 36, 0 };
    memset(buf, 0, 36);
    if (cmd(h, t, l, inq, 6, buf, 36, 1, NULL)) return;
    if ((buf[0] >> 5) != 0) return;                     /* nothing connected at this LUN */
    uint8_t type = buf[0] & 0x1F;
    if (type != 0x00 && type != 0x0E && type != 0x05) return;   /* disks and CD/DVD drives */
    char model[41]; int k = 0;
    for (int i = 8; i < 16; i++) model[k++] = buf[i] >= 32 && buf[i] < 127 ? buf[i] : ' ';
    while (k && model[k - 1] == ' ') k--;
    model[k++] = ' ';
    for (int i = 16; i < 32; i++) model[k++] = buf[i] >= 32 && buf[i] < 127 ? buf[i] : ' ';
    while (k && model[k - 1] == ' ') k--;
    model[k] = 0;
    if (type == 0x05) { probe_cd(h, t, l, model); return; }
    uint8_t tur[6] = { 0 };
    for (int i = 0; i < 6 && cmd(h, t, l, tur, 6, NULL, 0, 0, NULL); i++) {}

    uint64_t last = 0;
    uint32_t bsz = 0, phys = 0, align = 0;
    bool rw16 = false, lbpme = false, lbprz = false, have_cap = false;

    /* READ CAPACITY(16) first; older USB/SCSI bridges reject it, so fall back to RC10 */
    uint8_t rc16[16] = { 0x9E, 0x10 };
    rc16[13] = 32;                                      /* allocation length 32 (bytes 10..13) */
    memset(buf, 0, 32);
    int st = cmd(h, t, l, rc16, 16, buf, 32, 1, NULL);
    if (st == 0) {
        uint64_t lb = be64(buf);
        uint32_t bs = be32(buf + 8);
        if (bs && lb != 0xFFFFFFFFFFFFFFFFull) {
            last = lb; bsz = bs; rw16 = true;
            uint64_t pb = (uint64_t)bs << (buf[13] & 0x0F);
            phys = pb >= bs && pb <= 0xFFFFFFFFull ? (uint32_t)pb : bs;
            uint64_t a = (uint64_t)(((uint32_t)(buf[14] & 0x3F) << 8) | buf[15]) * bs;
            align = a > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)a;
            lbpme = (buf[14] & 0x80) != 0;
            lbprz = (buf[14] & 0x40) != 0;
            have_cap = true;
        }
    }
    if (!have_cap) {
        uint8_t rc10[10] = { 0x25 };
        memset(buf, 0, 32);
        st = cmd(h, t, l, rc10, 10, buf, 8, 1, NULL);
        if (st) { probe_fail(h, t, l, "READ CAPACITY", st); return; }
        last = be32(buf); bsz = be32(buf + 4);
        if (last == 0xFFFFFFFFu) {
            klog("scsi: %s target %d lun %d: capacity exceeds READ CAPACITY(10)", h->driver, t, l);
            return;
        }
        if (!bsz) { klog("scsi: %s target %d lun %d: zero block size", h->driver, t, l); return; }
        rw16 = false; phys = bsz; align = 0; lbpme = lbprz = false;
    }
    if (bsz != 512 && bsz != 1024 && bsz != 2048 && bsz != 4096) {
        klog("scsi: %s target %d lun %d: %u-byte blocks unsupported", h->driver, t, l, bsz);
        return;
    }
    if (last == 0xFFFFFFFFFFFFFFFFull) { klog("scsi: %s target %d lun %d: invalid zero capacity", h->driver, t, l); return; }
    uint32_t spb = bsz / 512;
    uint64_t blocks = last + 1;
    if (blocks > 0xFFFFFFFFFFFFFFFFull / spb) {
        klog("scsi: %s target %d lun %d: capacity overflow", h->driver, t, l);
        return;
    }
    uint64_t secs = blocks * spb;
    if (!secs) { klog("scsi: %s target %d lun %d: zero capacity", h->driver, t, l); return; }

    blk_limits_t lim;
    read_block_limits(h, t, l, &lim);
    bool trim = lim.valid && lbpme && lim.max_unmap > 0 && lim.max_unmap_descs > 0;
    uint32_t max_ws = lim.valid ? lim.max_ws : 0;
    uint32_t max_zeroes = max_ws ? max_ws : (trim && lbprz ? lim.max_unmap : 0);
    bool zeroes = max_zeroes > 0;
    if (lim.valid && lim.alignment) {
        uint64_t a = (uint64_t)lim.alignment * bsz;
        align = a > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)a;
    }
    uint64_t feat = BLK_F_FLUSH | BLK_F_SENSE;
    if (secs > 0xFFFFFFFFull || last > 0xFFFFFFFFull) feat |= BLK_F_LBA64;
    if (trim) feat |= BLK_F_TRIM;
    if (zeroes) feat |= BLK_F_ZEROES;
    if (bsz != 512) feat |= BLK_F_RMW;

    blkdev_t *d = blk_register();
    if (!d) return;
    scsi_disk_t *s = kzalloc(sizeof *s);
    if (!s) return;
    s->h = h; s->target = t; s->lun = l; s->rw16 = rw16; s->max_ws = max_ws; s->lbprz = lbprz;
    d->total_sectors = secs;
    d->sectors = secs > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)secs;
    d->bsize = bsz;
    d->max_blocks = MAX(1u, h->max_xfer / bsz);
    strncpy(d->model, model, sizeof d->model - 1);
    d->ops = &sd_ops; d->priv = s; d->kind = "SCSI"; d->driver = h->driver;
    d->busno = h->busno; d->id = t; d->lun = l;
    d->io_lock_ptr = &h->io_lock;
    d->info.features = feat;
    d->info.physical_bsize = phys ? phys : bsz;
    d->info.alignment_offset = align;
    d->info.queues = 1;
    d->info.queue_depth = h->queue_depth ? h->queue_depth : 1;
    d->info.max_discard_blocks = trim ? lim.max_unmap : 0;
    d->info.discard_granularity = lim.valid ? MAX(1u, lim.granularity) : 1;
    d->info.max_zeroes_blocks = zeroes ? max_zeroes : 0;
    d->info.health = BLK_HEALTH_UNKNOWN;
    host_transport(h, d->info.transport, sizeof d->info.transport);
    vpd_serial(h, t, l, d->info.serial);
    blk_commit(d);
}

void scsi_scan(scsi_host_t *h) {
    uint8_t *buf = kmalloc(512);
    for (int t = 0; t <= h->max_target && blk_count() < BLK_MAX; t++) {
        /* does the target answer at all? (an empty LUN 0 still answers INQUIRY) */
        uint8_t inq[6] = { 0x12, 0, 0, 0, 36, 0 };
        memset(buf, 0, 36);
        if (h->exec(h, t, 0, inq, 6, buf, 36, 1) < 0) continue;
        int luns[32], nl = 0;
        if (h->max_lun > 0) {                           /* REPORT LUNS */
            uint8_t rl[12] = { 0xA0 };
            put_be32(rl + 6, 512);
            memset(buf, 0, 512);
            if (cmd(h, t, 0, rl, 12, buf, 512, 1, NULL) == 0) {
                uint32_t n = be32(buf) / 8;
                for (uint32_t i = 0; i < n && i < 63 && nl < 32; i++) {
                    const uint8_t *e = buf + 8 + i * 8;
                    int lun = ((e[0] & 0x3F) << 8) | e[1];
                    if (lun <= h->max_lun) luns[nl++] = lun;
                }
            }
        }
        for (int i = 0; i < nl; i++) probe_lun(h, t, luns[i], buf);
        bool any = nl > 0;
        if (!any) probe_lun(h, t, 0, buf);
    }
    kfree(buf);
}
