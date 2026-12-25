/* NVMe solid-state disks (QEMU, VMware, VirtualBox, Hyper-V gen2, real
 * hardware). One admin queue pair plus up to four polled I/O queue pairs,
 * one command in flight per controller, data through a 64 KiB bounce buffer.
 *
 * The block layer takes d->io_lock_ptr (our controller lock) around every
 * request, so all namespaces of a controller are serialized even though
 * they share the controller's queues and bounce buffer. */
#include "kernel.h"
#include "disk.h"
#include "devmgr.h"

#define QD_ADMIN   32                      /* admin queue entries (or less per CAP.MQES) */
#define QD_IO      64                      /* I/O queue entries (or less per CAP.MQES) */
#define NVME_MAX_IOQ 4
#define NVME_PAGE  4096

#define NVME_TIMEOUT (-1)                  /* command did not complete in time */
#define NVME_FAILED  (-2)                  /* controller failed / reset failed */

typedef struct {
    uint8_t *sq, *cq;                      /* 4 KiB aligned pages */
    uint16_t qid;
    uint16_t qsize;                        /* active entries, 0 when not created */
    uint16_t sq_tail, cq_head;
    uint8_t phase;
    uint16_t cid;
} nvme_queue_t;

typedef struct {
    volatile uint8_t *regs;
    uint32_t dstrd;                        /* doorbell stride in bytes */
    uint32_t timeout_ms;                   /* CAP.TO derived timeout */
    uint16_t qd_admin, qd_io;
    nvme_queue_t adminq;
    nvme_queue_t ioq[NVME_MAX_IOQ];
    int nq;                                /* I/O queues actually created */
    int io_alloc;                          /* I/O queue slots with allocated pages */
    int next_io;                           /* round-robin I/O queue cursor */
    uint8_t *buf;                          /* 64 KiB bounce buffer (page aligned) */
    uint64_t *prp;                         /* PRP list for the bounce buffer */
    uint32_t max_bytes;
    int index;
    char model[41];
    char serial[21];
    char firmware[9];
    bool has_dsm, has_zeroes, has_vwc;
    bool smart_valid;
    uint8_t health;
    int16_t temperature_c;
    uint8_t temp_valid;
    uint8_t life_used;
    uint8_t critical_flags;
    bool initialized;
    bool failed;                           /* reset failed: fail later I/O fast */
    bool in_reset;
    uint32_t resets;
    uint32_t retries;
    volatile int lock;                     /* shared io_lock for all namespaces */
    blkdev_t *devs[BLK_MAX];               /* namespaces, for info propagation */
    int ndevs;
} nvme_ctrl_t;

typedef struct { nvme_ctrl_t *c; uint32_t nsid; } nvme_ns_t;

static inline uint32_t rd32(nvme_ctrl_t *c, int off) { return *(volatile uint32_t *)(c->regs + off); }
static inline void wr32(nvme_ctrl_t *c, int off, uint32_t v) { *(volatile uint32_t *)(c->regs + off) = v; }
static inline uint64_t rd64(nvme_ctrl_t *c, int off) { return rd32(c, off) | ((uint64_t)rd32(c, off + 4) << 32); }
static inline void put64(uint32_t *p, uint64_t v) { p[0] = (uint32_t)v; p[1] = (uint32_t)(v >> 32); }
static inline void wr64(nvme_ctrl_t *c, int off, uint64_t v) { wr32(c, off, (uint32_t)v); wr32(c, off + 4, (uint32_t)(v >> 32)); }

static inline uint16_t le16(const uint8_t *p) { return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)); }
static inline uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint64_t le64(const uint8_t *p) { return (uint64_t)le32(p) | ((uint64_t)le32(p + 4) << 32); }
static inline void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static inline void put_le64(uint8_t *p, uint64_t v) { put_le32(p, (uint32_t)v); put_le32(p + 4, (uint32_t)(v >> 32)); }

static uint32_t pick_qdepth(uint32_t want, uint32_t limit) {
    uint32_t q = want;
    while (q > limit && q > 2) q >>= 1;
    return q;
}

static void trim_field(char *dst, const uint8_t *src, size_t n, size_t cap) {
    size_t len = n < cap - 1 ? n : cap - 1;
    memcpy(dst, src, len);
    dst[len] = 0;
    while (len && (dst[len - 1] == ' ' || !dst[len - 1])) dst[--len] = 0;
}

/* submit one command on a queue pair and wait for its completion */
static int submit_raw(nvme_ctrl_t *c, nvme_queue_t *q, uint32_t *cmd, uint32_t ms) {
    if (!q || !q->sq || !q->cq || !q->qsize) return NVME_FAILED;
    uint16_t cid = ++q->cid;
    if (!cid) cid = ++q->cid;
    cmd[0] = (cmd[0] & 0xFFFFu) | ((uint32_t)cid << 16);
    memcpy(q->sq + (size_t)q->sq_tail * 64, cmd, 64);
    uint16_t tail = (uint16_t)(q->sq_tail + 1);
    if (tail >= q->qsize) tail = 0;
    q->sq_tail = tail;
    __asm__ volatile("" ::: "memory");
    wr32(c, (int)(0x1000u + (uint32_t)(2u * q->qid) * c->dstrd), tail);
    uint32_t t0 = timer_ticks();
    for (;;) {
        volatile uint32_t *e = (volatile uint32_t *)(q->cq + (size_t)q->cq_head * 16);
        uint32_t dw3 = e[3];
        if (((dw3 >> 16) & 1u) == (uint32_t)q->phase) {
            uint16_t status = (uint16_t)((dw3 >> 17) & 0x7FFFu);
            uint16_t head = (uint16_t)(q->cq_head + 1);
            if (head >= q->qsize) { head = 0; q->phase ^= 1; }
            q->cq_head = head;
            wr32(c, (int)(0x1000u + (uint32_t)(2u * q->qid + 1u) * c->dstrd), head);
            if ((uint16_t)(dw3 & 0xFFFFu) != cid) continue;      /* a stale completion */
            __asm__ volatile("" ::: "memory");
            return status;
        }
        if (timer_ticks() - t0 > ms) return NVME_TIMEOUT;
        boot_io_yield();
    }
}

static int admin_raw(nvme_ctrl_t *c, uint8_t op, uint32_t nsid, uint32_t dw10, uint32_t dw11, void *prp1) {
    uint32_t cmd[16] = { 0 };
    cmd[0] = op; cmd[1] = nsid;
    if (prp1) put64(&cmd[6], dma_addr(prp1));
    cmd[10] = dw10; cmd[11] = dw11;
    return submit_raw(c, &c->adminq, cmd, 5000);
}

static bool ctrl_disable(nvme_ctrl_t *c) {
    uint32_t cc = rd32(c, 0x14);
    if (!(cc & 1)) return true;
    wr32(c, 0x14, cc & ~1u);
    uint32_t t0 = timer_ticks();
    while (rd32(c, 0x1C) & 1) {
        if (timer_ticks() - t0 > c->timeout_ms) return false;
        boot_io_yield();
    }
    return !(rd32(c, 0x1C) & 3);
}

static bool ctrl_enable_admin(nvme_ctrl_t *c) {
    nvme_queue_t *q = &c->adminq;
    uint32_t qd = c->qd_admin;
    q->qid = 0;
    q->qsize = (uint16_t)qd;
    q->sq_tail = q->cq_head = 0;
    q->phase = 1;
    q->cid = 0;
    memset(q->sq, 0, NVME_PAGE);
    memset(q->cq, 0, NVME_PAGE);
    wr32(c, 0x0C, 0xFFFFFFFFu);                                /* mask interrupts: we poll */
    wr32(c, 0x24, (qd - 1u) | ((qd - 1u) << 16));
    wr64(c, 0x28, dma_addr(q->sq));
    wr64(c, 0x30, dma_addr(q->cq));
    wr32(c, 0x14, 1u | (6u << 16) | (4u << 20));               /* EN, 64-byte SQEs, 16-byte CQEs, 4 KiB pages */
    uint32_t t0 = timer_ticks();
    while (!(rd32(c, 0x1C) & 1)) {
        if ((rd32(c, 0x1C) & 2) || timer_ticks() - t0 > c->timeout_ms) return false;
        boot_io_yield();
    }
    return true;
}

/* create I/O queue pairs on all queue slots that have memory; stop cleanly on
 * the first failure so controllers with a lower queue limit still work */
static bool create_io_queues(nvme_ctrl_t *c) {
    c->nq = 0;
    c->next_io = 0;
    for (int i = 0; i < NVME_MAX_IOQ; i++) {
        nvme_queue_t *q = &c->ioq[i];
        if (q->sq) memset(q->sq, 0, NVME_PAGE);
        if (q->cq) memset(q->cq, 0, NVME_PAGE);
        q->qid = (uint16_t)(i + 1);
        q->qsize = 0;
        q->sq_tail = q->cq_head = 0;
        q->phase = 1;
        q->cid = 0;
    }
    for (int i = 0; i < NVME_MAX_IOQ; i++) {
        nvme_queue_t *q = &c->ioq[i];
        if (!q->sq || !q->cq) break;
        uint32_t dw10 = (uint32_t)q->qid | (((uint32_t)c->qd_io - 1u) << 16);
        if (admin_raw(c, 0x05, 0, dw10, 1u, q->cq)) {
            klog("nvme%d: creating I/O completion queue %u failed", c->index, q->qid);
            break;
        }
        if (admin_raw(c, 0x01, 0, dw10, 1u | ((uint32_t)q->qid << 16), q->sq)) {
            klog("nvme%d: creating I/O submission queue %u failed", c->index, q->qid);
            (void)admin_raw(c, 0x04, 0, q->qid, 0, NULL);
            break;
        }
        q->qsize = (uint16_t)c->qd_io;
        c->nq++;
    }
    return c->nq > 0;
}

static void ctrl_sync_info(nvme_ctrl_t *c) {
    for (int i = 0; i < c->ndevs; i++) {
        blkdev_t *d = c->devs[i];
        if (!d) continue;
        d->info.resets = c->resets;
        d->info.retries = c->retries;
        d->info.queues = (uint32_t)c->nq;
        d->info.queue_depth = c->qd_io;
        if (c->nq > 1) d->info.features |= BLK_F_MQ;
        else d->info.features &= ~BLK_F_MQ;
    }
}

/* bounded controller reset/reinit after a command timeout */
static bool nvme_reset(nvme_ctrl_t *c) {
    if (c->in_reset) return false;
    c->in_reset = true;
    bool ok = false;
    klog("nvme%d: resetting controller", c->index);
    if (!ctrl_disable(c)) {
        klog("nvme%d: reset: controller did not disable cleanly", c->index);
        goto out;
    }
    for (int i = 0; i < NVME_MAX_IOQ; i++) {
        nvme_queue_t *q = &c->ioq[i];
        if (q->sq) memset(q->sq, 0, NVME_PAGE);
        if (q->cq) memset(q->cq, 0, NVME_PAGE);
        q->qid = (uint16_t)(i + 1);
        q->qsize = 0;
        q->sq_tail = q->cq_head = 0;
        q->phase = 1;
        q->cid = 0;
    }
    c->nq = 0;
    c->next_io = 0;
    if (!ctrl_enable_admin(c)) {
        klog("nvme%d: reset: controller did not become ready", c->index);
        goto out;
    }
    if (!create_io_queues(c)) {
        klog("nvme%d: reset: no I/O queues recreated", c->index);
        goto out;
    }
    ok = true;
out:
    c->in_reset = false;
    if (!ok) { c->failed = true; c->nq = 0; return false; }
    c->failed = false;
    c->resets++;
    return true;
}

/* submit a command, retrying once after a bounded controller reset on timeout */
static int submit(nvme_ctrl_t *c, nvme_queue_t *q, uint32_t *cmd, uint32_t ms) {
    if (c->failed) return NVME_FAILED;
    int st = submit_raw(c, q, cmd, ms);
    if (st != NVME_TIMEOUT) return st;
    if (!c->initialized || c->in_reset) return NVME_TIMEOUT;
    klog("nvme%d: command %02x timed out, resetting controller", c->index, cmd[0] & 0xFF);
    if (!nvme_reset(c)) {
        ctrl_sync_info(c);
        return NVME_FAILED;
    }
    ctrl_sync_info(c);
    if (q != &c->adminq && q->qsize == 0) {
        if (c->nq > 0) q = &c->ioq[0];
        else { c->failed = true; return NVME_FAILED; }
    }
    c->retries++;
    ctrl_sync_info(c);
    st = submit_raw(c, q, cmd, ms);
    if (st == NVME_TIMEOUT) {
        klog("nvme%d: command %02x timed out after reset", c->index, cmd[0] & 0xFF);
        c->failed = true;
        ctrl_sync_info(c);
        return NVME_TIMEOUT;
    }
    return st;
}

static int io_cmd(nvme_ctrl_t *c, uint32_t *cmd, uint32_t ms) {
    if (!c || c->nq <= 0) return NVME_FAILED;
    int idx = c->next_io;
    if (idx < 0 || idx >= c->nq) idx = 0;
    c->next_io = idx + 1;
    if (c->next_io >= c->nq) c->next_io = 0;
    return submit(c, &c->ioq[idx], cmd, ms);
}

static void set_prps(nvme_ctrl_t *c, uint32_t *cmd, uint32_t bytes) {
    uint64_t a = dma_addr(c->buf);
    put64(&cmd[6], a);
    uint32_t pages = (bytes + 4095) / 4096;
    if (pages == 2) put64(&cmd[8], a + 4096);
    else if (pages > 2) {
        for (uint32_t i = 1; i < pages; i++) c->prp[i - 1] = a + i * 4096ull;
        put64(&cmd[8], dma_addr(c->prp));
    }
}

static int rw(nvme_ns_t *ns, uint8_t op, uint64_t lba, uint32_t n, uint32_t bytes) {
    uint32_t cmd[16] = { 0 };
    cmd[0] = op; cmd[1] = ns->nsid;
    set_prps(ns->c, cmd, bytes);
    cmd[10] = (uint32_t)lba; cmd[11] = (uint32_t)(lba >> 32);
    cmd[12] = (n - 1) & 0xFFFF;
    return io_cmd(ns->c, cmd, 10000);
}

static inline uint32_t nvme_sc(int st) { return (uint32_t)st & 0xFFu; }
static inline uint32_t nvme_sct(int st) { return ((uint32_t)st >> 8) & 0x7u; }

static void report_io_error(blkdev_t *d, const char *op, uint64_t blk, uint32_t n, int st) {
    if (st == NVME_TIMEOUT) {
        blk_set_error(d, "nvme: %s timeout at block %llu (%u blocks)", op, (unsigned long long)blk, n);
        klog("nvme: %s timed out at %llu", op, (unsigned long long)blk);
    } else if (st < 0) {
        blk_set_error(d, "nvme: %s failed at block %llu (%u blocks): controller reset failed or controller failed",
                      op, (unsigned long long)blk, n);
        klog("nvme: %s failed at %llu (controller unavailable)", op, (unsigned long long)blk);
    } else {
        blk_set_error(d, "nvme: %s failed at block %llu (%u blocks): status type %u status code 0x%02x",
                      op, (unsigned long long)blk, n, (unsigned)nvme_sct(st), (unsigned)nvme_sc(st));
        klog("nvme: %s failed at %llu (SC 0x%02x SCT %u)", op, (unsigned long long)blk,
             (unsigned)nvme_sc(st), (unsigned)nvme_sct(st));
    }
}

static bool nvme_read(blkdev_t *d, uint64_t blk, uint32_t n, void *buf) {
    nvme_ns_t *ns = d->priv;
    if (!ns || !ns->c) return false;
    if (!n) return true;
    int st = rw(ns, 0x02, blk, n, n * d->bsize);
    if (st) { report_io_error(d, "read", blk, n, st); return false; }
    memcpy(buf, ns->c->buf, n * d->bsize);
    return true;
}

static bool nvme_write(blkdev_t *d, uint64_t blk, uint32_t n, const void *buf) {
    nvme_ns_t *ns = d->priv;
    if (!ns || !ns->c) return false;
    if (d->info.features & BLK_F_RO) {
        blk_set_error(d, "nvme: write rejected: namespace is read-only");
        return false;
    }
    if (!n) return true;
    memcpy(ns->c->buf, buf, n * d->bsize);
    int st = rw(ns, 0x01, blk, n, n * d->bsize);
    if (st) { report_io_error(d, "write", blk, n, st); return false; }
    return true;
}

static bool nvme_flush(blkdev_t *d) {
    nvme_ns_t *ns = d->priv;
    if (!ns || !ns->c) return false;
    uint32_t cmd[16] = { 0 };
    cmd[0] = 0x00; cmd[1] = ns->nsid;
    int st = io_cmd(ns->c, cmd, 10000);
    if (st) { report_io_error(d, "flush", 0, 0, st); return false; }
    return true;
}

static bool nvme_discard(blkdev_t *d, uint64_t blk, uint32_t n) {
    if (!d || !n) return d != NULL;
    nvme_ns_t *ns = d->priv;
    if (!ns || !ns->c) return false;
    if (!(d->info.features & BLK_F_TRIM) || (d->info.features & BLK_F_RO)) return false;
    nvme_ctrl_t *c = ns->c;
    uint8_t *p = c->buf;
    put_le32(p, 0);                        /* context attributes */
    put_le32(p + 4, n);                    /* NLB (count, not zero-based for DSM ranges) */
    put_le64(p + 8, blk);                  /* starting LBA */
    uint32_t cmd[16] = { 0 };
    cmd[0] = 0x09;                         /* Dataset Management */
    cmd[1] = ns->nsid;
    put64(&cmd[6], dma_addr(p));
    cmd[10] = 0;                           /* nranges - 1 = 0 */
    cmd[11] = 4;                           /* NVME_DSMGMT_AD: deallocate */
    int st = io_cmd(c, cmd, 10000);
    if (st) { report_io_error(d, "discard", blk, n, st); return false; }
    return true;
}

static bool nvme_write_zeroes(blkdev_t *d, uint64_t blk, uint32_t n) {
    if (!d || !n) return d != NULL;
    nvme_ns_t *ns = d->priv;
    if (!ns || !ns->c) return false;
    if (!(d->info.features & BLK_F_ZEROES) || (d->info.features & BLK_F_RO)) return false;
    if (n > 65536u) return false;
    uint32_t cmd[16] = { 0 };
    cmd[0] = 0x08;                         /* Write Zeroes */
    cmd[1] = ns->nsid;
    cmd[10] = (uint32_t)blk; cmd[11] = (uint32_t)(blk >> 32);
    cmd[12] = (n - 1) & 0xFFFF;
    int st = io_cmd(ns->c, cmd, 10000);
    if (st) { report_io_error(d, "write-zeroes", blk, n, st); return false; }
    return true;
}

static const blkops_t nvme_ops_none = { nvme_read, nvme_write, nvme_flush, NULL, NULL };
static const blkops_t nvme_ops_trim = { nvme_read, nvme_write, nvme_flush, nvme_discard, NULL };
static const blkops_t nvme_ops_zero = { nvme_read, nvme_write, nvme_flush, NULL, nvme_write_zeroes };
static const blkops_t nvme_ops_both = { nvme_read, nvme_write, nvme_flush, nvme_discard, nvme_write_zeroes };

static const blkops_t *nvme_pick_ops(const nvme_ctrl_t *c) {
    if (c->has_dsm && c->has_zeroes) return &nvme_ops_both;
    if (c->has_dsm) return &nvme_ops_trim;
    if (c->has_zeroes) return &nvme_ops_zero;
    return &nvme_ops_none;
}

static bool smart_log_valid(const uint8_t *log) {
    bool any = false, all_ff = true;
    for (int i = 0; i < 512; i++) {
        if (log[i]) any = true;
        if (log[i] != 0xFF) all_ff = false;
    }
    return any && !all_ff;
}

static int nvme_read_smart(nvme_ctrl_t *c) {
    uint8_t *log = c->buf;
    memset(log, 0, 512);
    /* Get Log Page: LID=0x02 (SMART), NUMDL=127 (128 dwords = 512 bytes), NUMDU=0 */
    int st = admin_raw(c, 0x02, 0xFFFFFFFFu, 0x02u | (127u << 16), 0, log);
    if (st) {
        klog("nvme%d: SMART log read failed (status %d)", c->index, st);
        return st;
    }
    if (!smart_log_valid(log)) {
        klog("nvme%d: SMART log data invalid", c->index);
        return -1;
    }
    uint8_t cw = log[0];
    uint16_t kelvin = le16(log + 1);
    c->critical_flags = cw;
    c->life_used = log[5];
    if (kelvin >= 223 && kelvin <= 473) {
        c->temperature_c = (int16_t)((int)kelvin - 273);
        c->temp_valid = 1;
    }
    if (!cw) c->health = BLK_HEALTH_OK;
    else if (cw & ((1u << 2) | (1u << 3) | (1u << 4))) c->health = BLK_HEALTH_CRITICAL;
    else c->health = BLK_HEALTH_WARNING;
    c->smart_valid = true;
    return 0;
}

enum { NS_SKIP = 0, NS_ADDED = 1, NS_STOP = 2 };

static int add_namespace(nvme_ctrl_t *c, uint32_t nsid) {
    uint8_t *id = c->buf;
    memset(id, 0, 4096);
    if (admin_raw(c, 0x06, nsid, 0, 0, id)) return NS_SKIP;
    uint64_t nsze = le64(id + 0);
    if (!nsze) return NS_SKIP;
    uint32_t nlbaf = id[25];
    uint8_t flbas = id[26];
    uint32_t lbaf = (uint32_t)(flbas & 0x0Fu) | (uint32_t)((flbas & 0x60u) >> 1);
    if (lbaf > nlbaf || lbaf >= 64) {
        klog("nvme%d: namespace %u: LBA format %u out of range", c->index, nsid, lbaf);
        return NS_SKIP;
    }
    uint8_t dps = id[29];
    if (dps != 0) {
        klog("nvme%d: namespace %u: protection information enabled (DPS 0x%02x) unsupported",
             c->index, nsid, dps);
        return NS_SKIP;
    }
    const uint8_t *lf = id + 128 + lbaf * 4;
    uint16_t ms = le16(lf);
    uint8_t ds = lf[2];
    if (ms) {
        klog("nvme%d: namespace %u: %u-byte metadata unsupported", c->index, nsid, (unsigned)ms);
        return NS_SKIP;
    }
    if (ds < 9 || ds > 12) {
        klog("nvme%d: namespace %u: %u-byte blocks unsupported", c->index, nsid, 1u << ds);
        return NS_SKIP;
    }
    uint32_t bsize = 1u << ds;
    uint64_t secs = nsze << (ds - 9);
    bool ro = (id[99] & 1) != 0;
    nvme_ns_t *ns = kzalloc(sizeof *ns);
    if (!ns) {
        klog("nvme%d: namespace %u: out of memory", c->index, nsid);
        return NS_STOP;
    }
    blkdev_t *d = blk_register();
    if (!d) {
        kfree(ns);
        klog("nvme%d: namespace %u: no free disk slot", c->index, nsid);
        return NS_STOP;
    }
    ns->c = c; ns->nsid = nsid;
    d->bsize = bsize;
    d->total_sectors = secs;
    d->sectors = secs > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)secs;
    d->max_blocks = c->max_bytes / d->bsize;
    memcpy(d->model, c->model, sizeof d->model);
    d->ops = nvme_pick_ops(c); d->priv = ns; d->kind = "NVMe"; d->driver = "stornvme";
    d->busno = c->index; d->id = 0; d->lun = nsid;
    d->io_lock_ptr = &c->lock;
    blk_info_t *info = &d->info;
    info->physical_bsize = d->bsize;
    info->alignment_offset = 0;
    info->queues = (uint32_t)c->nq;
    info->queue_depth = c->qd_io;
    info->discard_granularity = 1;
    uint64_t feat = BLK_F_FLUSH;
    if (c->has_dsm) feat |= BLK_F_TRIM;
    if (c->has_zeroes) feat |= BLK_F_ZEROES;
    if (c->has_vwc) feat |= BLK_F_WRITE_CACHE;
    if (secs > 0xFFFFFFFFull) feat |= BLK_F_LBA64;
    if (c->nq > 1) feat |= BLK_F_MQ;
    if (c->smart_valid) feat |= BLK_F_SMART;
    if (ro) feat |= BLK_F_RO;
    info->features = feat;
    strlcpy(info->serial, c->serial, sizeof info->serial);
    strlcpy(info->firmware, c->firmware, sizeof info->firmware);
    strlcpy(info->transport, "PCIe", sizeof info->transport);
    info->temperature_c = c->temperature_c;
    info->temp_valid = c->temp_valid;
    info->life_used_pct = c->life_used;
    info->health = c->smart_valid ? c->health : BLK_HEALTH_UNKNOWN;
    info->critical_flags = c->critical_flags;
    info->resets = c->resets;
    info->retries = c->retries;
    if (c->ndevs < (int)ARRAY_LEN(c->devs)) c->devs[c->ndevs++] = d;
    blk_commit(d);
    return NS_ADDED;
}

static void scan_namespaces(nvme_ctrl_t *c, uint32_t nn) {
    uint8_t *id = c->buf;
    memset(id, 0, 4096);
    int st = admin_raw(c, 0x06, 0, 2, 0, id);   /* Identify CNS=2: Active NSID list */
    if (st == 0) {
        uint32_t *ids = kmalloc(4096);
        if (ids) {
            for (int i = 0; i < 1024; i++) ids[i] = le32(id + i * 4);
            for (int i = 0; i < 1024 && ids[i]; i++) {
                if (add_namespace(c, ids[i]) == NS_STOP) break;
            }
            kfree(ids);
            return;
        }
        klog("nvme%d: active namespace list: out of memory, scanning", c->index);
    } else {
        klog("nvme%d: active namespace list failed (status %d), scanning 1..%u",
             c->index, st, nn > 64 ? 64u : nn);
    }
    /* fallback preserves the original bounded sequential scan */
    if (nn > 64) nn = 64;
    for (uint32_t nsid = 1; nsid <= nn; nsid++) {
        if (add_namespace(c, nsid) == NS_STOP) break;
    }
}

static void free_queue(nvme_queue_t *q) {
    if (q->sq) { kfree_aligned(q->sq); q->sq = NULL; }
    if (q->cq) { kfree_aligned(q->cq); q->cq = NULL; }
    q->qsize = 0;
}

static void nvme_free_ctrl(nvme_ctrl_t *c) {
    if (!c) return;
    free_queue(&c->adminq);
    for (int i = 0; i < NVME_MAX_IOQ; i++) free_queue(&c->ioq[i]);
    if (c->buf) { kfree_aligned(c->buf); c->buf = NULL; }
    if (c->prp) { kfree_aligned(c->prp); c->prp = NULL; }
    kfree(c);
}

static int nctrl;
static bool nvme_match(const pci_dev_t *p) { return p->cls == 0x01 && p->sub == 0x08 && p->prog == 0x02; }
DRIVER_PCI(drv_nvme, "stornvme", "NVM Express (NVMe) controllers", DC_STORAGE, nvme_match);
static void ctrl_init(pci_dev_t *pd) {
    bool is_io = false;
    uint64_t physical = pci_bar64(pd, 0, &is_io);
    if (!physical || is_io) { klog("nvme: %02x:%02x.%d: BAR0 unusable", pd->bus, pd->dev, pd->fn); return; }
    uintptr_t base = paging_map_mmio(physical, 1024 * 1024);
    if (!base) { klog("nvme: BAR0 at %llx cannot be mapped", (unsigned long long)physical); return; }
    pci_enable(pd, false, true);
    nvme_ctrl_t *c = kzalloc(sizeof *c);
    if (!c) return;
    c->regs = (volatile uint8_t *)base; c->index = nctrl++;
    uint64_t cap = rd64(c, 0x00);
    c->dstrd = 4u << ((cap >> 32) & 0xF);
    c->timeout_ms = ((uint32_t)(cap >> 24) & 0xFF) * 500 + 1000;
    if (((cap >> 48) & 0xF) > 0) { klog("nvme%d: 4 KiB pages unsupported", c->index); kfree(c); return; }
    uint32_t max_entries = (uint32_t)(cap & 0xFFFFu) + 1u;
    if (max_entries < 2) {
        klog("nvme%d: CAP.MQES reports %u queue entries", c->index, max_entries);
        kfree(c); return;
    }
    c->qd_admin = (uint16_t)pick_qdepth(QD_ADMIN, max_entries);
    c->qd_io = (uint16_t)pick_qdepth(QD_IO, max_entries);
    c->adminq.sq = kmalloc_aligned_low(NVME_PAGE, NVME_PAGE);
    c->adminq.cq = kmalloc_aligned_low(NVME_PAGE, NVME_PAGE);
    c->buf = kmalloc_aligned_low(65536, NVME_PAGE);
    c->prp = kmalloc_aligned_low(NVME_PAGE, NVME_PAGE);
    if (!c->adminq.sq || !c->adminq.cq || !c->buf || !c->prp) {
        klog("nvme%d: out of memory", c->index);
        nvme_free_ctrl(c);
        return;
    }
    /* disable, set up the admin queues, enable */
    if (!ctrl_disable(c)) {
        klog("nvme%d: controller would not disable cleanly", c->index);
        nvme_free_ctrl(c);
        return;
    }
    for (int i = 0; i < NVME_MAX_IOQ; i++) {
        nvme_queue_t *q = &c->ioq[i];
        q->sq = kmalloc_aligned_low(NVME_PAGE, NVME_PAGE);
        q->cq = kmalloc_aligned_low(NVME_PAGE, NVME_PAGE);
        if (!q->sq || !q->cq) {
            if (q->sq) { kfree_aligned(q->sq); q->sq = NULL; }
            if (q->cq) { kfree_aligned(q->cq); q->cq = NULL; }
            break;
        }
        c->io_alloc = i + 1;
    }
    if (!c->io_alloc) {
        klog("nvme%d: out of memory for I/O queues", c->index);
        nvme_free_ctrl(c);
        return;
    }
    if (!ctrl_enable_admin(c)) {
        klog("nvme%d: controller did not become ready", c->index);
        nvme_free_ctrl(c);
        return;
    }
    uint8_t *id = c->buf;
    memset(id, 0, 4096);
    int st = admin_raw(c, 0x06, 0, 1, 0, id);
    if (st) {
        klog("nvme%d: IDENTIFY failed (status %d)", c->index, st);
        nvme_free_ctrl(c);
        return;
    }
    trim_field(c->model, id + 24, 40, sizeof c->model);
    trim_field(c->serial, id + 4, 20, sizeof c->serial);
    trim_field(c->firmware, id + 64, 8, sizeof c->firmware);
    uint8_t sqes = id[512], cqes = id[513];
    if ((sqes & 0x0F) > 6 || (sqes >> 4) < 6 || (cqes & 0x0F) > 4 || (cqes >> 4) < 4) {
        klog("nvme%d: queue entry sizes unsupported (SQES %02x CQES %02x)", c->index, sqes, cqes);
        nvme_free_ctrl(c);
        return;
    }
    uint32_t nn = le32(id + 516);
    uint16_t oncs = le16(id + 520);
    c->has_dsm = (oncs & (1u << 2)) != 0;      /* ONCS bit 2: DSM/deallocate */
    c->has_zeroes = (oncs & (1u << 3)) != 0;   /* ONCS bit 3: write zeroes */
    c->has_vwc = (id[525] & 1) != 0;           /* VWC bit 0: volatile write cache present */
    uint8_t mdts = id[77];
    c->max_bytes = 65536;
    if (mdts >= 1 && mdts <= 3) c->max_bytes = 4096u << mdts;
    c->smart_valid = false;
    c->health = BLK_HEALTH_UNKNOWN;
    (void)nvme_read_smart(c);
    if (!create_io_queues(c)) {
        klog("nvme%d: creating I/O queues failed", c->index);
        nvme_free_ctrl(c);
        return;
    }
    c->initialized = true;
    klog("nvme%d: \"%s\" %04x:%04x, %u namespaces, max %u KiB per command", c->index, c->model, pd->vendor, pd->device, nn, c->max_bytes / 1024);
    klog("nvme%d: %d I/O queue%s x %u entries, PCIe, SMART %s", c->index, c->nq, c->nq == 1 ? "" : "s",
         (unsigned)c->qd_io, c->smart_valid ? blk_health_name(c->health) : "unavailable");
    { char nm[72]; snprintf(nm, sizeof nm, "NVMe controller (%s)", c->model); dev_claim(pd, &drv_nvme, nm); }
    scan_namespaces(c, nn);
}

void nvme_probe(void) {
    pci_dev_t *devs; int n = pci_list(&devs);
    for (int i = 0; i < n; i++)
        if (nvme_match(&devs[i])) ctrl_init(&devs[i]);
}
