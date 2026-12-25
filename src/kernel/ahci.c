/* SATA hard disks on AHCI controllers (Intel ICH/PCH, QEMU q35, VirtualBox and
 * VMware "SATA", AMD, ...). Polled, one command at a time per port, through a
 * 64 KiB bounce buffer.
 * Bring-up follows the AHCI spec in full (BIOS hand-off, HBA reset, link wait,
 * COMRESET for links that do not come up), and a failed command is recovered
 * the spec's way (stop, clear errors, COMRESET if the device is still busy,
 * restart) and retried. A disk that keeps timing out is marked failed so that
 * callers get errors at once instead of waiting on every command. */
#include "kernel.h"
#include "disk.h"
#include "devmgr.h"

#define HBA_CAP 0x00
#define HBA_GHC 0x04
#define HBA_IS 0x08
#define HBA_PI 0x0C
#define HBA_CAP2 0x24
#define HBA_BOHC 0x28
#define GHC_AE 0x80000000u
#define GHC_IE 0x02u
#define GHC_HR 0x01u

#define PX_CLB 0x00
#define PX_CLBU 0x04
#define PX_FB 0x08
#define PX_FBU 0x0C
#define PX_IS 0x10
#define PX_IE 0x14
#define PX_CMD 0x18
#define PX_TFD 0x20
#define PX_SIG 0x24
#define PX_SSTS 0x28
#define PX_SCTL 0x2C
#define PX_SERR 0x30
#define PX_SACT 0x34
#define PX_CI 0x38
#define CMD_ST 0x0001u
#define CMD_SUD 0x0002u
#define CMD_POD 0x0004u
#define CMD_FRE 0x0010u
#define CMD_FR 0x4000u
#define CMD_CR 0x8000u
#define CMD_ICC_ACTIVE (1u << 28)
#define IS_TFES (1u << 30)
#define IS_ERR_MASK (IS_TFES | (1u << 29) | (1u << 28) | (1u << 27) | (1u << 26) | (1u << 24))
#define CAP_SNC (1u << 30)
#define TFD_BSY 0x80
#define TFD_DRQ 0x08
#define TFD_ERR 0x01
#define ATA_CMD_DSM 0x06
#define ATA_DSM_TRIM 0x01
#define ATA_CMD_SMART 0xB0
#define ATA_SMART_READ_DATA 0xD0
#define ATA_FPDMA_READ 0x60
#define ATA_FPDMA_WRITE 0x61

typedef struct {
    volatile uint8_t *port;           /* this port's registers */
    uint32_t *clist;                  /* 32 command headers (we use slot 0) */
    uint8_t *fis;                     /* received FIS area */
    uint8_t *table;                   /* command table: CFIS + one PRD */
    uint8_t *buf;                     /* 64 KiB bounce buffer */
    blkdev_t *dev;                    /* registered disk (NULL for ATAPI) */
    uint32_t ncs;                     /* command slots from the HBA CAP register */
    uint8_t ncq_fail;                 /* consecutive NCQ failures */
    bool lba48;
    bool ncq;                         /* FPDMA QUEUED path enabled */
    bool trim;                        /* DSM TRIM supported */
    int no;                           /* port number */
    int timeouts;                     /* consecutive timeouts */
    bool dead;                        /* stopped answering: fail at once */
} ahci_port_t;

static inline uint32_t rd(volatile uint8_t *b, int off) { return *(volatile uint32_t *)(b + off); }
static inline void wr(volatile uint8_t *b, int off, uint32_t v) { *(volatile uint32_t *)(b + off) = v; }

static bool wait_clear(volatile uint8_t *b, int off, uint32_t bits, uint32_t ms) {
    uint32_t t0 = timer_ticks();
    while (rd(b, off) & bits) { if (timer_ticks() - t0 > ms) return false; boot_io_yield(); }
    return true;
}
static bool wait_set(volatile uint8_t *b, int off, uint32_t bits, uint32_t ms) {
    uint32_t t0 = timer_ticks();
    while ((rd(b, off) & bits) != bits) { if (timer_ticks() - t0 > ms) return false; boot_io_yield(); }
    return true;
}
static bool link_up(volatile uint8_t *p) { return (rd(p, PX_SSTS) & 0xF) == 3; }

static void port_stop(volatile uint8_t *p) {
    wr(p, PX_CMD, rd(p, PX_CMD) & ~CMD_ST);
    wait_clear(p, PX_CMD, CMD_CR, 500);
    wr(p, PX_CMD, rd(p, PX_CMD) & ~CMD_FRE);
    wait_clear(p, PX_CMD, CMD_FR, 500);
}
/* COMRESET: re-establish the link; true when the device is back */
static bool port_comreset(volatile uint8_t *p) {
    uint32_t sctl = rd(p, PX_SCTL) & ~0xFu;
    wr(p, PX_SCTL, sctl | 0x300 | 1);                    /* DET=1 (reset), no partial/slumber */
    sleep_ms(2);
    wr(p, PX_SCTL, sctl | 0x300);
    uint32_t t0 = timer_ticks();
    while (!link_up(p)) { if (timer_ticks() - t0 > 1000) return false; boot_io_yield(); }
    wr(p, PX_SERR, 0xFFFFFFFF);
    return true;
}
/* (re)start the port's engines; the device must not be busy */
static bool port_start(volatile uint8_t *p) {
    wr(p, PX_SERR, 0xFFFFFFFF); wr(p, PX_IS, 0xFFFFFFFF);
    wr(p, PX_CMD, (rd(p, PX_CMD) & ~(0xFu << 28)) | CMD_ICC_ACTIVE | CMD_SUD | CMD_POD | CMD_FRE);
    wait_set(p, PX_CMD, CMD_FR, 200);
    if (!wait_clear(p, PX_TFD, TFD_BSY | TFD_DRQ, 1000)) {
        if (!port_comreset(p) || !wait_clear(p, PX_TFD, TFD_BSY | TFD_DRQ, 3000)) return false;
        wr(p, PX_SERR, 0xFFFFFFFF); wr(p, PX_IS, 0xFFFFFFFF);
    }
    wr(p, PX_CMD, rd(p, PX_CMD) | CMD_ST);
    return true;
}
/* after an error or a timeout: the spec's recovery */
static void port_recover(ahci_port_t *ap) {
    volatile uint8_t *p = ap->port;
    port_stop(p);
    wr(p, PX_SACT, 0);                                        /* drop any stale NCQ tag */
    wr(p, PX_SERR, 0xFFFFFFFF); wr(p, PX_IS, 0xFFFFFFFF);
    if ((rd(p, PX_TFD) & (TFD_BSY | TFD_DRQ)) || !link_up(p)) port_comreset(p);
    port_start(p);
    if (ap->dev) ap->dev->info.resets++;
}

/* one ATA command through slot 0; data goes through the bounce buffer */
static bool port_cmd_once(ahci_port_t *ap, uint8_t cmd, uint64_t lba, uint32_t count, uint32_t bytes, bool write, bool *timed_out) {
    volatile uint8_t *p = ap->port;
    *timed_out = false;
    if (!wait_clear(p, PX_TFD, TFD_BSY | TFD_DRQ, 1000)) { *timed_out = true; return false; }
    uint8_t *f = ap->table;
    memset(f, 0, 0x80 + 16);
    bool lba_cmd = cmd != 0xEC && cmd != 0xE7 && cmd != 0xEA;
    f[0] = 0x27; f[1] = 0x80; f[2] = cmd;                    /* register H2D, command */
    f[4] = lba; f[5] = lba >> 8; f[6] = lba >> 16; f[7] = lba_cmd ? 0x40 : 0;
    f[8] = lba >> 24; f[9] = lba >> 32; f[10] = lba >> 40;
    f[12] = count; f[13] = count >> 8;
    uint32_t *prd = (uint32_t *)(f + 0x80);
    if (bytes) {
        prd[0] = (uint32_t)dma_addr(ap->buf); prd[1] = (uint32_t)(dma_addr(ap->buf) >> 32);
        prd[3] = (bytes - 1) & 0x3FFFFF;
    }
    uint32_t *h = ap->clist;
    h[0] = 5 | (write ? 1u << 6 : 0) | ((bytes ? 1u : 0u) << 16);   /* CFL 5 dwords, W, PRDTL */
    h[1] = 0;
    h[2] = (uint32_t)dma_addr(f); h[3] = (uint32_t)(dma_addr(f) >> 32);
    wr(p, PX_IS, 0xFFFFFFFF);
    __asm__ volatile("" ::: "memory");
    wr(p, PX_CI, 1);
    uint32_t t0 = timer_ticks();
    for (;;) {
        if (!(rd(p, PX_CI) & 1)) break;
        if (rd(p, PX_IS) & IS_TFES) break;
        if (timer_ticks() - t0 > 5000) { *timed_out = true; return false; }
        boot_io_yield();
    }
    if ((rd(p, PX_IS) & IS_TFES) || (rd(p, PX_TFD) & TFD_ERR)) return false;
    return true;
}
static bool port_cmd(ahci_port_t *ap, uint8_t cmd, uint64_t lba, uint32_t count, uint32_t bytes, bool write) {
    if (ap->dead) return false;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt && ap->dev) ap->dev->info.retries++;
        bool to;
        if (port_cmd_once(ap, cmd, lba, count, bytes, write, &to)) { ap->timeouts = 0; return true; }
        klog("ahci: port %d: command %02x %s at lba %u (tfd %x, is %x, serr %x)%s", ap->no, cmd, to ? "timed out" : "failed",
             (uint32_t)lba, rd(ap->port, PX_TFD), rd(ap->port, PX_IS), rd(ap->port, PX_SERR), attempt ? "" : ", recovering");
        port_recover(ap);
        if (to && ++ap->timeouts >= 3) {
            klog("ahci: port %d: the disk stopped answering; giving up on it", ap->no);
            ap->dead = true;
            return false;
        }
    }
    return false;
}

/* FPDMA QUEUED (NCQ): one outstanding command through slot/tag 0 */
static bool port_ncq_once(ahci_port_t *ap, uint8_t cmd, uint64_t lba, uint32_t count, uint32_t bytes, bool write, bool *timed_out) {
    volatile uint8_t *p = ap->port;
    *timed_out = false;
    if (!wait_clear(p, PX_TFD, TFD_BSY | TFD_DRQ, 1000)) { *timed_out = true; return false; }
    uint8_t *f = ap->table;
    memset(f, 0, 0x80 + 16);
    f[0] = 0x27; f[1] = 0x80; f[2] = cmd;                    /* register H2D, FPDMA QUEUED */
    f[3] = count & 0xFF;                                     /* features = sector count low */
    f[4] = lba; f[5] = lba >> 8; f[6] = lba >> 16;
    f[7] = 0x40;
    f[8] = lba >> 24; f[9] = lba >> 32; f[10] = lba >> 40;
    f[11] = (count >> 8) & 0xFF;                             /* features exp = sector count high */
    f[12] = 0;                                               /* tag 0 << 3 */
    uint32_t *prd = (uint32_t *)(f + 0x80);
    if (bytes) {
        prd[0] = (uint32_t)dma_addr(ap->buf); prd[1] = (uint32_t)(dma_addr(ap->buf) >> 32);
        prd[3] = (bytes - 1) & 0x3FFFFF;
    }
    uint32_t *h = ap->clist;
    h[0] = 5 | (write ? 1u << 6 : 0) | ((bytes ? 1u : 0u) << 16);
    h[1] = 0;
    h[2] = (uint32_t)dma_addr(f); h[3] = (uint32_t)(dma_addr(f) >> 32);
    memset(ap->fis + 0x58, 0, 8);                            /* clear the SDB FIS slot */
    wr(p, PX_IS, 0xFFFFFFFF);
    __asm__ volatile("" ::: "memory");
    wr(p, PX_SACT, 1);
    wr(p, PX_CI, 1);
    uint32_t t0 = timer_ticks();
    for (;;) {
        if (!(rd(p, PX_CI) & 1) && !(rd(p, PX_SACT) & 1)) break;
        if (rd(p, PX_IS) & IS_ERR_MASK) break;
        if (timer_ticks() - t0 > 5000) { *timed_out = true; return false; }
        boot_io_yield();
    }
    if ((rd(p, PX_IS) & IS_ERR_MASK) || (rd(p, PX_TFD) & TFD_ERR)) return false;
    const uint8_t *sdb = ap->fis + 0x58;
    if (sdb[0] == 0xA1) {                                    /* Set Device Bits FIS */
        uint8_t st = (uint8_t)((sdb[2] & 0x07) | (sdb[2] & 0x70));
        if (sdb[3] || (st & (TFD_ERR | 0x20))) return false; /* error register, ERR, DF */
    }
    return true;
}

/* one raw taskfile command (features/LBA/count/device as given) through slot 0 */
static bool port_raw_once(ahci_port_t *ap, uint8_t cmd, uint8_t feat, uint64_t lba, uint32_t count, uint32_t bytes, bool write, uint8_t dev, bool *timed_out) {
    volatile uint8_t *p = ap->port;
    *timed_out = false;
    if (!wait_clear(p, PX_TFD, TFD_BSY | TFD_DRQ, 1000)) { *timed_out = true; return false; }
    uint8_t *f = ap->table;
    memset(f, 0, 0x80 + 16);
    f[0] = 0x27; f[1] = 0x80; f[2] = cmd;                    /* register H2D, command */
    f[3] = feat;
    f[4] = lba; f[5] = lba >> 8; f[6] = lba >> 16;
    f[7] = dev;
    f[8] = lba >> 24; f[9] = lba >> 32; f[10] = lba >> 40;
    f[12] = count; f[13] = count >> 8;
    uint32_t *prd = (uint32_t *)(f + 0x80);
    if (bytes) {
        prd[0] = (uint32_t)dma_addr(ap->buf); prd[1] = (uint32_t)(dma_addr(ap->buf) >> 32);
        prd[3] = (bytes - 1) & 0x3FFFFF;
    }
    uint32_t *h = ap->clist;
    h[0] = 5 | (write ? 1u << 6 : 0) | ((bytes ? 1u : 0u) << 16);
    h[1] = 0;
    h[2] = (uint32_t)dma_addr(f); h[3] = (uint32_t)(dma_addr(f) >> 32);
    wr(p, PX_IS, 0xFFFFFFFF);
    __asm__ volatile("" ::: "memory");
    wr(p, PX_CI, 1);
    uint32_t t0 = timer_ticks();
    for (;;) {
        if (!(rd(p, PX_CI) & 1)) break;
        if (rd(p, PX_IS) & IS_ERR_MASK) break;
        if (timer_ticks() - t0 > 5000) { *timed_out = true; return false; }
        boot_io_yield();
    }
    if ((rd(p, PX_IS) & IS_ERR_MASK) || (rd(p, PX_TFD) & TFD_ERR)) return false;
    return true;
}
static bool port_raw_cmd(ahci_port_t *ap, uint8_t cmd, uint8_t feat, uint64_t lba, uint32_t count, uint32_t bytes, bool write, uint8_t dev) {
    if (ap->dead) return false;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt && ap->dev) ap->dev->info.retries++;
        bool to;
        if (port_raw_once(ap, cmd, feat, lba, count, bytes, write, dev, &to)) return true;
        klog("ahci: port %d: command %02x %s (tfd %x, is %x, serr %x)%s", ap->no, cmd, to ? "timed out" : "failed",
             rd(ap->port, PX_TFD), rd(ap->port, PX_IS), rd(ap->port, PX_SERR), attempt ? "" : ", recovering");
        port_recover(ap);
    }
    return false;
}

/* Try NCQ first when enabled; on failure recover and fall back to the legacy
 * 0x25/0x35/0xC8/0xCA commands. Repeated NCQ failures disable the feature. */
static bool ahci_rw(blkdev_t *d, uint64_t blk, uint32_t n, bool write) {
    ahci_port_t *ap = d->priv;
    uint32_t bytes = n * 512;
    if (ap->dead) return false;
    if (ap->ncq) {
        bool to = false;
        if (port_ncq_once(ap, write ? ATA_FPDMA_WRITE : ATA_FPDMA_READ, blk, n, bytes, write, &to)) {
            ap->ncq_fail = 0;
            return true;
        }
        klog("ahci: port %d: NCQ %s %s at lba %llu (tfd %x, is %x, serr %x), falling back to legacy",
             ap->no, write ? "write" : "read", to ? "timed out" : "failed", (unsigned long long)blk,
             rd(ap->port, PX_TFD), rd(ap->port, PX_IS), rd(ap->port, PX_SERR));
        if (++ap->ncq_fail >= 3) {
            ap->ncq = false;
            d->info.features &= ~BLK_F_NCQ;
            klog("ahci: port %d: NCQ failed repeatedly; disabling NCQ for this disk", ap->no);
        }
        d->info.retries++;
        port_recover(ap);
    }
    uint8_t cmd = write ? (ap->lba48 ? 0x35 : 0xCA) : (ap->lba48 ? 0x25 : 0xC8);
    return port_cmd(ap, cmd, blk, n, bytes, write);
}

static bool ahci_read(blkdev_t *d, uint64_t blk, uint32_t n, void *buf) {
    ahci_port_t *ap = d->priv;
    if (!ahci_rw(d, blk, n, false)) {
        blk_set_error(d, "SATA read failed at lba %llu (%u sectors, tfd %x, is %08x)",
                      (unsigned long long)blk, n, rd(ap->port, PX_TFD), rd(ap->port, PX_IS));
        return false;
    }
    memcpy(buf, ap->buf, n * 512);
    return true;
}
static bool ahci_write(blkdev_t *d, uint64_t blk, uint32_t n, const void *buf) {
    ahci_port_t *ap = d->priv;
    memcpy(ap->buf, buf, n * 512);
    if (!ahci_rw(d, blk, n, true)) {
        blk_set_error(d, "SATA write failed at lba %llu (%u sectors, tfd %x, is %08x)",
                      (unsigned long long)blk, n, rd(ap->port, PX_TFD), rd(ap->port, PX_IS));
        return false;
    }
    return true;
}
static bool ahci_flush(blkdev_t *d) {
    ahci_port_t *ap = d->priv;
    if (!port_cmd(ap, ap->lba48 ? 0xEA : 0xE7, 0, 0, 0, false)) {
        blk_set_error(d, "SATA cache flush failed (tfd %x, is %08x)", rd(ap->port, PX_TFD), rd(ap->port, PX_IS));
        return false;
    }
    return true;
}

/* ATA DATA SET MANAGEMENT TRIM: one 512-byte range entry per command */
static bool ahci_discard(blkdev_t *d, uint64_t blk, uint32_t n) {
    ahci_port_t *ap = d->priv;
    if (!ap->trim) return false;
    if (!n) return true;
    if (n > 65535 || blk >= (1ull << 48) || blk + n > (1ull << 48)) {
        blk_set_error(d, "SATA TRIM range invalid at lba %llu (%u blocks)", (unsigned long long)blk, n);
        return false;
    }
    memset(ap->buf, 0, 512);
    uint64_t entry = (blk & 0xFFFFFFFFFFFFull) | ((uint64_t)n << 48);
    for (int i = 0; i < 8; i++) ap->buf[i] = (uint8_t)(entry >> (i * 8));
    if (!port_raw_cmd(ap, ATA_CMD_DSM, ATA_DSM_TRIM, 0, 1, 512, true, 0xA0)) {
        klog("ahci: port %d: TRIM failed at lba %llu (%u blocks, tfd %x, is %x)", ap->no,
             (unsigned long long)blk, n, rd(ap->port, PX_TFD), rd(ap->port, PX_IS));
        blk_set_error(d, "SATA TRIM failed at lba %llu (%u blocks, tfd %x, is %08x)", (unsigned long long)blk, n,
                      rd(ap->port, PX_TFD), rd(ap->port, PX_IS));
        return false;
    }
    return true;
}

static const blkops_t ahci_ops = { ahci_read, ahci_write, ahci_flush, NULL, NULL };
static const blkops_t ahci_ops_trim = { ahci_read, ahci_write, ahci_flush, ahci_discard, NULL };

/* Copy an ATA identify string (big-endian per 16-bit word) and trim trailing spaces. */
static void id_string(char *dst, const uint16_t *id, int word, int len) {
    for (int k = 0; k < len; k++) {
        uint16_t w = id[word + k / 2];
        dst[k] = (k & 1) ? (char)(w & 0xFF) : (char)(w >> 8);
    }
    dst[len] = 0;
    for (int k = len - 1; k >= 0 && (dst[k] == ' ' || dst[k] == 0); k--) dst[k] = 0;
}

/* ATA SMART READ DATA, best effort: verify the checksum before trusting anything. */
static void ahci_smart_probe(blkdev_t *d, ahci_port_t *ap) {
    bool to = false;
    if (!port_raw_once(ap, ATA_CMD_SMART, ATA_SMART_READ_DATA, 0x00C24F, 1, 512, false, 0xA0, &to)) {
        port_recover(ap);                                    /* leave the port clean, keep the disk */
        return;
    }
    uint8_t *b = ap->buf;
    uint8_t sum = 0;
    for (int i = 0; i < 512; i++) sum = (uint8_t)(sum + b[i]);
    if (sum != 0) return;
    bool any = false, warn = false;
    int temp = -1;
    for (int i = 0; i < 30; i++) {                           /* 30 attributes x 12 bytes from offset 2 */
        const uint8_t *a = b + 2 + i * 12;
        uint8_t id = a[0];
        if (!id || id == 0xFF) continue;
        any = true;
        uint64_t raw = 0;
        for (int j = 0; j < 6; j++) raw |= (uint64_t)a[5 + j] << (8 * j);
        if ((id == 5 || id == 184 || id == 187 || id == 197 || id == 198) && raw) warn = true;
        if (id == 194) {                                     /* temperature, raw[0] in Celsius */
            uint8_t t = a[5];
            if (t > 0 && t < 128) temp = t;
        }
    }
    if (!any) return;
    d->info.features |= BLK_F_SMART;
    if (temp >= 0) { d->info.temperature_c = (int16_t)temp; d->info.temp_valid = 1; }
    d->info.health = warn ? BLK_HEALTH_WARNING : BLK_HEALTH_OK;
    if (warn) klog("ahci: port %d: SMART reports reallocated/pending/uncorrectable attributes", ap->no);
}

/* ---- CD/DVD/Blu-ray drives on SATA: ATAPI packet commands (the A bit, the packet at ACMD) ---- */
static int port_packet(blkdev_t *d, const uint8_t *cdb, void *buf, uint32_t len) {
    ahci_port_t *ap = d->priv;
    volatile uint8_t *p = ap->port;
    if (ap->dead || len > 65536) return -1;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt && ap->dev) ap->dev->info.retries++;
        if (!wait_clear(p, PX_TFD, TFD_BSY | TFD_DRQ, 2000)) { port_recover(ap); continue; }
        uint8_t *f = ap->table;
        memset(f, 0, 0x80 + 16);
        f[0] = 0x27; f[1] = 0x80; f[2] = 0xA0;                   /* register H2D: PACKET */
        f[3] = len ? 1 : 0;                                      /* DMA */
        f[5] = len & 0xFF; f[6] = (len >> 8) & 0xFF;             /* byte count limit */
        memcpy(f + 0x40, cdb, 12);
        uint32_t *prd = (uint32_t *)(f + 0x80);
        if (len) { prd[0] = (uint32_t)dma_addr(ap->buf); prd[1] = (uint32_t)(dma_addr(ap->buf) >> 32); prd[3] = (len - 1) & 0x3FFFFF; }
        uint32_t *h = ap->clist;
        h[0] = 5 | (1u << 5) | ((len ? 1u : 0u) << 16);         /* CFL 5, ATAPI, PRDTL */
        h[1] = 0;
        h[2] = (uint32_t)dma_addr(f); h[3] = (uint32_t)(dma_addr(f) >> 32);
        wr(p, PX_IS, 0xFFFFFFFF);
        __asm__ volatile("" ::: "memory");
        wr(p, PX_CI, 1);
        uint32_t t0 = timer_ticks();
        bool to = false;
        for (;;) {
            if (!(rd(p, PX_CI) & 1)) break;
            if (rd(p, PX_IS) & IS_TFES) break;
            if (timer_ticks() - t0 > 10000) { to = true; break; }   /* a disc spinning up */
            task_yield();                   /* optical media polls also run after boot */
        }
        if (to) { port_recover(ap); continue; }
        if ((rd(p, PX_IS) & IS_TFES) || (rd(p, PX_TFD) & TFD_ERR)) { port_recover(ap); return 2; }   /* no disc, not ready */
        if (buf && len) memcpy(buf, ap->buf, len);
        return 0;
    }
    return -1;
}
static bool satapi_read(blkdev_t *d, uint64_t blk, uint32_t n, void *buf) {
    uint8_t cdb[12] = { 0x28, 0, (uint8_t)(blk >> 24), (uint8_t)(blk >> 16), (uint8_t)(blk >> 8), (uint8_t)blk, 0, (uint8_t)(n >> 8), (uint8_t)n };
    for (int tries = 0; tries < 3; tries++) if (port_packet(d, cdb, buf, n * 2048) == 0) return true;
    return false;
}
static bool satapi_write(blkdev_t *d, uint64_t blk, uint32_t n, const void *buf) { (void)d; (void)blk; (void)n; (void)buf; return false; }
static const blkops_t satapi_ops = { satapi_read, satapi_write, NULL };
static int satapi_media(blkdev_t *d) { return optical_media(d, port_packet); }
static bool satapi_eject(blkdev_t *d) { return optical_eject(d, port_packet); }
static void atapi_port(ahci_port_t *ap, int i) {
    if (!port_cmd(ap, 0xA1, 0, 0, 512, false)) { klog("ahci: port %d: IDENTIFY PACKET DEVICE failed", i); return; }
    uint16_t *id = (uint16_t *)ap->buf;
    if (((id[0] >> 8) & 0x1F) != 5) return;
    blkdev_t *d = blk_register();
    if (!d) return;
    ap->dev = d;
    for (int k = 0; k < 20; k++) { d->model[k * 2] = id[27 + k] >> 8; d->model[k * 2 + 1] = id[27 + k] & 0xFF; }
    d->model[40] = 0;
    for (int k = 39; k >= 0 && d->model[k] == ' '; k--) d->model[k] = 0;
    d->ops = &satapi_ops; d->priv = ap; d->kind = "SATA"; d->driver = "cdrom";
    d->busno = 0; d->id = i; d->bsize = 2048; d->max_blocks = 32;
    d->info.physical_bsize = 2048; d->info.queues = 1; d->info.queue_depth = ap->ncs ? ap->ncs : 1;
    snprintf(d->info.transport, sizeof d->info.transport, "SATA");
    d->removable = d->optical = true; d->media = satapi_media; d->eject = satapi_eject;
    satapi_media(d);
    blk_commit(d);
}

static void port_init(volatile uint8_t *abar, int i, uint32_t cap) {
    volatile uint8_t *p = abar + 0x100 + i * 0x80;
    uint32_t ssts = rd(p, PX_SSTS);
    if ((ssts & 0xF) == 1) { port_comreset(p); ssts = rd(p, PX_SSTS); }   /* device seen, no link: COMRESET */
    if ((ssts & 0xF) != 3) return;                            /* no device / no link */
    uint32_t sig = rd(p, PX_SIG);
    if (sig == 0xC33C0101 || sig == 0x96690101) return;      /* enclosure, port multiplier */
    port_stop(p);
    ahci_port_t *ap = kzalloc(sizeof *ap);
    if (!ap) return;
    ap->port = p; ap->no = i;
    ap->ncs = ((cap >> 16) & 0xFu) + 1;                      /* CAP NCS + 1 command slots */
    ap->clist = kmalloc_aligned_low(1024, 1024);
    ap->fis = kmalloc_aligned_low(256, 256);
    ap->table = kmalloc_aligned_low(256, 128);
    ap->buf = kmalloc_aligned_low(65536, 4096);
    if (!ap->clist || !ap->fis || !ap->table || !ap->buf) {
        kfree_aligned(ap->clist); kfree_aligned(ap->fis); kfree_aligned(ap->table); kfree_aligned(ap->buf); kfree(ap);
        return;
    }
    memset(ap->clist, 0, 1024); memset(ap->fis, 0, 256);
    wr(p, PX_CLB, (uint32_t)dma_addr(ap->clist)); wr(p, PX_CLBU, (uint32_t)(dma_addr(ap->clist) >> 32));
    wr(p, PX_FB, (uint32_t)dma_addr(ap->fis)); wr(p, PX_FBU, (uint32_t)(dma_addr(ap->fis) >> 32));
    wr(p, PX_IE, 0);
    wr(p, PX_SCTL, (rd(p, PX_SCTL) & ~0xF0Fu) | 0x300);       /* no partial/slumber power states */
    if (!port_start(p)) { klog("ahci: port %d: the device stays busy", i); snprintf(blk_failed, sizeof blk_failed, "SATA disk on port %d: the device stays busy", i); port_stop(p); return; }
    /* after an HBA reset the signature arrives with the device's first FIS, once FRE is on */
    { uint32_t t0 = timer_ticks(); while ((sig = rd(p, PX_SIG)) == 0xFFFFFFFF && timer_ticks() - t0 < 500) boot_io_yield(); }
    if (sig == 0xC33C0101 || sig == 0x96690101) { port_stop(p); return; }
    if (sig == 0xEB140101) { atapi_port(ap, i); return; }      /* a CD/DVD drive */
    if (!port_cmd(ap, 0xEC, 0, 0, 512, false)) { klog("ahci: port %d: IDENTIFY failed", i); snprintf(blk_failed, sizeof blk_failed, "SATA disk on port %d: it did not answer IDENTIFY", i); port_stop(p); return; }
    uint16_t *id = (uint16_t *)ap->buf;
    blkdev_t *d = blk_register();
    if (!d) return;
    ap->lba48 = (id[83] & (1 << 10)) != 0;
    uint64_t s28 = id[60] | ((uint32_t)id[61] << 16);
    uint64_t s48 = id[100] | ((uint64_t)id[101] << 16) | ((uint64_t)id[102] << 32) | ((uint64_t)id[103] << 48);
    uint64_t secs = (ap->lba48 && s48) ? s48 : s28;
    d->total_sectors = secs;
    d->sectors = secs > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)secs;
    for (int k = 0; k < 20; k++) { d->model[k * 2] = id[27 + k] >> 8; d->model[k * 2 + 1] = id[27 + k] & 0xFF; }
    d->model[40] = 0;
    for (int k = 39; k >= 0 && d->model[k] == ' '; k--) d->model[k] = 0;
    if (!d->sectors) { kfree(d); return; }
    ap->dev = d;
    /* capabilities and identity from IDENTIFY DEVICE */
    id_string(d->info.serial, id, 10, 20);
    id_string(d->info.firmware, id, 23, 8);
    snprintf(d->info.transport, sizeof d->info.transport, "SATA");
    d->info.physical_bsize = (id[106] & 0x4000) ? (512u << (id[106] & 0xF)) : 512u;
    d->info.queues = 1;
    { uint32_t qd = (id[75] & 0x1Fu) + 1;
      if (qd > ap->ncs) qd = ap->ncs;
      if (!qd) qd = 1;
      d->info.queue_depth = qd; }
    if (ap->lba48) d->info.features |= BLK_F_LBA64;
    if (id[83] & ((1u << 12) | (1u << 13))) d->info.features |= BLK_F_FLUSH;
    if (id[85] & (1u << 5)) d->info.features |= BLK_F_WRITE_CACHE;
    if ((cap & CAP_SNC) && ap->lba48 && (id[76] & (1u << 8))) {
        ap->ncq = true;
        d->info.features |= BLK_F_NCQ;
    }
    { int mver = 0;
      if (id[80] != 0 && id[80] != 0xFFFF)
          for (int v = 14; v >= 1; v--) if (id[80] & (1u << v)) { mver = v; break; }
      uint16_t dsm_pages = id[105];                          /* 0 means no stated limit */
      if (mver >= 7 && (id[169] & 1) && (dsm_pages == 0 || dsm_pages >= 1)) {
          ap->trim = true;
          d->info.features |= BLK_F_TRIM;
          d->info.max_discard_blocks = 65535;
          d->info.discard_granularity = 1;
      } }
    /* make sure data commands work before offering the disk to Setup */
    if (!port_cmd(ap, ap->lba48 ? 0x25 : 0xC8, 0, 1, 512, false)) { klog("ahci: port %d: reading the disk failed; not using it", i); snprintf(blk_failed, sizeof blk_failed, "SATA disk \"%s\" on port %d: reading it failed", d->model, i); ap->dev = NULL; kfree(d); port_stop(p); return; }
    d->ops = ap->trim ? &ahci_ops_trim : &ahci_ops;
    d->priv = ap; d->kind = "SATA"; d->driver = "storahci";
    d->busno = 0; d->id = i; d->bsize = 512; d->max_blocks = 128;
    ahci_smart_probe(d, ap);
    blk_commit(d);
}

static bool ahci_match(const pci_dev_t *p) { return p->cls == 0x01 && p->sub == 0x06 && p->prog == 0x01; }
DRIVER_PCI(drv_ahci, "storahci", "SATA AHCI controllers", DC_STORAGE, ahci_match);
static void hba_init(pci_dev_t *pd) {
    bool is_io = false;
    uint64_t physical = pci_bar64(pd, 5, &is_io);
    if (!physical || is_io) { klog("ahci: %02x:%02x.%d has no usable ABAR", pd->bus, pd->dev, pd->fn); return; }
    uintptr_t base = paging_map_mmio(physical, 0x2000);
    if (!base) { klog("ahci: ABAR at %llx cannot be mapped", (unsigned long long)physical); return; }
    pci_enable(pd, false, true);
    volatile uint8_t *abar = (volatile uint8_t *)base;
    if (rd(abar, HBA_CAP2) & 1) {                             /* take the controller from the BIOS */
        wr(abar, HBA_BOHC, rd(abar, HBA_BOHC) | 2);
        uint32_t t0 = timer_ticks();
        while ((rd(abar, HBA_BOHC) & 1) && timer_ticks() - t0 < 100) boot_io_yield();
        if (rd(abar, HBA_BOHC) & 0x10) {
            t0 = timer_ticks();                         /* BIOS busy: up to 2 s, but leave as soon as it clears */
            while ((rd(abar, HBA_BOHC) & 0x10) && timer_ticks() - t0 < 2000) boot_io_yield();
        }
    }
    uint32_t pi_before = rd(abar, HBA_PI);
    /* HBA reset: every port back to a known state, whatever the BIOS left running */
    wr(abar, HBA_GHC, rd(abar, HBA_GHC) | GHC_AE);
    wr(abar, HBA_GHC, rd(abar, HBA_GHC) | GHC_HR);
    if (!wait_clear(abar, HBA_GHC, GHC_HR, 1000)) { klog("ahci: HBA reset did not finish; controller skipped"); return; }
    wr(abar, HBA_GHC, rd(abar, HBA_GHC) | GHC_AE);
    wr(abar, HBA_GHC, rd(abar, HBA_GHC) & ~GHC_IE);           /* we poll */
    uint32_t pi = rd(abar, HBA_PI), cap = rd(abar, HBA_CAP);
    if (!pi) pi = pi_before;                                  /* PI is BIOS-written on some chips */
    if (!pi) wr(abar, HBA_PI, pi = (1u << ((cap & 0x1F) + 1)) - 1);
    /* spin up every port and let the links come up (they do in well under 100 ms) */
    for (int i = 0; i < 32; i++)
        if (pi & (1u << i)) { volatile uint8_t *p = abar + 0x100 + i * 0x80; wr(p, PX_SERR, 0xFFFFFFFF); wr(p, PX_CMD, rd(p, PX_CMD) | CMD_SUD | CMD_POD); }
    sleep_ms(100);
    wr(abar, HBA_IS, 0xFFFFFFFF);
    klog("ahci: controller %04x:%04x at %llx, %d ports (implemented %x)", pd->vendor, pd->device, (unsigned long long)physical, (cap & 0x1F) + 1, pi);
    { char nm[64]; snprintf(nm, sizeof nm, "Standard SATA AHCI controller (%d ports)", (int)(cap & 0x1F) + 1); dev_claim(pd, &drv_ahci, nm); }
    for (int i = 0; i < 32; i++) if (pi & (1u << i)) port_init(abar, i, cap);
}

void ahci_probe(void) {
    pci_dev_t *devs; int n = pci_list(&devs);
    for (int i = 0; i < n; i++)
        if (ahci_match(&devs[i])) hba_init(&devs[i]);
}
