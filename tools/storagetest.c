/* Host checks for the storage block layer (src/kernel/blk.c): native/512-byte
 * translation, 4Kn read-modify-write, range overflow, flush/failure accounting,
 * discard and hardware zeroing, capability/health reporting and unplugging.
 * Build with -DSTORAGE_HOST_TEST (no special dependency beyond libc). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include "disk.h"

/* libc/kernel stubs used by blk.c */
void *kmalloc(size_t n) { return malloc(n ? n : 1); }
void *kzalloc(size_t n) { return calloc(1, n ? n : 1); }
void kfree(void *p) { free(p); }
void *kmalloc_aligned(size_t n, size_t align) { (void)align; return malloc(n ? n : 1); }
void *kmalloc_aligned_low(size_t n, size_t align) { return kmalloc_aligned(n, align); }
void kfree_aligned(void *p) { free(p); }
void task_yield(void) {}
void klog(const char *fmt, ...) { (void)fmt; }
static uint32_t rng_state = 0x12345678u;
uint32_t rand_next(void) { rng_state ^= rng_state << 13; rng_state ^= rng_state >> 17; rng_state ^= rng_state << 5; return rng_state; }
void ata_probe(void) {}
void ahci_probe(void) {}
void nvme_probe(void) {}
void virtio_probe(void) {}
void mpt_probe(void) {}
void megasas_probe(void) {}
void pvscsi_probe(void) {}

static int checks, failures;
static void check(const char *name, int cond) {
    checks++;
    if (!cond) { printf("FAIL: %s\n", name); failures++; }
}

#define MEM_BYTES (64 * 1024)
typedef struct {
    uint8_t mem[MEM_BYTES];
    uint32_t bsize, blocks;
    int reads, writes, flushes, discards, zeroes;
    int last_discard_blocks, last_zero_blocks;
    int fail_flush;
    int flush_seen_before_next_write;
    int writes_since_flush;
} fake_t;
static fake_t fake512, fake4k;

static bool fake_read(blkdev_t *d, uint64_t blk, uint32_t n, void *buf) {
    fake_t *f = d->priv;
    if (!f || (blk + n) > f->blocks) return false;
    memcpy(buf, f->mem + (size_t)blk * f->bsize, (size_t)n * f->bsize);
    f->reads++;
    return true;
}
static bool fake_write(blkdev_t *d, uint64_t blk, uint32_t n, const void *buf) {
    fake_t *f = d->priv;
    if (!f || (blk + n) > f->blocks) return false;
    if (f->writes_since_flush) f->flush_seen_before_next_write = 0;
    memcpy(f->mem + (size_t)blk * f->bsize, buf, (size_t)n * f->bsize);
    f->writes++;
    f->writes_since_flush++;
    return true;
}
static bool fake_flush(blkdev_t *d) {
    fake_t *f = d->priv;
    f->flushes++;
    if (f->fail_flush) return false;
    f->writes_since_flush = 0;
    return true;
}
static bool fake_discard(blkdev_t *d, uint64_t blk, uint32_t n) {
    fake_t *f = d->priv;
    if (!f || (blk + n) > f->blocks) return false;
    if (n > d->info.max_discard_blocks) return false;
    memset(f->mem + (size_t)blk * f->bsize, 0xD1, (size_t)n * f->bsize);
    f->discards++;
    f->last_discard_blocks = (int)n;
    return true;
}
static bool fake_zero(blkdev_t *d, uint64_t blk, uint32_t n) {
    fake_t *f = d->priv;
    if (!f || (blk + n) > f->blocks) return false;
    if (d->info.max_zeroes_blocks && n > d->info.max_zeroes_blocks) return false;
    memset(f->mem + (size_t)blk * f->bsize, 0, (size_t)n * f->bsize);
    f->zeroes++;
    f->last_zero_blocks = (int)n;
    return true;
}
static const blkops_t fake_ops = { fake_read, fake_write, fake_flush, fake_discard, fake_zero };

static blkdev_t *make_disk(fake_t *f, uint32_t bsize, uint32_t bytes, const blkops_t *ops) {
    memset(f, 0, sizeof *f);
    f->bsize = bsize;
    f->blocks = bytes / bsize;
    blkdev_t *d = blk_register();
    if (!d) return NULL;
    d->ops = ops; d->priv = f;
    d->bsize = bsize;
    d->total_sectors = (uint64_t)bytes / 512;
    d->sectors = d->total_sectors > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)d->total_sectors;
    d->max_blocks = 8;
    d->kind = "TEST"; d->driver = "test"; strcpy(d->model, "Host Test Disk");
    blk_commit(d);
    return d;
}

static void test_basic(void) {
    fake_t *f = &fake512;
    blkdev_t *d = make_disk(f, 512, 64 * 1024, &fake_ops);
    check("register/commit adds a disk", d && blk_count() == 1 && blk_get(0) == d);
    check("commit defaults: flush cap, physical size, queues", d && (d->info.features & BLK_F_FLUSH) &&
          d->info.physical_bsize == 512 && d->info.queues == 1 && d->info.queue_depth == 1);
    uint8_t out[1024], in[1024];
    for (int i = 0; i < 1024; i++) out[i] = (uint8_t)(i * 7 + 3);
    check("write through block layer", blk_write(d, 3, 2, out));
    check("write updates stats and flushes once", f->writes == 1 && f->flushes == 1 &&
          d->info.write_blocks == 2 && d->info.read_blocks == 0);
    check("write lands at the right 512-byte sectors", memcmp(f->mem + 3 * 512, out, 1024) == 0);
    memset(in, 0, sizeof in);
    check("read through block layer", blk_read(d, 3, 2, in) && memcmp(in, out, 1024) == 0);
    check("read updates stats", d->info.read_blocks == 2 && f->reads == 1);
    check("zero length read/write succeeds at end", blk_read(d, d->sectors, 0, in) && blk_write(d, d->sectors, 0, out));

    /* range and overflow handling */
    uint32_t errs = d->info.errors;
    check("read past end fails", !blk_read(d, d->sectors, 1, in));
    check("overflowed range fails", !blk_read(d, 0xFFFFFFFFu, 2, in));
    check("failed read increments error count", d->info.errors == errs + 2 && d->info.last_error[0] != 0);
    check("failed read names the sector", strstr(d->info.last_error, "read failed at sector") != NULL);

    /* flush failure propagates rather than being hidden */
    f->fail_flush = 1;
    errs = d->info.errors;
    check("flush failure fails write", !blk_write(d, 1, 1, out));
    check("flush failure counts an error", d->info.errors == errs + 1 && !blk_flush(d));
    f->fail_flush = 0;
    check("successful flush clears the last error", blk_flush(d) && d->info.last_error[0] == 0);

    /* capabilities are reported through helpers */
    char caps[128], health[256];
    blk_caps_string(d, caps, sizeof caps);
    blk_health_string(d, health, sizeof health);
    check("caps string names flush", strstr(caps, "flush") != NULL);
    check("health string reports health and counters", strstr(health, "unknown") != NULL && strstr(health, "errors ") != NULL);
    check("features query", blk_has_feature(d, BLK_F_FLUSH) && !blk_has_feature(d, BLK_F_TRIM));
    check("blk_info returns live snapshot", blk_info(d) == &d->info);
}

static void test_4kn(void) {
    fake_t *f = &fake4k;
    blkdev_t *d = make_disk(f, 4096, 64 * 1024, &fake_ops);
    check("4Kn commit advertises RMW", d && (d->info.features & BLK_F_RMW) && d->info.physical_bsize == 4096);
    uint8_t sec[512];
    for (int s = 0; s < 40; s++) {
        memset(sec, (uint8_t)(s + 1), 512);
        if (!blk_write(d, s, 1, sec)) { check("4Kn sector write", 0); return; }
    }
    check("4Kn partial writes actually hit native blocks", f->writes > 0 && f->flushes == 40);
    for (int nat = 0; nat < 5; nat++) {
        int ok = 1;
        for (int s = 0; s < 8 && ok; s++) {
            uint8_t expect = (uint8_t)(nat * 8 + s + 1);
            for (int b = 0; b < 512; b++)
                if (f->mem[nat * 4096 + s * 512 + b] != expect) { ok = 0; break; }
        }
        check("4Kn RMW preserves every sector in each native block", ok);
    }
    /* unaligned read spanning blocks */
    uint8_t rd[1536]; memset(rd, 0, sizeof rd);
    check("4Kn unaligned cross-block read", blk_read(d, 3, 3, rd));
    check("4Kn read data matches written sectors", rd[0] == 4 && rd[511] == 4 && rd[512] == 5 && rd[1023] == 5 && rd[1024] == 6 && rd[1535] == 6);
    /* aligned whole native block skips RMW reads */
    int before = f->reads;
    uint8_t blk[4096]; memset(blk, 0xA5, sizeof blk);
    check("4Kn whole native block write", blk_write(d, 80, 8, blk));
    check("4Kn aligned write uses one native command", f->writes > 0 && f->reads == before);

    /* discard requires native-block alignment */
    d->info.features |= BLK_F_TRIM;
    d->info.max_discard_blocks = 2;
    uint32_t errs = d->info.errors;
    check("4Kn misaligned discard refused", !blk_discard(d, 3, 8) && d->info.errors == errs);
    check("4Kn discard accepted whole native blocks", blk_discard(d, 16, 24) && f->discards == 2 && f->last_discard_blocks == 1);
    check("4Kn discard stats count native blocks", d->info.discard_blocks == 3);
}

static void test_discard_zero(void) {
    fake_t *f = &fake512;
    /* reuse disk 0 (512-byte) with fake_ops */
    blkdev_t *d = blk_get(0);
    check("test disk 0 is the 512-byte disk", d && d->priv == f);
    if (!d) return;
    check("unsupported discard returns false", !blk_discard(d, 0, 8));
    check("unsupported hardware zero returns false", !blk_write_zeroes(d, 0, 8));

    d->info.features |= BLK_F_TRIM;
    d->info.max_discard_blocks = 2;
    d->info.discard_granularity = 1;
    int before = f->discards;
    check("discard splits by max_discard_blocks", blk_discard(d, 8, 10) && f->discards == before + 5);
    check("discard stats", d->info.discard_blocks == 10 && f->last_discard_blocks == 2);
    check("discard writes marker bytes", f->mem[8 * 512] == 0xD1 && f->mem[(8 + 10) * 512 - 1] == 0xD1);
    check("discard zero count succeeds", blk_discard(d, 0, 0));

    d->info.features |= BLK_F_ZEROES;
    d->info.max_zeroes_blocks = 4;
    f->mem[8 * 512] = 0x77;
    check("hardware zeroes used when aligned", blk_zero(d, 8, 8) && f->zeroes == 2 && f->last_zero_blocks == 4 && f->mem[8 * 512] == 0);
    check("hardware zero stats", d->info.zero_blocks == 8);
    d->info.features &= ~BLK_F_ZEROES;
    f->mem[9 * 512 + 1] = 0x55;
    check("blk_zero falls back to software writes without hardware zeroing", blk_zero(d, 9, 1) && f->mem[9 * 512 + 1] == 0);

    /* dead/unplugged disk */
    int ndisks_before = blk_count();
    blkdev_t *d2 = make_disk(&fake4k, 4096, 64 * 1024, &fake_ops);
    check("extra disk registered", d2 && blk_count() == ndisks_before + 1);
    uint32_t errs = d2->info.errors;
    blk_unregister(d2);
    check("unregister removes it and marks it dead", d2->dead && blk_count() == ndisks_before && blk_get(ndisks_before) == NULL);
    check("dead disk fails I/O and has no info", !blk_read(d2, 0, 1, &fake4k) && blk_info(d2) == NULL);
    check("dead disk marks the failed request", d2->info.errors == errs + 1);
}

int main(void) {
    test_basic();
    test_4kn();
    test_discard_zero();
    printf("storagetest: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
