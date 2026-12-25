/* Block device layer: the registry of disks from every controller driver,
 * 512-byte sector I/O on top of native block sizes, and MBR partition tables. */
#include "kernel.h"
#include "disk.h"

static blkdev_t *disks[BLK_MAX];
static int ndisks;
static bool probed;
char blk_failed[160];

blkdev_t *blk_register(void) {
    if (ndisks >= BLK_MAX) return NULL;
    blkdev_t *d = kzalloc(sizeof *d);
    d->bsize = 512; d->max_blocks = 128; d->lun = 0;
    return d;
}
void blk_commit(blkdev_t *d) {
    if (!d->max_blocks) d->max_blocks = 1;
    if (!d->bsize) d->bsize = 512;
    if (!d->total_sectors) d->total_sectors = d->sectors;
    /* defaults for fields a driver did not fill in */
    if (!d->info.physical_bsize) d->info.physical_bsize = d->bsize;
    if (!d->info.queues) d->info.queues = 1;
    if (!d->info.queue_depth) d->info.queue_depth = 1;
    if (!d->info.discard_granularity) d->info.discard_granularity = 1;
    if (d->ops && d->ops->flush) d->info.features |= BLK_F_FLUSH;
    if (d->bsize != 512) d->info.features |= BLK_F_RMW;
    if (d->optical) d->info.features |= BLK_F_RO;
    if (d->info.features & BLK_F_MQ) { /* driver already set queues > 1 */ }
    if (!d->info.health) d->info.health = BLK_HEALTH_UNKNOWN;
    d->index = ndisks;
    disks[ndisks++] = d;
    char b[128]; blk_describe(d, b, sizeof b);
    klog("disk %d: %s", d->index, b);
}
/* A disk that is gone leaves the list, so it is no longer numbered or opened;
 * its memory stays because a mounted volume (or an open handle) may still hold
 * the pointer, and every read of it now fails instead of touching the device. */
void blk_unregister(blkdev_t *d) {
    if (!d || d->dead) return;
    for (int i = 0; i < ndisks; i++) {
        if (disks[i] != d) continue;
        for (int j = i; j + 1 < ndisks; j++) { disks[j] = disks[j + 1]; disks[j]->index = j; }
        ndisks--;
        disks[ndisks] = NULL;
        d->dead = true;
        d->index = -1;
        klog("disk: \"%s\" removed", d->model);
        return;
    }
}
void storage_init(void) {
    if (probed) return;
    probed = true;
    ata_probe();          /* IDE (PIIX/ICH, and SATA controllers in IDE mode) */
    ahci_probe();         /* SATA AHCI */
    nvme_probe();         /* NVMe */
    mpt_probe();          /* LSI Logic Fusion-MPT: 53C1030 parallel SCSI, SAS1068 */
    megasas_probe();      /* LSI MegaRAID SAS MFI: SAS1078 / SAS2108 logical drives */
    pvscsi_probe();       /* VMware Paravirtual SCSI */
    virtio_probe();       /* virtio-blk, virtio-scsi */
    if (!ndisks) klog("storage: no hard disks found");
}
int blk_count(void) { return ndisks; }
blkdev_t *blk_get(int i) { return i >= 0 && i < ndisks ? disks[i] : NULL; }
void blk_describe(blkdev_t *d, char *buf, int cap) {
    char where[24];
    if (!strcmp(d->kind, "IDE")) snprintf(where, sizeof where, "%s %s", d->bus ? "secondary" : "primary", d->slave ? "slave" : "master");
    else if (!strcmp(d->kind, "NVMe")) snprintf(where, sizeof where, "namespace %d", d->lun);
    else if (!strcmp(d->kind, "SATA")) snprintf(where, sizeof where, "port %d", d->id);
    else if (!strcmp(d->kind, "virtio")) snprintf(where, sizeof where, "disk %d", d->busno);
    else snprintf(where, sizeof where, "target %d lun %d", d->id, d->lun);
    uint64_t mb = (d->total_sectors ? d->total_sectors : d->sectors) / 2048;
    snprintf(buf, cap, "%s %s (%s) \"%s\" %llu MB%s%s", d->kind, where, d->driver, d->model, (unsigned long long)mb,
             d->bsize != 512 ? " 4K" : "", d->total_sectors > d->sectors ? " [2 TiB addressable]" : "");
}

/* The kernel preempts tasks and drivers poll cooperatively, so two tasks can
 * reach the same controller while a command is in flight.  The block layer
 * serializes each disk, or each adapter when drivers point io_lock_ptr at a
 * shared lock. */
static volatile int *io_lock_of(blkdev_t *d) { return d->io_lock_ptr ? d->io_lock_ptr : &d->io_lock; }
static void blk_lock(blkdev_t *d) {
    volatile int *l = io_lock_of(d);
    while (__sync_lock_test_and_set(l, 1)) task_yield();
}
static void blk_unlock(blkdev_t *d) { __sync_lock_release(io_lock_of(d)); }

static bool range_ok(const blkdev_t *d, uint32_t lba, uint32_t count) {
    return d && lba <= d->sectors && count <= d->sectors - lba;
}
static void note_fail(blkdev_t *d, const char *what, uint32_t lba, uint32_t count) {
    if (!d) return;
    d->info.errors++;
    if (!d->info.last_error[0])
        snprintf(d->info.last_error, sizeof d->info.last_error, "%s failed at sector %u (%u sectors)", what, lba, count);
}

/* whole native blocks, split into requests the device accepts */
static bool native_io(blkdev_t *d, uint64_t blk, uint32_t n, uint8_t *p, bool wr) {
    while (n) {
        uint32_t k = MIN(n, d->max_blocks);
        if (!(wr ? d->ops->write(d, blk, k, p) : d->ops->read(d, blk, k, p))) return false;
        if (wr) d->info.write_blocks += k; else d->info.read_blocks += k;
        blk += k; n -= k; p += (size_t)k * d->bsize;
    }
    return true;
}
static bool io(blkdev_t *d, uint32_t lba, uint32_t count, uint8_t *p, bool wr) {
    if (!d || d->dead || !d->ops || !range_ok(d, lba, count)) return false;
    if (!count) return true;
    if (wr ? !d->ops->write : !d->ops->read) return false;
    uint32_t spb = d->bsize / 512;
    if (!spb) return false;
    if (spb <= 1) return native_io(d, lba, count, p, wr);
    if (!d->rmw_buf) d->rmw_buf = kmalloc_aligned(4096, 4096);   /* per-disk, so disks never share scratch */
    uint8_t *scratch = d->rmw_buf;
    if (!scratch) return false;
    while (count) {
        uint64_t blk = lba / spb; uint32_t off = lba % spb;
        if (!off && count >= spb) {
            uint32_t nb = count / spb;
            if (!native_io(d, blk, nb, p, wr)) return false;
            lba += nb * spb; count -= nb * spb; p += (size_t)nb * d->bsize;
            continue;
        }
        uint32_t take = MIN(spb - off, count);        /* part of one block: read-modify-write */
        if (d->bsize > 4096 || !d->ops->read(d, blk, 1, scratch)) return false;
        if (wr) { memcpy(scratch + off * 512, p, take * 512); if (!d->ops->write(d, blk, 1, scratch)) return false; }
        else memcpy(p, scratch + off * 512, take * 512);
        if (wr) d->info.write_blocks += 1; else d->info.read_blocks += 1;
        lba += take; count -= take; p += take * 512;
    }
    return true;
}
bool blk_read(blkdev_t *d, uint32_t lba, uint32_t count, void *buf) {
    if (!d) return false;
    if (d->dead || !d->ops || !d->ops->read || !range_ok(d, lba, count)) {
        d->info.last_error[0] = 0; note_fail(d, "read", lba, count); return false;
    }
    blk_lock(d);
    d->info.last_error[0] = 0;
    bool ok = io(d, lba, count, buf, false);
    blk_unlock(d);
    if (!ok) note_fail(d, "read", lba, count);
    return ok;
}
bool blk_write(blkdev_t *d, uint32_t lba, uint32_t count, const void *buf) {
    if (!d) return false;
    if (d->dead || !d->ops || !d->ops->write || !range_ok(d, lba, count)) {
        d->info.last_error[0] = 0; note_fail(d, "write", lba, count); return false;
    }
    blk_lock(d);
    d->info.last_error[0] = 0;
    bool ok = io(d, lba, count, (uint8_t *)buf, true);
    if (ok && d->ops->flush) ok = d->ops->flush(d);
    blk_unlock(d);
    if (!ok) note_fail(d, "write/flush", lba, count);
    return ok;
}
bool blk_zero(blkdev_t *d, uint32_t lba, uint32_t count) {
    if (!d) return false;
    uint32_t spb = d->bsize / 512;
    if (spb && d->ops && d->ops->write_zeroes && (d->info.features & BLK_F_ZEROES) &&
        !(lba % spb) && !(count % spb))
        return blk_write_zeroes(d, lba, count);
    static uint8_t *z;                        /* read-only zeros, safe to share */
    if (!z) z = kzalloc(128 * 512);
    if (!z) return false;
    while (count) {
        uint32_t n = MIN(count, 128u);
        if (!blk_write(d, lba, n, z)) return false;
        lba += n; count -= n;
    }
    return true;
}
bool blk_flush(blkdev_t *d) {
    if (!d) return false;
    if (d->dead || !d->ops) { d->info.last_error[0] = 0; note_fail(d, "flush", 0, 0); return false; }
    if (!d->ops->flush) return true;
    blk_lock(d);
    d->info.last_error[0] = 0;
    bool ok = d->ops->flush(d);
    blk_unlock(d);
    if (!ok) note_fail(d, "flush", 0, 0);
    return ok;
}

/* discard / hardware zeroing in 512-byte-sector units, translated to whole
 * native blocks; partial blocks are refused rather than silently rounded. */
static bool native_range_op(blkdev_t *d, uint32_t lba, uint32_t count, bool zeroes) {
    if (!d) return false;
    d->info.last_error[0] = 0;
    uint32_t spb = d->bsize / 512;
    const char *what = zeroes ? "write-zeroes" : "discard";
    uint64_t feat = zeroes ? BLK_F_ZEROES : BLK_F_TRIM;
    if (d->dead || !spb || !range_ok(d, lba, count)) { note_fail(d, what, lba, count); return false; }
    /* Unsupported or misaligned requests are refused before touching the
     * device and are not counted as failed I/O. */
    if (!(d->info.features & feat) || !d->ops || !(zeroes ? d->ops->write_zeroes : d->ops->discard))
        return false;
    if ((lba % spb) || (count % spb)) {
        blk_set_error(d, "%s: sector range %u+%u is not aligned to %u-byte blocks", what, lba, count, (unsigned)d->bsize);
        return false;
    }
    uint64_t blk = lba / spb;
    uint32_t n = count / spb;
    if (!n) return true;
    uint32_t limit = zeroes ? d->info.max_zeroes_blocks : d->info.max_discard_blocks;
    if (!limit) limit = d->max_blocks;
    blk_lock(d);
    bool ok = true;
    while (n) {
        uint32_t k = MIN(n, limit);
        bool one = zeroes ? d->ops->write_zeroes(d, blk, k) : d->ops->discard(d, blk, k);
        if (!one) { ok = false; break; }
        if (zeroes) d->info.zero_blocks += k; else d->info.discard_blocks += k;
        blk += k; n -= k;
    }
    blk_unlock(d);
    if (!ok) note_fail(d, what, lba, count);
    return ok;
}
bool blk_discard(blkdev_t *d, uint32_t lba, uint32_t count) { return native_range_op(d, lba, count, false); }
bool blk_write_zeroes(blkdev_t *d, uint32_t lba, uint32_t count) { return native_range_op(d, lba, count, true); }

const blk_info_t *blk_info(blkdev_t *d) { return d && !d->dead ? &d->info : NULL; }
bool blk_has_feature(blkdev_t *d, uint64_t feature) { return d && !d->dead && (d->info.features & feature) != 0; }
void blk_set_error(blkdev_t *d, const char *fmt, ...) {
    if (!d) return;
    va_list ap; va_start(ap, fmt);
    vsnprintf(d->info.last_error, sizeof d->info.last_error, fmt, ap);
    va_end(ap);
}
void blk_clear_error(blkdev_t *d) { if (d) d->info.last_error[0] = 0; }
const char *blk_health_name(uint8_t h) {
    switch (h) {
    case BLK_HEALTH_OK: return "ok"; case BLK_HEALTH_WARNING: return "warning";
    case BLK_HEALTH_CRITICAL: return "critical"; case BLK_HEALTH_FAILED: return "failed";
    default: return "unknown";
    }
}
static void append_str(char *buf, int cap, const char *s) {
    if (!buf || cap <= 0 || !s) return;
    size_t n = strlen(buf);
    if (n + 1 >= (size_t)cap) return;
    snprintf(buf + n, (size_t)cap - n, "%s", s);
}
void blk_caps_string(const blkdev_t *d, char *buf, int cap) {
    if (!buf || cap <= 0) return;
    buf[0] = 0;
    if (!d || d->dead) return;
    static const struct { uint64_t bit; const char *name; } caps[] = {
        { BLK_F_FLUSH, "flush" }, { BLK_F_TRIM, "trim" }, { BLK_F_ZEROES, "zeroes" },
        { BLK_F_NCQ, "ncq" }, { BLK_F_MQ, "mq" }, { BLK_F_LBA64, "lba64" },
        { BLK_F_FUA, "fua" }, { BLK_F_WRITE_CACHE, "wcache" }, { BLK_F_HOTPLUG, "hotplug" },
        { BLK_F_SENSE, "sense" }, { BLK_F_SMART, "smart" }, { BLK_F_RMW, "rmw" },
        { BLK_F_RO, "ro" }, { BLK_F_PASSTHRU, "passthru" },
    };
    bool first = true;
    for (unsigned i = 0; i < ARRAY_LEN(caps); i++) {
        if (!(d->info.features & caps[i].bit)) continue;
        if (!first) append_str(buf, cap, ",");
        append_str(buf, cap, caps[i].name);
        first = false;
    }
    if (first) append_str(buf, cap, "basic");
}
void blk_health_string(const blkdev_t *d, char *buf, int cap) {
    if (!buf || cap <= 0) return;
    buf[0] = 0;
    if (!d) { snprintf(buf, cap, "unknown"); return; }
    char part[128];
    snprintf(buf, cap, "%s", blk_health_name(d->info.health));
    if (d->info.temp_valid) { snprintf(part, sizeof part, ", %d C", (int)d->info.temperature_c); append_str(buf, cap, part); }
    if (d->info.life_used_pct) { snprintf(part, sizeof part, ", life %u%% used", (unsigned)d->info.life_used_pct); append_str(buf, cap, part); }
    snprintf(part, sizeof part, ", errors %u, resets %u, retries %u", (unsigned)d->info.errors, (unsigned)d->info.resets, (unsigned)d->info.retries);
    append_str(buf, cap, part);
    if (d->info.serial[0]) { snprintf(part, sizeof part, ", serial %s", d->info.serial); append_str(buf, cap, part); }
    if (d->info.firmware[0]) { snprintf(part, sizeof part, ", fw %s", d->info.firmware); append_str(buf, cap, part); }
    if (d->info.last_error[0]) { snprintf(part, sizeof part, ", last error: %s", d->info.last_error); append_str(buf, cap, part); }
}

/* ---------------- MBR ---------------- */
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
        /* an empty slot has no type and no sectors; never write a type without a size */
        if (!parts[i].type || !parts[i].sectors) continue;
        if (parts[i].lba + parts[i].sectors < parts[i].lba) continue;   /* would wrap past 2 TiB */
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

/* for the removable-media layer (rust/src/kernel/mediak.rs) */
uint64_t blk_bytes(blkdev_t *d) { return d && !d->dead ? (uint64_t)d->sectors * 512 : 0; }
bool blk_dead(blkdev_t *d) { return !d || d->dead; }
